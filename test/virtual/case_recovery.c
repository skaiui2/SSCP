#include "sscp.h"
#include "vnet.h"
#include "../common/transfer.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int64_t core_live;
static void *count_malloc(size_t size)
{
    void *p = malloc(size);
    if (p) ++core_live;
    return p;
}
static void count_free(void *p)
{
    if (p) --core_live;
    free(p);
}
#define malloc count_malloc
#define free count_free
#include "../../sscp.c"
#undef malloc
#undef free

static int g_test_mode;
static struct transfer g_a, g_b;
static void (*g_orig_timeout[2])(struct sscp_stream *);
static void (*g_orig_loss[2])(struct sscp_stream *);
static struct sscp_cc_ops g_wrap_ops[2];
static uint64_t g_timeouts[2];
static uint64_t g_loss_calls[2];
static uint64_t g_retrans_packets;
static uint32_t g_highest_seq[2];
static int g_data_seen[2];

/* Test A: 6-packet consecutive burst drop */
#define BURST_DROP_COUNT 6
static uint32_t g_burst_tx_pkts;
static uint32_t g_burst_drop_seqs[BURST_DROP_COUNT];
static int g_burst_dropped;

/* Test B: dropped fast retransmission recovered before RTO */
static uint32_t g_rexdrop_tx_pkts;
static int g_rexdrop_has_target;
static uint32_t g_rexdrop_target_seq;
static int g_rexdrop_drops;
static int g_rexdrop_target_tx;
static int g_rexdrop_pre_rto_rexmits;

/* Test C / G: unit test packet counter and transient send failures */
static int g_unit_tx_count;
static int g_unit_fail_left;

/* Test D: scattered multi-hole SACK across > 128 packets */
#define MULTI_DROP_COUNT 8
static const uint32_t g_multi_drop_targets[MULTI_DROP_COUNT] = {
    40U, 55U, 75U, 100U, 130U, 165U, 200U, 235U
};
static uint32_t g_multi_tx_pkts;
static uint32_t g_multi_drop_seqs[MULTI_DROP_COUNT];
static int g_multi_dropped;
static uint64_t g_data_sack_flag;
static uint64_t g_plain_ack_30b;
static uint64_t g_sack_ack_pkts;

/* Test E: first-transmission tail loss recovered by TLP without RTO */
static uint32_t g_tlp_tx_pkts;
static int g_tlp_dropped;

/* Test F: transient packet reordering must not trigger loss or cwnd cut */
static uint32_t g_reorder_tx_pkts;
static int g_reorder_delayed;

static void count_timeout(struct sscp_stream *ss)
{
    unsigned idx = (ss->src_fd & 1) ? 0U : 1U;
    ++g_timeouts[idx];
    g_orig_timeout[idx](ss);
}

static void count_loss(struct sscp_stream *ss)
{
    unsigned idx = (ss->src_fd & 1) ? 0U : 1U;
    ++g_loss_calls[idx];
    if (g_orig_loss[idx])
        g_orig_loss[idx](ss);
}

static void observe_recovery(unsigned direction, int event, const void *buf, size_t len, uint64_t now)
{
    const struct sscp_hdr *h = buf;
    uint32_t seq, bytes;
    uint16_t flags;
    (void)now;
    if (event != VNET_SEND || len < sizeof(*h))
        return;

    flags = ntohs(h->flags);
    if (flags & SSCP_FLAG_DATA) {
        if (flags & SSCP_FLAG_SACK)
            ++g_data_sack_flag;
        bytes = ntohs(h->len);
        seq = ntohl(h->seq);
        if (!g_data_seen[direction]) {
            g_highest_seq[direction] = seq + bytes;
            g_data_seen[direction] = 1;
            return;
        }
        if (SSCP_SEQ_LT_32(seq, g_highest_seq[direction]))
            ++g_retrans_packets;
        else
            g_highest_seq[direction] = seq + bytes;
        return;
    }

    if ((flags & SSCP_FLAG_ACK) && !(flags & SSCP_FLAG_FIN)) {
        if (flags & SSCP_FLAG_SACK) {
            if (len > sizeof(*h))
                ++g_sack_ack_pkts;
        } else if (len == sizeof(*h)) {
            ++g_plain_ack_30b;
        }
    }
}

static int64_t filter_recovery(unsigned direction, const void *buf, size_t len, uint64_t now_us)
{
    const struct sscp_hdr *h = buf;
    uint32_t seq;
    int i;
    (void)now_us;
    if (direction != 0U || len < sizeof(*h) || !(ntohs(h->flags) & SSCP_FLAG_DATA))
        return 0;

    seq = ntohl(h->seq);
    if (g_test_mode == 1) {
        ++g_burst_tx_pkts;
        for (i = 0; i < g_burst_dropped; ++i) {
            if (g_burst_drop_seqs[i] == seq)
                return 0;
        }
        if (g_burst_tx_pkts >= 40 && g_burst_dropped < BURST_DROP_COUNT) {
            g_burst_drop_seqs[g_burst_dropped++] = seq;
            return -1;
        }
    } else if (g_test_mode == 2) {
        ++g_rexdrop_tx_pkts;
        if (!g_rexdrop_has_target && g_rexdrop_tx_pkts == 30) {
            g_rexdrop_has_target = 1;
            g_rexdrop_target_seq = seq;
            g_rexdrop_target_tx = 1;
            ++g_rexdrop_drops;
            return -1;
        }
        if (g_rexdrop_has_target && seq == g_rexdrop_target_seq) {
            ++g_rexdrop_target_tx;
            if (g_timeouts[0] == 0)
                ++g_rexdrop_pre_rto_rexmits;
            if (g_rexdrop_drops < 2) {
                ++g_rexdrop_drops;
                return -1;
            }
        }
    } else if (g_test_mode == 4) {
        for (i = 0; i < g_multi_dropped; ++i) {
            if (g_multi_drop_seqs[i] == seq)
                return 0;
        }
        ++g_multi_tx_pkts;
        if (g_multi_dropped < MULTI_DROP_COUNT &&
            g_multi_tx_pkts == g_multi_drop_targets[g_multi_dropped]) {
            g_multi_drop_seqs[g_multi_dropped++] = seq;
            return -1;
        }
    } else if (g_test_mode == 5) {
        ++g_tlp_tx_pkts;
        if (!g_tlp_dropped && g_tlp_tx_pkts == 4) {
            g_tlp_dropped = 1;
            return -1;
        }
    } else if (g_test_mode == 6) {
        ++g_reorder_tx_pkts;
        if (!g_reorder_delayed && g_reorder_tx_pkts == 20) {
            g_reorder_delayed = 1;
            return 6000;
        }
    }
    return 0;
}

static int unit_send(void *user, const void *buf, size_t len)
{
    const struct sscp_hdr *h = buf;
    (void)user;
    if (g_unit_fail_left > 0) {
        --g_unit_fail_left;
        return -1;
    }
    if (len >= sizeof(*h) && (ntohs(h->flags) & SSCP_FLAG_DATA))
        ++g_unit_tx_count;
    return (int)len;
}

static void reset_counters(int mode)
{
    g_test_mode = mode;
    g_timeouts[0] = g_timeouts[1] = 0;
    g_loss_calls[0] = g_loss_calls[1] = 0;
    g_retrans_packets = 0;
    g_highest_seq[0] = g_highest_seq[1] = 0;
    g_data_seen[0] = g_data_seen[1] = 0;
    g_burst_tx_pkts = 0;
    g_burst_dropped = 0;
    memset(g_burst_drop_seqs, 0, sizeof(g_burst_drop_seqs));
    g_rexdrop_tx_pkts = 0;
    g_rexdrop_has_target = 0;
    g_rexdrop_target_seq = 0;
    g_rexdrop_drops = 0;
    g_rexdrop_target_tx = 0;
    g_rexdrop_pre_rto_rexmits = 0;
    g_unit_tx_count = 0;
    g_unit_fail_left = 0;
    g_multi_tx_pkts = 0;
    g_multi_dropped = 0;
    memset(g_multi_drop_seqs, 0, sizeof(g_multi_drop_seqs));
    g_data_sack_flag = 0;
    g_plain_ack_30b = 0;
    g_sack_ack_pkts = 0;
    g_tlp_tx_pkts = 0;
    g_tlp_dropped = 0;
    g_reorder_tx_pkts = 0;
    g_reorder_delayed = 0;
}

static int check_clean_state(const char *tag)
{
    int clean = !core_live && !sscp_timer_tree.count && list_empty(&sscp_stream_queue);
    if (!clean) {
        fprintf(stderr, "%s: dirty state core_live=%" PRId64 " timers=%u stream_empty=%d\n",
                tag, core_live, (unsigned)sscp_timer_tree.count, list_empty(&sscp_stream_queue));
    }
    return clean;
}

struct recovery_run_cfg {
    int mode;
    uint32_t delay_ms;
    uint32_t seed;
    int fd_a;
    int fd_b;
    uint64_t total;
    uint32_t max_ms;
    int hook_loss;
};

static int run_recovery_transfer(const struct recovery_run_cfg *cfg,
                                 uint32_t *out_last_flight,
                                 int *out_saw_reord)
{
    struct vnet_endpoint ea = {0}, eb = {1};
    struct sscp_transport_class ta = {.send = vnet_send, .user = &ea};
    struct sscp_transport_class tb = {.send = vnet_send, .user = &eb};
    uint64_t steps = 0;
    uint64_t limit = (uint64_t)cfg->max_ms * SSCP_TICK_SCALE;
    int ok = 0;

    if (out_last_flight)
        *out_last_flight = 0;
    if (out_saw_reord)
        *out_saw_reord = 0;

    reset_counters(cfg->mode);
    vnet_init(cfg->delay_ms, 100, 0, cfg->seed);
    vnet_observe(observe_recovery);
    vnet_filter(filter_recovery);
    if (transfer_init(&g_b, &tb, cfg->fd_b, cfg->fd_a, 0, cfg->total, SSCP_CC_AIMD) ||
        transfer_init(&g_a, &ta, cfg->fd_a, cfg->fd_b, 1, cfg->total, SSCP_CC_AIMD)) {
        vnet_free();
        return 0;
    }
    vnet_attach(&g_a, &g_b);

    g_wrap_ops[0] = *g_a.stream->cc_ops;
    g_wrap_ops[1] = *g_b.stream->cc_ops;
    g_orig_timeout[0] = g_wrap_ops[0].on_timeout;
    g_orig_timeout[1] = g_wrap_ops[1].on_timeout;
    g_wrap_ops[0].on_timeout = count_timeout;
    g_wrap_ops[1].on_timeout = count_timeout;
    if (cfg->hook_loss) {
        g_orig_loss[0] = g_wrap_ops[0].on_loss;
        g_orig_loss[1] = g_wrap_ops[1].on_loss;
        g_wrap_ops[0].on_loss = count_loss;
        g_wrap_ops[1].on_loss = count_loss;
    }
    g_a.stream->cc_ops = &g_wrap_ops[0];
    g_b.stream->cc_ops = &g_wrap_ops[1];

    while (steps < limit) {
        ++steps;
        if (vnet_step() || transfer_step(&g_a) || transfer_step(&g_b))
            break;
        if (out_last_flight || out_saw_reord) {
            struct sscp_stream *live_a = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)cfg->fd_a);
            if (live_a) {
                if (out_last_flight)
                    *out_last_flight = live_a->flight;
                if (out_saw_reord && live_a->rack_reord)
                    *out_saw_reord = 1;
            }
        }
        if (g_a.done && g_b.done) {
            ok = 1;
            break;
        }
    }

    ok = ok && g_a.sent == cfg->total && g_b.received == cfg->total &&
         g_a.hash == g_b.hash && g_a.peer_hash == g_a.hash;
    transfer_cleanup(&g_a);
    transfer_cleanup(&g_b);
    vnet_free();
    return ok;
}

static int run_burst_drop_test(void)
{
    const struct recovery_run_cfg cfg = {1, 25, 1, 1, 2, 1048576, 60000U, 0};
    int ok = run_recovery_transfer(&cfg, NULL, NULL) &&
             g_burst_dropped == BURST_DROP_COUNT &&
             g_retrans_packets == BURST_DROP_COUNT &&
             g_timeouts[0] == 0 && g_timeouts[1] == 0;
    printf("TestA(burst6): ok=%d dropped=%d retrans=%" PRIu64 " timeouts=%" PRIu64 "/%" PRIu64 "\n",
           ok, g_burst_dropped, g_retrans_packets, g_timeouts[0], g_timeouts[1]);
    return ok && check_clean_state("TestA");
}

static int run_dropped_rexmit_test(void)
{
    const struct recovery_run_cfg cfg = {2, 10, 2, 3, 4, 262144, 60000U, 0};
    int ok = run_recovery_transfer(&cfg, NULL, NULL) &&
             g_rexdrop_drops == 2 &&
             g_rexdrop_pre_rto_rexmits == 2 &&
             g_timeouts[0] == 0;
    printf("TestB(dropped_rexmit): ok=%d drops=%d pre_rto_rexmit=%d rto=%" PRIu64 " total_retrans=%" PRIu64 "\n",
           ok, g_rexdrop_drops, g_rexdrop_pre_rto_rexmits, g_timeouts[0], g_retrans_packets);
    return ok && check_clean_state("TestB");
}

static void build_unit_sack_ack(struct sscp_buf *sb, uint8_t *raw, uint32_t base_id, uint32_t map0)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)raw;
    struct sscp_sack_ext ext;
    uint32_t w0 = htonl(map0);
    uint16_t ext_len = (uint16_t)(sizeof(ext) + sizeof(w0));

    memset(sb, 0, sizeof(*sb));
    memset(sh, 0, sizeof(*sh));
    sh->flags = htons(SSCP_FLAG_ACK | SSCP_FLAG_SACK);
    sh->len = htons(ext_len);
    ext.base_id = htonl(base_id);
    ext.map_words = htons(1U);
    memcpy(raw + sizeof(*sh), &ext, sizeof(ext));
    memcpy(raw + sizeof(*sh) + sizeof(ext), &w0, sizeof(w0));
    sb->data = raw;
    sb->len = sizeof(*sh) + ext_len;
}

static int run_unit_timer_guard_test(void)
{
    struct sscp_transport_class tc = {.send = unit_send, .user = NULL};
    struct sscp_stream *ss;
    unsigned char payload[4 * SSCP_MSS];
    uint8_t sack_raw[sizeof(struct sscp_hdr) + sizeof(struct sscp_sack_ext) + 4];
    struct sscp_buf sack_buf;
    struct list_node *n;
    uint64_t expire0;
    uint32_t una;
    int i, ok;

    assert(sizeof(struct sscp_hdr) == 30U);
    reset_counters(3);
    vnet_init(10, 100, 0, 3);
    ss = sscp_stream_alloc(&tc, 5, 6);
    assert(ss != NULL);
    assert(sscp_set_cc(5, SSCP_CC_AIMD) == 0);

    ss->state = SSCP_ESTABLISHED;
    ss->cwnd = 16U * SSCP_MSS;
    ss->snd_wnd = 65535U;
    ss->srtt = 50U * SSCP_TICK_SCALE;
    ss->rto = 200U * SSCP_TICK_SCALE;

    memset(payload, 0x5a, sizeof(payload));
    assert(sscp_send(5, payload, sizeof(payload)) == 0);
    for (i = 0; i < 30 * (int)SSCP_TICK_SCALE; ++i)
        assert(vnet_step() == 0);

    assert(g_unit_tx_count == 4);
    assert(ss->snd_nxt - ss->snd_una == 4U * SSCP_MSS);
    assert(ss->t_retrans.active);

    expire0 = ss->t_retrans.expire;
    una = ss->snd_una;
    g_unit_tx_count = 0;
    g_unit_fail_left = 0;

    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next)
        container_of(n, struct sscp_buf, list)->retransmitted = 1;
    ss->fr_active = 0;
    ss->dup_acks = 0;

    build_unit_sack_ack(&sack_buf, sack_raw, 1U, 1U << 2);
    for (i = 0; i < 20 * (int)SSCP_TICK_SCALE; ++i)
        assert(vnet_step() == 0);

    /* Case 1: SACK over hole deletes #3 immediately; recovery deferred, no timer reset. */
    sscp_process_ack(ss, &sack_buf, una, 65535U);
    assert(g_unit_tx_count == 0 && ss->fr_active == 0 && ss->t_rack.active);
    assert(ss->snd_q_count == 3 && ss->flight == 3U * SSCP_MSS);
    assert(ss->t_retrans.active && ss->t_retrans.expire == expire0);

    /* Case 2: plain dupACK train while fr_active == 1 does not re-enter. */
    ss->fr_active = 1;
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next)
        container_of(n, struct sscp_buf, list)->retransmitted = 0;
    for (i = 0; i < 6; ++i)
        sscp_process_ack(ss, NULL, una, 65535U);
    assert(g_unit_tx_count == 0 && ss->t_retrans.expire == expire0);

    /* Case 3: post-RTO with SACK over all-retransmitted gap + 3 dupACKs -> 0 sent, no timer reset. */
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next)
        container_of(n, struct sscp_buf, list)->retransmitted = 1;
    ss->fr_active = 0;
    ss->dup_acks = 0;
    for (i = 0; i < 3; ++i)
        sscp_process_ack(ss, &sack_buf, una, 65535U);
    assert(g_unit_tx_count == 0 && ss->t_retrans.expire == expire0);

    /* Case 4: post-RTO non-SACK 3 dupACKs sends via sscp_retransmit -> timer DOES reset. */
    ss->fr_active = 0;
    ss->dup_acks = 0;
    for (i = 0; i < 3; ++i)
        sscp_process_ack(ss, NULL, una, 65535U);
    assert(g_unit_tx_count == 1 && ss->t_retrans.active && SSCP_SEQ_GT_64(ss->t_retrans.expire, expire0));

    sscp_stream_free(ss);
    vnet_free();

    ok = check_clean_state("TestC");
    printf("TestC(unit_timer_guard): ok=%d\n", ok);
    return ok;
}

static int run_multi_hole_sack_test(void)
{
    const struct recovery_run_cfg cfg = {4, 25, 4, 7, 8, 1048576, 60000U, 0};
    uint32_t last_flight = 0;
    int ok = run_recovery_transfer(&cfg, &last_flight, NULL) &&
             g_multi_dropped == MULTI_DROP_COUNT &&
             g_retrans_packets == MULTI_DROP_COUNT &&
             g_timeouts[0] == 0 && g_timeouts[1] == 0 &&
             last_flight == 0 && g_data_sack_flag == 0 &&
             g_plain_ack_30b > 0 && g_sack_ack_pkts > 0;
    printf("TestD(multi_hole_sack): ok=%d dropped=%d retrans=%" PRIu64 " timeouts=%" PRIu64 "/%" PRIu64
           " end_flight=%u plain_ack=%" PRIu64 " sack_ack=%" PRIu64 "\n",
           ok, g_multi_dropped, g_retrans_packets, g_timeouts[0], g_timeouts[1],
           last_flight, g_plain_ack_30b, g_sack_ack_pkts);
    return ok && check_clean_state("TestD");
}

static int run_tail_loss_probe_test(void)
{
    const struct recovery_run_cfg cfg = {5, 25, 5, 9, 10, 4U * SSCP_MSS, 10000U, 0};
    int ok = run_recovery_transfer(&cfg, NULL, NULL) &&
             g_tlp_dropped == 1 && g_tlp_tx_pkts == 5 &&
             g_timeouts[0] == 0 && g_timeouts[1] == 0;
    printf("TestE(tail_loss_probe): ok=%d dropped=%d tx=%u timeouts=%" PRIu64 "/%" PRIu64 "\n",
           ok, g_tlp_dropped, g_tlp_tx_pkts, g_timeouts[0], g_timeouts[1]);
    return ok && check_clean_state("TestE");
}

static int run_reorder_no_loss_test(void)
{
    const struct recovery_run_cfg cfg = {6, 25, 6, 11, 12, 131072, 20000U, 1};
    int saw_reord = 0;
    int ok = run_recovery_transfer(&cfg, NULL, &saw_reord) &&
             g_reorder_delayed == 1 && g_sack_ack_pkts >= 1 &&
             saw_reord == 1 && g_retrans_packets == 0 &&
             g_loss_calls[0] == 0 &&
             g_timeouts[0] == 0 && g_timeouts[1] == 0;
    printf("TestF(reorder_no_loss): ok=%d delayed=%d sack=%" PRIu64 " reord=%d on_loss=%" PRIu64 " timeouts=%" PRIu64 "/%" PRIu64 "\n",
           ok, g_reorder_delayed, g_sack_ack_pkts, saw_reord, g_loss_calls[0],
           g_timeouts[0], g_timeouts[1]);
    return ok && check_clean_state("TestF");
}

static int run_send_failure_retry_test(void)
{
    struct sscp_transport_class tc = {.send = unit_send, .user = NULL};
    struct sscp_stream *ss;
    unsigned char payload[2 * SSCP_MSS];
    int i, ok;

    reset_counters(7);
    vnet_init(10, 100, 0, 7);
    ss = sscp_stream_alloc(&tc, 13, 14);
    assert(ss != NULL);
    assert(sscp_set_cc(13, SSCP_CC_AIMD) == 0);

    ss->state = SSCP_ESTABLISHED;
    ss->cwnd = 16U * SSCP_MSS;
    ss->snd_wnd = 65535U;
    ss->srtt = 20U * SSCP_TICK_SCALE;
    ss->rto = 200U * SSCP_TICK_SCALE;

    g_unit_fail_left = 2;
    memset(payload, 0x3c, sizeof(payload));
    assert(sscp_send(13, payload, sizeof(payload)) == 0);

    assert(g_unit_tx_count == 0 && ss->packet_count == 0);
    assert(ss->snd_nxt == ss->snd_una && ss->tx_next != NULL && ss->t_pacing.active);

    for (i = 0; i < 20 * (int)SSCP_TICK_SCALE; ++i)
        assert(vnet_step() == 0);

    assert(g_unit_fail_left == 0 && g_unit_tx_count == 2 && ss->packet_count == 2);
    assert(ss->snd_nxt - ss->snd_una == 2U * SSCP_MSS && ss->tx_next == NULL);

    sscp_stream_free(ss);
    vnet_free();

    ok = check_clean_state("TestG");
    printf("TestG(send_failure_retry): ok=%d\n", ok);
    return ok;
}

int main(void)
{
    int ok = 1;
    if (sscp_init(16))
        return 2;

    if (!run_burst_drop_test()) ok = 0;
    if (!run_dropped_rexmit_test()) ok = 0;
    if (!run_unit_timer_guard_test()) ok = 0;
    if (!run_multi_hole_sack_test()) ok = 0;
    if (!run_tail_loss_probe_test()) ok = 0;
    if (!run_reorder_no_loss_test()) ok = 0;
    if (!run_send_failure_retry_test()) ok = 0;

    sscp_deinit();
    printf("case_recovery: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
