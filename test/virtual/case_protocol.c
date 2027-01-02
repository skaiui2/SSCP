#include "sscp.h"
#include "vnet.h"
#include "../common/transfer.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int64_t g_core_live;
static int g_alloc_fail_after = -1;

static void *test_malloc(size_t size)
{
    void *p;
    if (g_alloc_fail_after == 0)
        return NULL;
    if (g_alloc_fail_after > 0)
        --g_alloc_fail_after;
    p = malloc(size);
    if (p)
        ++g_core_live;
    return p;
}

static void test_free(void *p)
{
    if (p)
        --g_core_live;
    free(p);
}

#define malloc test_malloc
#define free test_free
#include "../../sscp.c"
#undef malloc
#undef free

struct proto_pair {
    struct vnet_endpoint ea;
    struct vnet_endpoint eb;
    struct sscp_transport_class ta;
    struct sscp_transport_class tb;
    struct sscp_stream *a;
    struct sscp_stream *b;
};

static uint8_t pattern_byte(size_t idx)
{
    return (uint8_t)((idx * 131U + 17U) & 0xFFU);
}

static void fill_pattern(uint8_t *buf, size_t offset, size_t len)
{
    size_t i;
    for (i = 0; i < len; ++i)
        buf[i] = pattern_byte(offset + i);
}

static void check_flight_invariant(const struct sscp_stream *ss)
{
    struct list_node *n;
    uint32_t sum = 0;

    if (!ss)
        return;
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        const struct sscp_buf *sb = container_of(n, struct sscp_buf, list);
        if (sb->in_flight)
            sum += SSCP_BUF_PLEN(sb);
    }
    assert(ss->flight == sum);
}

static void check_clean_teardown(void)
{
    assert(g_core_live == 0);
    assert(sscp_timer_tree.count == 0);
    assert(list_empty(&sscp_stream_queue));
}

static void pair_open(struct proto_pair *p, uint32_t delay_ms, uint32_t mbps,
                      uint32_t loss_ppm, uint32_t seed, int cc,
                      uint32_t rng_override)
{
    uint64_t limit = (uint64_t)10000U * SSCP_TICK_SCALE;
    uint64_t step;

    memset(p, 0, sizeof(*p));
    p->ea.direction = 0;
    p->eb.direction = 1;
    p->ta.send = vnet_send;
    p->ta.user = &p->ea;
    p->tb.send = vnet_send;
    p->tb.user = &p->eb;

    vnet_init(delay_ms, mbps, loss_ppm, seed);
    assert(sscp_init(16) == 0);
    p->b = sscp_stream_alloc(&p->tb, 2, 1);
    p->a = sscp_stream_alloc(&p->ta, 1, 2);
    assert(p->a && p->b);
    assert(sscp_set_cc(1, cc) == 0);
    assert(sscp_set_cc(2, cc) == 0);
    if (rng_override)
        sscp_rng_state = rng_override;
    assert(sscp_connect(1, 0, NULL, 0) == 0);

    for (step = 0; step < limit; ++step) {
        assert(vnet_step() == 0);
        if (p->a->state == SSCP_ESTABLISHED && p->b->state == SSCP_ESTABLISHED)
            return;
    }
    assert(0 && "handshake timed out");
}

static void pair_close(struct proto_pair *p)
{
    if (!sscp_is_closed(1))
        sscp_stream_free(p->a);
    if (!sscp_is_closed(2))
        sscp_stream_free(p->b);
    sscp_deinit();
    vnet_free();
    check_clean_teardown();
}

static size_t drain_and_verify(int fd, size_t *offset)
{
    uint8_t buf[8192];
    size_t got = 0;
    int n;

    while ((n = sscp_recv(fd, buf, sizeof(buf))) > 0) {
        int i;
        for (i = 0; i < n; ++i)
            assert(buf[i] == pattern_byte(*offset + (size_t)i));
        *offset += (size_t)n;
        got += (size_t)n;
    }
    return got;
}

/* 1. RTO head retransmit allowed when flight >= cwnd, normal sends still gated. */
static int g_rto_blackhole;
static int g_rto_watch;
static int g_rto_head_tx;
static int g_rto_other_tx;
static uint32_t g_rto_head_seq;

static void obs_rto(unsigned dir, int ev, const void *buf, size_t len, uint64_t now)
{
    const struct sscp_hdr *h = buf;
    (void)now;
    if (dir != 0U || ev != VNET_SEND || len < sizeof(*h) || !g_rto_watch)
        return;
    if (ntohs(h->flags) & SSCP_FLAG_DATA) {
        if (ntohl(h->seq) == g_rto_head_seq)
            ++g_rto_head_tx;
        else
            ++g_rto_other_tx;
    }
}

static int64_t flt_blackhole(unsigned dir, const void *buf, size_t len, uint64_t now_us)
{
    (void)buf;
    (void)len;
    (void)now_us;
    if (g_rto_blackhole && dir == 0U)
        return -1;
    return 0;
}

static void run_rto_head_for_cc(int cc)
{
    struct proto_pair p;
    uint8_t data[14 * SSCP_MSS];
    size_t recvd = 0;
    uint64_t step;
    uint64_t half_rto;
    uint32_t snd_nxt_before;
    int saw_rto = 0;

    fill_pattern(data, 0, sizeof(data));
    pair_open(&p, 25, 100, 0, 1, cc, 0);
    g_rto_blackhole = 1;
    g_rto_watch = 0;
    g_rto_head_tx = 0;
    g_rto_other_tx = 0;
    vnet_observe(obs_rto);
    vnet_filter(flt_blackhole);

    /* Wave 1: 4 MSS dropped on wire; their RTO expires first. */
    assert(sscp_send(1, data, 4 * SSCP_MSS) == 0);
    half_rto = (uint64_t)(p.a->rto / 2U);
    for (step = 0; step < half_rto; ++step)
        assert(vnet_step() == 0);
    assert(p.a->flight == 4U * SSCP_MSS);

    /* Wave 2: 6 MSS sent later so they stay in_flight when Wave 1 hits RTO,
     * keeping flight > cwnd after RTO cuts cwnd. Queue 4 more MSS unsent. */
    assert(sscp_send(1, data + 4 * SSCP_MSS, 10 * SSCP_MSS) == 0);
    for (step = 0; step < (uint64_t)60U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        if (p.a->flight == p.a->cwnd)
            break;
    }
    assert(p.a->flight == p.a->cwnd);

    g_rto_head_seq = p.a->snd_una;
    snd_nxt_before = p.a->snd_nxt;
    g_rto_watch = 1;

    for (step = 0; step < (uint64_t)5000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        check_flight_invariant(p.a);
        if (p.a->timeout_count >= 1U) {
            saw_rto = 1;
            /* RTO cut cwnd < flight yet forced 1 head retransmit;
             * unsent segments beyond snd_nxt stayed gated by cwnd. */
            assert(p.a->flight > p.a->cwnd);
            assert(p.a->snd_nxt == snd_nxt_before);
            assert(g_rto_head_tx == 1);
            assert(g_rto_other_tx <= 1);
            break;
        }
    }
    assert(saw_rto == 1);

    /* Restore network and verify full lossless delivery. */
    g_rto_blackhole = 0;
    g_rto_watch = 0;
    for (step = 0; step < (uint64_t)10000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        check_flight_invariant(p.a);
        drain_and_verify(2, &recvd);
        if (recvd == sizeof(data) && p.a->flight == 0U)
            break;
    }
    assert(recvd == sizeof(data));
    pair_close(&p);
}

static void test_rto_head(void)
{
    run_rto_head_for_cc(SSCP_CC_AIMD);
    run_rto_head_for_cc(SSCP_CC_CUBIC);
}

/* 2. Dynamic RACK reordering window scaling, ceiling, and post-recovery decay. */
static uint32_t g_reord_pkts;
static uint32_t g_reord_rtx;
static uint32_t g_reord_hi;
static int g_reord_seen;
static int g_reord_phase;
static uint32_t g_reord_drop_next;
static int g_reord_drops_left;

static void obs_reord(unsigned dir, int ev, const void *buf, size_t len, uint64_t now)
{
    const struct sscp_hdr *h = buf;
    uint32_t seq, plen;
    (void)now;
    if (dir != 0U || ev != VNET_SEND || len < sizeof(*h))
        return;
    if (!(ntohs(h->flags) & SSCP_FLAG_DATA))
        return;
    seq = ntohl(h->seq);
    plen = ntohs(h->len);
    if (!g_reord_seen) {
        g_reord_hi = seq + plen;
        g_reord_seen = 1;
        return;
    }
    if (SSCP_SEQ_LT_32(seq, g_reord_hi))
        ++g_reord_rtx;
    else
        g_reord_hi = seq + plen;
}

static int64_t flt_reord(unsigned dir, const void *buf, size_t len, uint64_t now_us)
{
    const struct sscp_hdr *h = buf;
    (void)now_us;
    if (dir != 0U || len < sizeof(*h) || !(ntohs(h->flags) & SSCP_FLAG_DATA))
        return 0;
    ++g_reord_pkts;
    if (g_reord_phase == 0) {
        if (g_reord_pkts >= 10U && (g_reord_pkts % 5U) == 0U)
            return 15000;
        return 0;
    }
    if (g_reord_drops_left > 0 && g_reord_pkts == g_reord_drop_next) {
        --g_reord_drops_left;
        g_reord_drop_next += 40U;
        return -1;
    }
    return 0;
}

static void test_rack_reorder(void)
{
    struct proto_pair p;
    const size_t total = 2097152;
    uint8_t chunk[16 * SSCP_MSS];
    size_t sent = 0, recvd = 0;
    uint64_t step;
    int saw_reord = 0;
    int saw_decay = 0;
    uint8_t max_mult = 1;

    pair_open(&p, 25, 100, 0, 2, SSCP_CC_AIMD, 0);
    g_reord_pkts = 0;
    g_reord_rtx = 0;
    g_reord_seen = 0;
    g_reord_phase = 0;
    g_reord_drops_left = 0;
    vnet_observe(obs_reord);
    vnet_filter(flt_reord);

    for (step = 0; step < (uint64_t)30000U * SSCP_TICK_SCALE; ++step) {
        while (sent < total && p.a->snd_seq_q - p.a->snd_nxt < 65536U) {
            size_t n = total - sent;
            if (n > sizeof(chunk))
                n = sizeof(chunk);
            fill_pattern(chunk, sent, n);
            if (sscp_send(1, chunk, n) != 0)
                break;
            sent += n;
        }
        assert(vnet_step() == 0);
        assert(p.a->rack_reo_wnd_mult >= 1U && p.a->rack_reo_wnd_mult <= 4U);
        if (p.a->rack_reord)
            saw_reord = 1;
        if (p.a->rack_reo_wnd_mult > max_mult)
            max_mult = p.a->rack_reo_wnd_mult;
        if (g_reord_phase == 0 && max_mult >= 2U && p.a->rack_reo_wnd_persist > 0U &&
            !p.a->fr_active) {
            /* Phase 2: stop reordering and inject isolated clean recoveries so
             * rack_reo_wnd_persist decays to 0 and mult returns to 1. */
            g_reord_phase = 1;
            g_reord_drops_left = 20;
            g_reord_drop_next = g_reord_pkts + 30U;
        }
        if (g_reord_phase == 1 && p.a->rack_reo_wnd_persist == 0U &&
            p.a->rack_reo_wnd_mult == 1U) {
            saw_decay = 1;
            g_reord_drops_left = 0;
        }
        drain_and_verify(2, &recvd);
        if (recvd == total && p.a->flight == 0U)
            break;
    }
    assert(recvd == total);
    assert(saw_reord == 1);
    assert(max_mult >= 2U && max_mult <= 4U);
    assert(saw_decay == 1);
    printf("proto_rack_reorder: max_mult=%u decayed=%d obs_rtx=%u\n",
           (unsigned)max_mult, saw_decay, g_reord_rtx);
    pair_close(&p);
}

/* 3. Timestamp RTT sampling obeys dt >= max(srtt >> 4, 1 ms) and filters invalid echoes. */
static uint32_t g_rtt_pkts;
static int g_rtt_dropped;

static int64_t flt_rtt_drop_one(unsigned dir, const void *buf, size_t len, uint64_t now_us)
{
    const struct sscp_hdr *h = buf;
    (void)now_us;
    if (dir != 0U || len < sizeof(*h) || !(ntohs(h->flags) & SSCP_FLAG_DATA))
        return 0;
    ++g_rtt_pkts;
    if (!g_rtt_dropped && g_rtt_pkts == 20U) {
        g_rtt_dropped = 1;
        return -1;
    }
    return 0;
}

static void test_rtt_sample(void)
{
    struct proto_pair p;
    const size_t total = 131072;
    uint8_t chunk[16 * SSCP_MSS];
    size_t sent = 0, recvd = 0;
    uint64_t step, prev_ts;
    uint32_t prev_srtt;
    uint32_t updates = 0;
    uint32_t srtt_before;
    uint64_t ts_before;
    struct sscp_hdr bogus;

    pair_open(&p, 25, 100, 0, 3, SSCP_CC_AIMD, 0);
    g_rtt_pkts = 0;
    g_rtt_dropped = 0;
    vnet_filter(flt_rtt_drop_one);
    prev_ts = p.a->rtt_sample_ts;
    prev_srtt = p.a->srtt;

    for (step = 0; step < (uint64_t)10000U * SSCP_TICK_SCALE; ++step) {
        while (sent < total && p.a->snd_seq_q - p.a->snd_nxt < 65536U) {
            size_t n = total - sent;
            if (n > sizeof(chunk))
                n = sizeof(chunk);
            fill_pattern(chunk, sent, n);
            if (sscp_send(1, chunk, n) != 0)
                break;
            sent += n;
        }
        assert(vnet_step() == 0);
        if (p.a->rtt_sample_ts != prev_ts) {
            if (prev_srtt > 0U) {
                uint32_t min_gap = prev_srtt >> 4;
                if (min_gap < SSCP_TICK_SCALE)
                    min_gap = SSCP_TICK_SCALE;
                assert(SSCP_SEQ_GEQ_64(p.a->rtt_sample_ts, prev_ts + (uint64_t)min_gap));
            }
            prev_ts = p.a->rtt_sample_ts;
            prev_srtt = p.a->srtt;
            ++updates;
        }
        drain_and_verify(2, &recvd);
        if (recvd == total && p.a->flight == 0U)
            break;
    }
    assert(recvd == total);
    assert(g_rtt_dropped == 1);
    assert(updates >= 4U);

    /* Advance past sample interval, then feed zero and absurd timestamps: must be ignored. */
    for (step = 0; step < (uint64_t)100U * SSCP_TICK_SCALE; ++step)
        assert(vnet_step() == 0);
    srtt_before = p.a->srtt;
    ts_before = p.a->rtt_sample_ts;

    memset(&bogus, 0, sizeof(bogus));
    bogus.seq = htonl(p.b->snd_nxt);
    bogus.ack = htonl(p.a->snd_una);
    bogus.wnd = htonl(p.b->rcv_wnd);
    bogus.flags = htons(SSCP_FLAG_ACK);
    bogus.fd = htonl(1);
    bogus.time_val = 0;
    bogus.cksum = in_checksum(&bogus, sizeof(bogus));
    assert(sscp_input(NULL, &bogus, sizeof(bogus)) == 0);
    assert(p.a->srtt == srtt_before && p.a->rtt_sample_ts == ts_before);

    bogus.time_val = htonl((uint32_t)sscp_now_time() - (SSCP_RTT_SAMPLE_MAX + 5000U));
    bogus.cksum = 0;
    bogus.cksum = in_checksum(&bogus, sizeof(bogus));
    assert(sscp_input(NULL, &bogus, sizeof(bogus)) == 0);
    assert(p.a->srtt == srtt_before && p.a->rtt_sample_ts == ts_before);

    pair_close(&p);
}

/* 4. Plain ACK omits SACK extension (30B); hole emits SACK and preserves flight invariant. */
static uint32_t g_sack_data_tx;
static int g_sack_dropped;
static uint32_t g_plain_ack_30b;
static uint32_t g_sack_before_drop;
static uint32_t g_sack_after_drop;

static void obs_sack(unsigned dir, int ev, const void *buf, size_t len, uint64_t now)
{
    const struct sscp_hdr *h = buf;
    uint16_t flags;
    (void)now;
    if (dir != 1U || ev != VNET_SEND || len < sizeof(*h))
        return;
    flags = ntohs(h->flags);
    if (!(flags & SSCP_FLAG_ACK) || (flags & SSCP_FLAG_FIN))
        return;
    if (flags & SSCP_FLAG_SACK) {
        assert(len > sizeof(*h));
        if (g_sack_dropped)
            ++g_sack_after_drop;
        else
            ++g_sack_before_drop;
    } else {
        assert(len == sizeof(*h));
        ++g_plain_ack_30b;
    }
}

static int64_t flt_sack(unsigned dir, const void *buf, size_t len, uint64_t now_us)
{
    const struct sscp_hdr *h = buf;
    (void)now_us;
    if (dir != 0U || len < sizeof(*h) || !(ntohs(h->flags) & SSCP_FLAG_DATA))
        return 0;
    ++g_sack_data_tx;
    if (!g_sack_dropped && g_sack_data_tx == 25U) {
        g_sack_dropped = 1;
        return -1;
    }
    return 0;
}

static void test_sack_omit(void)
{
    struct proto_pair p;
    const size_t total = 65536;
    uint8_t chunk[16 * SSCP_MSS];
    size_t sent = 0, recvd = 0;
    uint64_t step;

    pair_open(&p, 25, 100, 0, 4, SSCP_CC_AIMD, 0);
    g_sack_data_tx = 0;
    g_sack_dropped = 0;
    g_plain_ack_30b = 0;
    g_sack_before_drop = 0;
    g_sack_after_drop = 0;
    vnet_observe(obs_sack);
    vnet_filter(flt_sack);

    for (step = 0; step < (uint64_t)10000U * SSCP_TICK_SCALE; ++step) {
        while (sent < total && p.a->snd_seq_q - p.a->snd_nxt < 65536U) {
            size_t n = total - sent;
            if (n > sizeof(chunk))
                n = sizeof(chunk);
            fill_pattern(chunk, sent, n);
            if (sscp_send(1, chunk, n) != 0)
                break;
            sent += n;
        }
        assert(vnet_step() == 0);
        check_flight_invariant(p.a);
        drain_and_verify(2, &recvd);
        if (recvd == total && p.a->flight == 0U)
            break;
    }
    assert(recvd == total);
    assert(g_plain_ack_30b > 0U);
    assert(g_sack_before_drop == 0U);
    assert(g_sack_after_drop > 0U);
    pair_close(&p);
}

/* 5. Zero-window persist probing and recovery once receiver drains. */
static uint32_t g_ping_probes;

static void obs_zero_wnd(unsigned dir, int ev, const void *buf, size_t len, uint64_t now)
{
    const struct sscp_hdr *h = buf;
    (void)now;
    if (dir == 0U && ev == VNET_SEND && len >= sizeof(*h) &&
        (ntohs(h->flags) & SSCP_FLAG_PING))
        ++g_ping_probes;
}

static void test_zero_window(void)
{
    struct proto_pair p;
    const size_t total = 65536;
    uint8_t data[65536];
    size_t recvd = 0;
    uint64_t step;
    int saw_zero = 0;

    fill_pattern(data, 0, sizeof(data));
    pair_open(&p, 10, 100, 0, 5, SSCP_CC_AIMD, 0);
    g_ping_probes = 0;
    vnet_observe(obs_zero_wnd);
    assert(sscp_send(1, data, total) == 0);

    /* Do not call sscp_recv on B until A sees snd_wnd == 0 and sends persist probe. */
    for (step = 0; step < (uint64_t)6000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        if (p.a->snd_wnd == 0U)
            saw_zero = 1;
        if (saw_zero && g_ping_probes >= 1U)
            break;
    }
    assert(saw_zero == 1);
    assert(g_ping_probes >= 1U);

    /* Now drain B and verify full delivery. */
    for (step = 0; step < (uint64_t)10000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        check_flight_invariant(p.a);
        drain_and_verify(2, &recvd);
        if (recvd == total && p.a->flight == 0U)
            break;
    }
    assert(recvd == total);
    pair_close(&p);
}

/* 6. sscp_send is bounded by SEND_MEM_MAX (not snd_wnd) and rolls back atomically on OOM/NOBUF. */
static void test_send_enqueue(void)
{
    struct proto_pair p;
    uint8_t data[65536];
    uint64_t step;
    uint32_t q_before;
    size_t wmem_before;

    fill_pattern(data, 0, sizeof(data));
    pair_open(&p, 10, 100, 0, 6, SSCP_CC_AIMD, 0);
    assert(sscp_send(1, data, sizeof(data)) == 0);

    for (step = 0; step < (uint64_t)3000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        if (p.a->snd_wnd == 0U)
            break;
    }
    assert(p.a->snd_wnd == 0U);

    /* Enqueue must still succeed even when peer window is zero. */
    assert(sscp_send(1, data, 4 * SSCP_MSS) == 0);

    q_before = p.a->snd_q_count;
    wmem_before = p.a->snd_wmem;

    /* Exceeding SEND_MEM_MAX must fail cleanly with SSCP_ERR_NOBUF. */
    assert(sscp_send(1, data, (size_t)SSCP_SEND_MEM_MAX + 1U) == SSCP_ERR_NOBUF);
    assert(p.a->snd_q_count == q_before && p.a->snd_wmem == wmem_before);

    /* Mid-fragment allocation failure must roll back cleanly with zero leak. */
    g_alloc_fail_after = 2;
    assert(sscp_send(1, data, 4 * SSCP_MSS) == SSCP_ERR_NOMEM);
    g_alloc_fail_after = -1;
    assert(p.a->snd_q_count == q_before && p.a->snd_wmem == wmem_before);

    pair_close(&p);
}

/* 7. Partially overlapping segment before rcv_nxt is dropped without corrupting stream. */
static void test_rx_overlap(void)
{
    struct proto_pair p;
    uint8_t data[4 * SSCP_MSS];
    uint8_t pkt[sizeof(struct sscp_hdr) + SSCP_MSS];
    struct sscp_hdr *sh = (struct sscp_hdr *)pkt;
    size_t recvd = 0;
    uint32_t rcv_before;
    uint64_t step;

    fill_pattern(data, 0, sizeof(data));
    pair_open(&p, 10, 100, 0, 7, SSCP_CC_AIMD, 0);

    /* Deliver first 2 MSS cleanly. */
    assert(sscp_send(1, data, 2 * SSCP_MSS) == 0);
    for (step = 0; step < (uint64_t)2000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        drain_and_verify(2, &recvd);
        if (recvd == 2 * SSCP_MSS && p.a->flight == 0U)
            break;
    }
    assert(recvd == 2 * SSCP_MSS);
    rcv_before = p.b->rcv_nxt;

    /* Inject forged partial-overlap segment: seq = rcv_nxt - MSS/2, len = MSS. */
    memset(pkt, 0xEE, sizeof(pkt));
    memset(sh, 0, sizeof(*sh));
    sh->seq = htonl(rcv_before - (SSCP_MSS / 2U));
    sh->ack = htonl(p.a->rcv_nxt);
    sh->pkt_id = htonl(999U);
    sh->wnd = htonl(p.a->rcv_wnd);
    sh->len = htons(SSCP_MSS);
    sh->flags = htons(SSCP_FLAG_DATA);
    sh->fd = htonl(2);
    sh->cksum = in_checksum(pkt, sizeof(pkt));
    assert(sscp_input(NULL, pkt, sizeof(pkt)) == 0);
    assert(p.b->rcv_nxt == rcv_before);
    assert(drain_and_verify(2, &recvd) == 0);

    /* Subsequent real segments deliver seamlessly. */
    assert(sscp_send(1, data + 2 * SSCP_MSS, 2 * SSCP_MSS) == 0);
    for (step = 0; step < (uint64_t)2000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        drain_and_verify(2, &recvd);
        if (recvd == sizeof(data) && p.a->flight == 0U)
            break;
    }
    assert(recvd == sizeof(data));
    pair_close(&p);
}

/* 8. Lifecycle idempotency/deinit, NULL recv guard, and control retry backoff clamp. */
static void test_lifecycle_guards(void)
{
    struct vnet_endpoint ea = {0};
    struct sscp_transport_class ta = {.send = vnet_send, .user = &ea};
    struct sscp_stream *s;
    uint64_t step;

    vnet_init(10, 100, 0, 8);
    assert(sscp_init(16) == 0);
    assert(sscp_init(16) == 0);

    s = sscp_stream_alloc(&ta, 1, 2);
    assert(s != NULL);
    assert(sscp_recv(1, NULL, 10) < 0);
    assert(sscp_recv(1, NULL, 0) == 0);

    sscp_deinit();
    check_clean_teardown();

    /* Re-init and verify blackholed CONNECT exhausts retries cleanly without UB. */
    assert(sscp_init(16) == 0);
    g_rto_blackhole = 1;
    vnet_filter(flt_blackhole);
    s = sscp_stream_alloc(&ta, 1, 2);
    assert(s != NULL);
    assert(sscp_connect(1, 0, NULL, 0) == 0);
    for (step = 0; step < (uint64_t)120000U * SSCP_TICK_SCALE; ++step) {
        assert(vnet_step() == 0);
        if (sscp_is_closed(1))
            break;
    }
    assert(sscp_is_closed(1));
    sscp_deinit();
    vnet_free();
    check_clean_teardown();
}

/* 9. Full transfer crossing 32-bit sequence wraparound (0xFFFFF000 -> 0x0000xxxx) with loss. */
static void test_seq_wrap(void)
{
    struct proto_pair p;
    const size_t total = 65536;
    uint8_t chunk[16 * SSCP_MSS];
    size_t sent = 0, recvd = 0;
    uint64_t step;

    /* 0xb9bdf3e0 -> xorshift32() == 0xFFFFF000, so 64 KiB crosses UINT32_MAX. */
    pair_open(&p, 15, 100, 10000, 9, SSCP_CC_PROB, 0xb9bdf3e0U);
    assert(p.a->iss == 0xFFFFF000U);

    for (step = 0; step < (uint64_t)20000U * SSCP_TICK_SCALE; ++step) {
        while (sent < total && p.a->snd_seq_q - p.a->snd_nxt < 65536U) {
            size_t n = total - sent;
            if (n > sizeof(chunk))
                n = sizeof(chunk);
            fill_pattern(chunk, sent, n);
            if (sscp_send(1, chunk, n) != 0)
                break;
            sent += n;
        }
        assert(vnet_step() == 0);
        check_flight_invariant(p.a);
        drain_and_verify(2, &recvd);
        if (recvd == total && p.a->flight == 0U)
            break;
    }
    assert(recvd == total);
    assert(p.a->snd_una < 0x100000U);
    pair_close(&p);
}

static uint32_t g_debt_tx_cnt;
static int g_debt_fail_left;

static int debt_mock_send(void *user, const void *buf, size_t len)
{
    (void)user;
    (void)buf;
    (void)len;
    if (g_debt_fail_left > 0) {
        --g_debt_fail_left;
        return -1;
    }
    ++g_debt_tx_cnt;
    return 0;
}

/* 10. Scheduler debt: smooth catch-up without bursting, zero false debt, 2*R cap. */
static void test_pacing_debt(void)
{
    struct sscp_transport_class tc = { .send = debt_mock_send, .user = NULL };
    struct sscp_stream *s;
    struct sscp_aimd_ctx *ac;
    uint8_t payload[10 * SSCP_MSS];
    uint64_t t_due;
    uint64_t prev_debt;
    uint64_t h_q32;
    uint64_t next_q32;

    g_debt_tx_cnt = 0;
    g_debt_fail_left = 0;
    memset(payload, 0x5a, sizeof(payload));

    vnet_init(10, 100, 0, 1);
    assert(sscp_init(16) == 0);
    s = sscp_stream_alloc(&tc, 1, 2);
    assert(s != NULL);
    assert(sscp_set_cc(1, SSCP_CC_AIMD) == 0);

    s->state = SSCP_ESTABLISHED;
    s->cwnd = 10U * SSCP_MSS;
    s->snd_wnd = 64U * SSCP_MSS;
    s->srtt = 10U * SSCP_TICK_SCALE;
    s->rtt_jitter = 0;
    s->rto = 200U * SSCP_TICK_SCALE;
    ac = s->cc_ctx;
    ac->ssthresh = s->cwnd;

    /* Enqueue 10 MSS: 1st packet goes immediately at t=0, next scheduled at t=1 ms. */
    assert(sscp_send(1, payload, sizeof(payload)) == 0);
    assert(g_debt_tx_cnt == 1U);
    assert(s->pacing_debt_q32 == 0ULL);
    t_due = s->pacing_next_time;
    assert(t_due == (uint64_t)SSCP_TICK_SCALE);

    /* Simulate 10 ms OS late wakeup (10*h overdue): must NOT burst 10 packets. */
    assert(vnet_step_to(t_due + (uint64_t)10U * SSCP_TICK_SCALE) == 0);
    assert(s->pacing_debt_q32 > 0ULL);
    if (SSCP_TICK_SCALE == 1U) {
        /* 1 ms coarse clock: h* = 0.5 ms -> exactly 2 pkts/tick, smoothly decaying. */
        assert(g_debt_tx_cnt == 3U);
        prev_debt = s->pacing_debt_q32;
        assert(vnet_step() == 0);
        assert(g_debt_tx_cnt == 5U);
        assert(s->pacing_debt_q32 < prev_debt);
        prev_debt = s->pacing_debt_q32;
        assert(vnet_step() == 0);
        assert(g_debt_tx_cnt == 7U);
        assert(s->pacing_debt_q32 < prev_debt);
    } else {
        /* Fine clock: only 1 packet on wakeup, next slot at +0.5 ms (500 us). */
        assert(g_debt_tx_cnt == 2U);
        assert(s->pacing_next_time == sscp_now_time() + (uint64_t)(SSCP_TICK_SCALE / 2U));
    }

    /* Check Q16 compression accuracy: R=100 ms, d=450 us, h=100 us -> h* ~= 99.55 us. */
    s->srtt = 100000U;
    s->pacing_debt_q32 = 450ULL << SSCP_PACING_SHIFT;
    h_q32 = 100ULL << SSCP_PACING_SHIFT;
    next_q32 = sscp_pacing_apply_debt(s, h_q32);
    assert((next_q32 >> SSCP_PACING_SHIFT) == 99ULL);
    assert((uint32_t)next_q32 > (uint32_t)(0.54 * 4294967296.0));
    assert((uint32_t)next_q32 < (uint32_t)(0.56 * 4294967296.0));

    /* Fast recovery preserves debt (random loss), while timeout clears debt. */
    s->fr_active = 1;
    assert(sscp_pacing_apply_debt(s, h_q32) < h_q32);
    assert(s->pacing_debt_q32 > 0ULL);
    s->fr_active = 0;

    s->timeout_count = 1;
    assert(sscp_pacing_apply_debt(s, h_q32) == h_q32);
    assert(s->pacing_debt_q32 == 0ULL);
    s->timeout_count = 0;

    /* 2*R debt cap on extreme OS stall (10*R overdue). */
    s->srtt = 10U * SSCP_TICK_SCALE;
    s->pacing_next_time = sscp_now_time();
    s->pacing_frac_q32 = 0;
    sscp_pacing_catchup(s, sscp_now_time() + (uint64_t)100U * SSCP_TICK_SCALE);
    assert(s->pacing_debt_q32 == ((uint64_t)20U * SSCP_TICK_SCALE) << SSCP_PACING_SHIFT);

    /* RTO and idle reset must clear debt. */
    sscp_output_rto(s);
    assert(s->pacing_debt_q32 == 0ULL);

    s->pacing_debt_q32 = (uint64_t)5U << SSCP_PACING_SHIFT;
    sscp_timer_delete(&s->t_pacing);
    s->pacing_next_time = sscp_now_time();
    sscp_pacing_reset_idle(s, sscp_now_time() + (uint64_t)5U * SSCP_TICK_SCALE);
    assert(s->pacing_debt_q32 == 0ULL);

    /* send() < 0 retry must clear debt and avoid turning 1 ms backoff into debt. */
    s->pacing_debt_q32 = (uint64_t)5U << SSCP_PACING_SHIFT;
    s->pacing_next_time = sscp_now_time();
    g_debt_fail_left = 1;
    sscp_output_loop(s, sscp_now_time());
    assert(s->pacing_debt_q32 == 0ULL);
    assert(s->pacing_next_time == sscp_now_time() + SSCP_TICK_SCALE);
    assert(vnet_step_to(sscp_now_time() + SSCP_TICK_SCALE) == 0);
    assert(s->pacing_debt_q32 == 0ULL);

    sscp_stream_free(s);
    sscp_deinit();
    vnet_free();
    check_clean_teardown();
}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    if (!strcmp(argv[1], "rto_head"))
        test_rto_head();
    else if (!strcmp(argv[1], "rack_reorder"))
        test_rack_reorder();
    else if (!strcmp(argv[1], "rtt_sample"))
        test_rtt_sample();
    else if (!strcmp(argv[1], "sack_omit"))
        test_sack_omit();
    else if (!strcmp(argv[1], "zero_window"))
        test_zero_window();
    else if (!strcmp(argv[1], "send_enqueue"))
        test_send_enqueue();
    else if (!strcmp(argv[1], "rx_overlap"))
        test_rx_overlap();
    else if (!strcmp(argv[1], "lifecycle_guards"))
        test_lifecycle_guards();
    else if (!strcmp(argv[1], "seq_wrap"))
        test_seq_wrap();
    else if (!strcmp(argv[1], "pacing_debt"))
        test_pacing_debt();
    else
        return 2;
    return 0;
}
