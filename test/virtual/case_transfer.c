#include "sscp.h"
#include "vnet.h"
#include "../common/transfer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#define MAX_FLOWS 1024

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

static uint64_t retrans_packets;
static uint64_t data_tx_packets;
static uint64_t timeouts_a[MAX_FLOWS], timeouts_b[MAX_FLOWS];
static uint64_t srtt_samples, srtt_sum;
static uint32_t srtt_max;
static uint32_t highest_seq[MAX_FLOWS][2];
static uint64_t wire_unique_bytes[MAX_FLOWS][2];
static uint64_t wire_total_tx_bytes;
static int data_seen[MAX_FLOWS][2], sequence_ok = 1;
static int g_num_flows = 1;
static void (*timeout_handler_a[MAX_FLOWS])(struct sscp_stream *);
static void (*timeout_handler_b[MAX_FLOWS])(struct sscp_stream *);
static struct sscp_cc_ops wrap_ops_a[MAX_FLOWS], wrap_ops_b[MAX_FLOWS];
static struct vnet_endpoint g_ep_a[MAX_FLOWS], g_ep_b[MAX_FLOWS];
static struct sscp_transport_class g_ta[MAX_FLOWS], g_tb[MAX_FLOWS];
static int g_cc_list[MAX_FLOWS];
static uint64_t g_last_deliv[MAX_FLOWS], g_steady_base[MAX_FLOWS];

static uint32_t *g_qdelays;
static size_t g_qdelay_n, g_qdelay_cap;
static uint64_t g_steady_tick_qd;
static uint8_t g_flow_dirty[MAX_FLOWS];
static int g_dirty_list[MAX_FLOWS], g_dirty_batch[MAX_FLOWS];
static int g_dirty_n, g_track_dirty;

static FILE *g_pkt_csv, *g_state_csv, *g_deliv_csv;

static void mark_flow_dirty(unsigned fid)
{
    if (g_track_dirty && fid < (unsigned)g_num_flows && !g_flow_dirty[fid]) {
        g_flow_dirty[fid] = 1;
        g_dirty_list[g_dirty_n++] = (int)fid;
    }
}

static void on_qdelay(unsigned direction, uint64_t q_ns, uint64_t now)
{
    uint64_t us;

    if (direction != 0U || now < g_steady_tick_qd)
        return;
    if (g_qdelay_n == g_qdelay_cap) {
        size_t ncap = g_qdelay_cap ? g_qdelay_cap * 2U : 65536U;
        uint32_t *p = (uint32_t *)realloc(g_qdelays, ncap * sizeof(*p));
        if (!p)
            return;
        g_qdelays = p;
        g_qdelay_cap = ncap;
    }
    us = q_ns / 1000ULL;
    g_qdelays[g_qdelay_n++] = (us > UINT32_MAX) ? UINT32_MAX : (uint32_t)us;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va > vb) - (va < vb);
}

static double qdelay_pct_ms(double p)
{
    size_t idx;

    if (!g_qdelay_n)
        return 0.0;
    idx = (size_t)(p * (double)(g_qdelay_n - 1U));
    if (idx >= g_qdelay_n)
        idx = g_qdelay_n - 1U;
    return (double)g_qdelays[idx] / 1000.0;
}

static unsigned flow_from_fd(int fd)
{
    if (fd <= 0)
        return 0;
    return (unsigned)((fd - 1) / 2);
}

static void count_timeout(struct sscp_stream *ss)
{
    unsigned fid = flow_from_fd(ss->src_fd);
    if (fid >= MAX_FLOWS)
        return;
    if (ss->src_fd & 1) {
        ++timeouts_a[fid];
        if (timeout_handler_a[fid])
            timeout_handler_a[fid](ss);
    } else {
        ++timeouts_b[fid];
        if (timeout_handler_b[fid])
            timeout_handler_b[fid](ss);
    }
}

static void observe(unsigned direction, int event, const void *buf, size_t len, uint64_t now)
{
    const struct sscp_hdr *h = buf;
    struct sscp_stream *s;
    uint32_t seq, ack, bytes;
    uint16_t flags;
    int dst_fd;
    unsigned fid;
    uint64_t now_us;

    if (len < sizeof(*h)) { sequence_ok = 0; return; }
    flags = ntohs(h->flags);
    bytes = ntohs(h->len);
    seq = ntohl(h->seq);
    ack = ntohl(h->ack);
    dst_fd = (int)ntohl(h->fd);
    fid = flow_from_fd(dst_fd);
    if (fid >= (unsigned)g_num_flows)
        fid = 0;
    now_us = (uint64_t)now * 1000ULL / SSCP_TICK_SCALE;

    if (g_pkt_csv && (event == VNET_SEND || event == VNET_ARRIVAL)) {
        fprintf(g_pkt_csv, "%" PRIu64 ",%u,%u,%s,%u,%u,%u,%u\n",
                now_us, fid, direction,
                event == VNET_SEND ? "tx" : "rx",
                seq, ack, (unsigned)len, (unsigned)flags);
    }

    if (event == VNET_SEND || event == VNET_INPUT_RETURNED)
        mark_flow_dirty(fid);

    if (event == VNET_SEND && direction == 0U)
        wire_total_tx_bytes += len;

    if (event == VNET_SEND && (flags & SSCP_FLAG_DATA)) {
        ++data_tx_packets;
        if (!data_seen[fid][direction]) {
            highest_seq[fid][direction] = seq;
            data_seen[fid][direction] = 1;
        }
        if (len != sizeof(*h) + bytes || !bytes) sequence_ok = 0;
        if (SSCP_SEQ_LT_32(seq, highest_seq[fid][direction])) ++retrans_packets;
        else {
            if (seq != highest_seq[fid][direction]) sequence_ok = 0;
            highest_seq[fid][direction] = seq + bytes;
            wire_unique_bytes[fid][direction] += bytes;
        }
    }
    if (direction != 1U || event != VNET_INPUT_RETURNED || !(flags & SSCP_FLAG_ACK))
        return;
    s = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)dst_fd);
    if (!s) return;
    if (s->srtt) {
        srtt_sum += s->srtt;
        ++srtt_samples;
        if (s->srtt > srtt_max) srtt_max = s->srtt;
    }
    if (g_state_csv) {
        fprintf(g_state_csv, "%" PRIu64 ",%u,%u,%u,%" PRIu64 ",%" PRIu64 "\n",
                now_us, fid, s->cwnd, s->flight,
                (uint64_t)s->srtt * 1000ULL / SSCP_TICK_SCALE,
                (uint64_t)s->rto * 1000ULL / SSCP_TICK_SCALE);
    }
}

static void check_invariants(int check_flight)
{
    struct list_node *node;
    struct sscp_stream *s;
    uint32_t end;

    for (node = sscp_stream_queue.next; node != &sscp_stream_queue; node = node->next) {
        s = container_of(node, struct sscp_stream, node);
        end = s->snd_seq_q;
        if (s->state == SSCP_FIN_WAIT || s->state == SSCP_LAST_ACK) ++end;
        if (SSCP_SEQ_GT_32(s->snd_una, s->snd_nxt) || SSCP_SEQ_GT_32(s->snd_nxt, end))
            sequence_ok = 0;
        if (check_flight) {
            struct list_node *bn;
            uint32_t sum = 0;
            for (bn = s->snd_q.next; bn != &s->snd_q; bn = bn->next) {
                struct sscp_buf *sb = container_of(bn, struct sscp_buf, list);
                if (sb->in_flight)
                    sum += SSCP_BUF_PLEN(sb);
            }
            if (s->flight != sum)
                sequence_ok = 0;
        }
    }
}

static int parse_cc_token(const char *tok)
{
    if (!strcmp(tok, "0") || !strcmp(tok, "prob") || !strcmp(tok, "PROB"))
        return SSCP_CC_PROB;
    if (!strcmp(tok, "1") || !strcmp(tok, "aimd") || !strcmp(tok, "AIMD"))
        return SSCP_CC_AIMD;
    if (!strcmp(tok, "2") || !strcmp(tok, "cubic") || !strcmp(tok, "CUBIC"))
        return SSCP_CC_CUBIC;
    return -1;
}

static int parse_cc_list(const char *arg, int *out, int max_n)
{
    char buf[256];
    char *p, *comma;
    int n = 0;

    if (strlen(arg) >= sizeof(buf))
        return -1;
    strcpy(buf, arg);
    p = buf;
    while (*p && n < max_n) {
        int id;
        comma = strchr(p, ',');
        if (comma) *comma = '\0';
        id = parse_cc_token(p);
        if (id < 0) return -1;
        out[n++] = id;
        if (!comma) break;
        p = comma + 1;
    }
    return n > 0 ? n : -1;
}

static int parse_jitter_mode(const char *tok)
{
    if (!strcmp(tok, "none"))
        return NETLINK_JITTER_NONE;
    if (!strcmp(tok, "uniform"))
        return NETLINK_JITTER_UNIFORM;
    if (!strcmp(tok, "exp"))
        return NETLINK_JITTER_EXP;
    return -1;
}

static const char *jitter_mode_name(enum netlink_jitter_mode mode)
{
    if (mode == NETLINK_JITTER_UNIFORM)
        return "uniform";
    if (mode == NETLINK_JITTER_EXP)
        return "exp";
    return "none";
}

static int parse_bw_schedule(const char *arg, struct netlink_bw_seg *out, size_t max_n)
{
    char buf[512];
    char *p;
    size_t n = 0U;

    if (strlen(arg) >= sizeof(buf))
        return -1;
    strcpy(buf, arg);
    p = buf;
    while (*p) {
        char *colon;
        char *comma;
        char *end1;
        char *end2;
        uint64_t ms;
        double mbps;

        if (n >= max_n)
            return -1;
        comma = strchr(p, ',');
        if (comma)
            *comma = '\0';
        colon = strchr(p, ':');
        if (!colon)
            return -1;
        *colon = '\0';
        ms = strtoull(p, &end1, 10);
        mbps = strtod(colon + 1, &end2);
        if (end1 == p || *end1 || end2 == colon + 1 || *end2 || mbps < 0.0)
            return -1;
        if (n > 0U && ms * 1000000ULL <= out[n - 1U].start_ns)
            return -1;
        out[n].start_ns = ms * 1000000ULL;
        out[n].rate_bps = (uint64_t)(mbps * 125000.0 + 0.5);
        n++;
        if (!comma)
            break;
        p = comma + 1;
    }
    return n > 0U ? (int)n : -1;
}

int main(int argc, char **argv)
{
    uint64_t total = UINT64_C(1073741824), steps = 0, max_steps;
    uint32_t delay = 10, rate = 100, loss = 0, seed = 1, timeout = 36000000;
    uint32_t backlog = TRANSFER_SEND_BACKLOG_BYTES;
    int backlog_explicit = 0;
    uint32_t queue_packets = 0, queue_ms = 0, seconds = 0, steady_s = 0;
    uint64_t queue_bytes = 0ULL;
    uint32_t rev_mbps = 0, rev_delay_ms = 0, rev_loss_ppm = 0;
    int rev_mbps_set = 0, rev_delay_set = 0, rev_loss_set = 0;
    uint32_t ge_loss_ppm = 0, ge_burst_ms = 20;
    uint32_t sine_period_ms = 0, sine_alpha_pct = 50;
    uint32_t reorder_ppm = 0, reorder_delay_ms = 0;
    enum netlink_jitter_mode jitter_mode = NETLINK_JITTER_NONE;
    uint32_t jitter_ms = 0;
    int preserve_order = 0;
    struct netlink_bw_seg bw_segs[64];
    int bw_n = 0;
    uint32_t bw_period_ms = 0;
    const char *bw_schedule_str = "";
    uint32_t policer_burst = 0, blackout_start_ms = 0, blackout_ms = 0;
    const char *trace_dir = NULL;
    const char *series_csv_path = NULL;
    const char *record_path = NULL;
    const char *replay_path = NULL;
    FILE *rec_fp = NULL;
    FILE *rep_fp = NULL;
    FILE *series_fp = NULL;
    int cc = SSCP_CC_AIMD;
    int cc_list_len = 0;
    int flows = 1;
    struct transfer *a, *b;
    int steady_captured = 0;
    uint64_t steady_tick = 0, sample_ticks = 0, next_sample_tick = 0;
    uint64_t steady_wire_tx_bytes = 0, steady_qdrop_bytes = 0;
    FILE *summary;
    double srtt_avg, jain = 1.0, steady_jain = 1.0, wire_amp = 1.0, offer_amp = 1.0, steady_mbps = 0.0;
    double qdelay_p50_ms = 0.0, qdelay_p95_ms = 0.0, qdelay_p99_ms = 0.0;
    uint64_t sum_sent = 0, sum_recv = 0, sum_steady = 0, sum_rto_a = 0, sum_rto_b = 0;
    int completed_flows = 0, zero_delivery_flows = 0, steady_zero_flows = 0;
    int jain_valid = 0, steady_jain_valid = 0, aborted = 0;
    int checksum_ok = 1, cleanup_ok, ok = 0;
    int i, f;

    for (i = 1; i < argc; i += 2) {
        uint64_t value = 0;
        char *end = NULL;
        if (i + 1 >= argc) return 2;
        if (!strcmp(argv[i], "--trace-dir")) {
            trace_dir = argv[i + 1];
            continue;
        }
        if (!strcmp(argv[i], "--series-csv")) {
            series_csv_path = argv[i + 1];
            continue;
        }
        if (!strcmp(argv[i], "--record-events")) {
            record_path = argv[i + 1];
            continue;
        }
        if (!strcmp(argv[i], "--replay-events")) {
            replay_path = argv[i + 1];
            continue;
        }
        if (!strcmp(argv[i], "--cc-list")) {
            cc_list_len = parse_cc_list(argv[i + 1], g_cc_list, MAX_FLOWS);
            if (cc_list_len < 0) return 2;
            continue;
        }
        if (!strcmp(argv[i], "--jitter-mode")) {
            int jm = parse_jitter_mode(argv[i + 1]);
            if (jm < 0) return 2;
            jitter_mode = (enum netlink_jitter_mode)jm;
            continue;
        }
        if (!strcmp(argv[i], "--bw-schedule")) {
            bw_n = parse_bw_schedule(argv[i + 1], bw_segs, 64U);
            if (bw_n < 0) return 2;
            bw_schedule_str = argv[i + 1];
            continue;
        }
        value = strtoull(argv[i + 1], &end, 10);
        if (*end) return 2;
        if (!strcmp(argv[i], "--bytes")) total = value;
        else if (!strcmp(argv[i], "--seconds")) seconds = (uint32_t)value;
        else if (!strcmp(argv[i], "--steady-s")) steady_s = (uint32_t)value;
        else if (!strcmp(argv[i], "--flows")) flows = (int)value;
        else if (!strcmp(argv[i], "--delay-ms")) delay = (uint32_t)value;
        else if (!strcmp(argv[i], "--mbps")) rate = (uint32_t)value;
        else if (!strcmp(argv[i], "--loss-ppm")) loss = (uint32_t)value;
        else if (!strcmp(argv[i], "--rev-mbps")) { rev_mbps = (uint32_t)value; rev_mbps_set = 1; }
        else if (!strcmp(argv[i], "--rev-delay-ms")) { rev_delay_ms = (uint32_t)value; rev_delay_set = 1; }
        else if (!strcmp(argv[i], "--rev-loss-ppm")) { rev_loss_ppm = (uint32_t)value; rev_loss_set = 1; }
        else if (!strcmp(argv[i], "--ge-loss-ppm")) ge_loss_ppm = (uint32_t)value;
        else if (!strcmp(argv[i], "--ge-burst-ms")) ge_burst_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--sine-period-ms")) sine_period_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--sine-alpha-pct")) sine_alpha_pct = (uint32_t)value;
        else if (!strcmp(argv[i], "--seed")) seed = (uint32_t)value;
        else if (!strcmp(argv[i], "--queue-packets")) {
            if (value > UINT32_MAX) return 2;
            queue_packets = (uint32_t)value;
        }
        else if (!strcmp(argv[i], "--queue-bytes")) queue_bytes = value;
        else if (!strcmp(argv[i], "--queue-ms")) queue_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--bw-period-ms")) bw_period_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--reorder-ppm")) reorder_ppm = (uint32_t)value;
        else if (!strcmp(argv[i], "--reorder-delay-ms")) reorder_delay_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--jitter-ms")) jitter_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--preserve-order")) preserve_order = value ? 1 : 0;
        else if (!strcmp(argv[i], "--policer-burst")) policer_burst = (uint32_t)value;
        else if (!strcmp(argv[i], "--blackout-start-ms")) blackout_start_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--blackout-ms")) blackout_ms = (uint32_t)value;
        else if (!strcmp(argv[i], "--timeout-ms")) timeout = (uint32_t)value;
        else if (!strcmp(argv[i], "--cc")) cc = (int)value;
        else if (!strcmp(argv[i], "--send-backlog-bytes")) {
            if (value < SSCP_MSS || value > UINT32_MAX) return 2;
            backlog = (uint32_t)value;
            backlog_explicit = 1;
        }
        else return 2;
    }

    if (flows < 1 || flows > MAX_FLOWS || (!total && !seconds) ||
        loss > 1000000 || rev_loss_ppm > 1000000 || ge_loss_ppm > 1000000 ||
        (steady_s && (!seconds || steady_s >= seconds)) ||
        (sine_period_ms && (policer_burst || bw_n > 0 || !rate || sine_alpha_pct >= 99)) ||
        !timeout || (record_path && replay_path) ||
        (bw_n > 0 && policer_burst) || (bw_period_ms && bw_n == 0))
        return 2;
    if (!rev_mbps_set) rev_mbps = rate;
    if (!rev_delay_set) rev_delay_ms = delay;
    if (!rev_loss_set) rev_loss_ppm = loss;
    if (!backlog_explicit && flows >= 32)
        backlog = 65536U;
    if (!cc_list_len) {
        if (cc != SSCP_CC_AIMD && cc != SSCP_CC_PROB && cc != SSCP_CC_CUBIC)
            return 2;
        for (f = 0; f < flows; ++f) g_cc_list[f] = cc;
    } else {
        for (f = cc_list_len; f < flows; ++f) g_cc_list[f] = g_cc_list[f % cc_list_len];
        cc = g_cc_list[0];
    }

    g_num_flows = flows;
    a = calloc((size_t)flows, sizeof(*a));
    b = calloc((size_t)flows, sizeof(*b));
    if (!a || !b) return 2;
    memset(g_last_deliv, 0, sizeof(g_last_deliv));
    memset(g_steady_base, 0, sizeof(g_steady_base));

    summary = fopen("summary.json", "w");
    if (!summary) return 2;
    if (series_csv_path) {
        series_fp = fopen(series_csv_path, "w");
        if (!series_fp) return 2;
        fprintf(series_fp, "us,flow_id,mode,received,drops,cwnd_bytes\n");
    }
    if (trace_dir) {
        char path[512];
        snprintf(path, sizeof(path), "%s/packets.csv", trace_dir);
        g_pkt_csv = fopen(path, "w");
        if (g_pkt_csv) fprintf(g_pkt_csv, "time_us,flow,dir,event,seq,ack,len,flags\n");
        snprintf(path, sizeof(path), "%s/state.csv", trace_dir);
        g_state_csv = fopen(path, "w");
        if (g_state_csv) fprintf(g_state_csv, "time_us,flow,cwnd,flight,srtt_us,rto_us\n");
        snprintf(path, sizeof(path), "%s/delivery.csv", trace_dir);
        g_deliv_csv = fopen(path, "w");
        if (g_deliv_csv) fprintf(g_deliv_csv, "time_us,flow,delivered_bytes\n");
    }

    vnet_init(delay, rate, loss, seed);
    vnet_queue_limit(queue_packets);
    if (queue_bytes)
        vnet_queue_bytes(queue_bytes);
    if (queue_ms)
        vnet_queue_ms(queue_ms);
    if (bw_n > 0) {
        if (bw_period_ms > 0U &&
            (uint64_t)bw_period_ms * 1000000ULL <= bw_segs[bw_n - 1].start_ns)
            return 2;
        vnet_bw_schedule(bw_segs, (size_t)bw_n, (uint64_t)bw_period_ms * 1000000ULL);
    }
    if (reorder_ppm && reorder_delay_ms)
        vnet_reorder(reorder_ppm, reorder_delay_ms);
    if (jitter_mode != NETLINK_JITTER_NONE && jitter_ms)
        vnet_jitter(jitter_mode, jitter_ms);
    vnet_preserve_order(preserve_order);
    if (policer_burst && rate)
        vnet_policer(rate, policer_burst);
    if (blackout_ms)
        vnet_blackout(blackout_start_ms, blackout_ms);
    if (ge_loss_ppm > 0U) {
        struct netlink_ch *fwd = vnet_channel(0);
        double p_bar = (double)ge_loss_ppm / 1000000.0;
        double p_bad = (p_bar + 0.05 > 0.90) ? (p_bar + 0.05) : 0.90;
        if (p_bad > 0.99) p_bad = 0.99;
        fwd->pre_loss_p = p_bar;
        netlink_ch_set_ge(fwd, (double)ge_burst_ms, p_bad, 0.0);
    }
    if (sine_period_ms > 0U) {
        if (netlink_ch_set_sine(vnet_channel(0), (double)rate,
                                (double)sine_alpha_pct / 100.0,
                                (uint64_t)sine_period_ms * 1000000ULL))
            return 2;
    }
    if (rev_mbps_set || rev_delay_set || rev_loss_set) {
        struct netlink_ch *rev = vnet_channel(1);
        if (rev_delay_set)
            rev->base_prop_ns = (uint64_t)rev_delay_ms * 1000000ULL;
        if (rev_mbps_set) {
            if (rev_mbps > 0U)
                netlink_ch_set_fifo(rev, (double)rev_mbps, 0ULL);
            else
                rev->bn_mode = NETLINK_BN_NONE;
        }
        if (rev_loss_set)
            rev->post_loss_p = (double)rev_loss_ppm / 1000000.0;
    }
    vnet_observe(observe);
    vnet_on_qdelay(on_qdelay);
    if (record_path) {
        rec_fp = fopen(record_path, "wb");
        if (!rec_fp) return 2;
        vnet_record(rec_fp);
    }
    if (replay_path) {
        rep_fp = fopen(replay_path, "rb");
        if (!rep_fp || vnet_replay_open(rep_fp)) return 2;
    }

    if (sscp_init((size_t)flows * 4U + 16U)) return 2;
    for (f = 0; f < flows; ++f) {
        int fd_a = f * 2 + 1;
        int fd_b = f * 2 + 2;
        uint64_t target = seconds ? (UINT64_MAX / 2ULL) : total;
        g_ep_a[f].direction = 0;
        g_ep_a[f].fid = (uint32_t)f;
        g_ep_b[f].direction = 1;
        g_ep_b[f].fid = (uint32_t)f;
        g_ta[f].send = vnet_send; g_ta[f].user = &g_ep_a[f];
        g_tb[f].send = vnet_send; g_tb[f].user = &g_ep_b[f];
        if (transfer_init(&b[f], &g_tb[f], fd_b, fd_a, 0, target, g_cc_list[f]) ||
            transfer_init(&a[f], &g_ta[f], fd_a, fd_b, 1, target, g_cc_list[f]))
            return 2;
        vnet_attach_flow(fd_a, &a[f]);
        vnet_attach_flow(fd_b, &b[f]);
        wrap_ops_a[f] = *a[f].stream->cc_ops;
        wrap_ops_b[f] = *b[f].stream->cc_ops;
        timeout_handler_a[f] = wrap_ops_a[f].on_timeout;
        timeout_handler_b[f] = wrap_ops_b[f].on_timeout;
        wrap_ops_a[f].on_timeout = count_timeout;
        wrap_ops_b[f].on_timeout = count_timeout;
        a[f].stream->cc_ops = &wrap_ops_a[f];
        b[f].stream->cc_ops = &wrap_ops_b[f];
        a[f].send_backlog_bytes = backlog;
    }

    if (g_deliv_csv) {
        for (f = 0; f < flows; ++f)
            fprintf(g_deliv_csv, "0,%d,0\n", f);
    }

    max_steps = seconds ? (uint64_t)seconds * 1000ULL * SSCP_TICK_SCALE
                        : (uint64_t)timeout * SSCP_TICK_SCALE;
    steady_tick = (uint64_t)steady_s * 1000ULL * SSCP_TICK_SCALE;
    g_steady_tick_qd = steady_tick;
    if (series_fp) {
        uint32_t samp_ms;
        if (sine_period_ms)
            samp_ms = sine_period_ms / 32U;
        else if (bw_n > 0)
            samp_ms = 100U;
        else
            samp_ms = delay * 20U;
        if (samp_ms < 50U) samp_ms = 50U;
        if (samp_ms > 500U) samp_ms = 500U;
        sample_ticks = (uint64_t)samp_ms * SSCP_TICK_SCALE;
        next_sample_tick = sample_ticks;
    }
    printf("Generated transfer: flows=%d bytes=%" PRIu64 " seconds=%u, %s, %u Mbps/direction, %u ms one-way, %u ppm loss, seed %u\n",
           flows, total, seconds, rate ? "serialized link" : "fixed delay without serialization",
           rate, delay, loss, seed);

    {
        uint64_t events = 0;
        uint64_t next_full_sweep = 0;
        uint64_t full_sweep_step = 10ULL * SSCP_TICK_SCALE;
        int done_count = 0;
        while (steps < max_steps) {
            uint64_t target = max_steps;
            int all_done = 1;
            int failed = 0;
            int full_scan;
            if (sscp_timer_tree.first_node) {
                uint64_t exp = container_of(sscp_timer_tree.first_node, struct sscp_timer, node)->expire;
                if (exp < target)
                    target = exp;
            }
            if (!steady_captured && steady_tick > 0ULL && target > steady_tick)
                target = steady_tick;
            if (series_fp && next_sample_tick > 0ULL && target > next_sample_tick)
                target = next_sample_tick;
            g_dirty_n = 0;
            g_track_dirty = (flows > 8);
            if (vnet_step_to(target)) { g_track_dirty = 0; aborted = 1; break; }
            g_track_dirty = 0;
            steps = sscp_now_time();
            full_scan = (flows <= 8) || (steps >= next_full_sweep);
            if (full_scan) {
                int k;
                for (k = 0; k < g_dirty_n; ++k)
                    g_flow_dirty[g_dirty_list[k]] = 0;
                g_dirty_n = 0;
                done_count = 0;
                for (f = 0; f < flows; ++f) {
                    if (transfer_step(&a[f]) || transfer_step(&b[f])) { failed = 1; break; }
                    if (g_deliv_csv && b[f].received != g_last_deliv[f]) {
                        g_last_deliv[f] = b[f].received;
                        fprintf(g_deliv_csv, "%" PRIu64 ",%d,%" PRIu64 "\n",
                                steps * 1000ULL / SSCP_TICK_SCALE, f, b[f].received);
                    }
                    if (a[f].done && b[f].done) ++done_count;
                    else all_done = 0;
                }
                while (next_full_sweep <= steps)
                    next_full_sweep += full_sweep_step;
            } else {
                int k, n = g_dirty_n;
                for (k = 0; k < n; ++k) {
                    f = g_dirty_list[k];
                    g_dirty_batch[k] = f;
                    g_flow_dirty[f] = 0;
                }
                g_dirty_n = 0;
                for (k = 0; k < n; ++k) {
                    int was_done;
                    f = g_dirty_batch[k];
                    was_done = (a[f].done && b[f].done);
                    if (transfer_step(&a[f]) || transfer_step(&b[f])) { failed = 1; break; }
                    if (g_deliv_csv && b[f].received != g_last_deliv[f]) {
                        g_last_deliv[f] = b[f].received;
                        fprintf(g_deliv_csv, "%" PRIu64 ",%d,%" PRIu64 "\n",
                                steps * 1000ULL / SSCP_TICK_SCALE, f, b[f].received);
                    }
                    if (!was_done && a[f].done && b[f].done) ++done_count;
                }
                all_done = (done_count == flows);
            }
            if (failed) { aborted = 1; break; }
            if (!steady_captured && steady_tick > 0ULL && steps >= steady_tick) {
                for (f = 0; f < flows; ++f)
                    g_steady_base[f] = b[f].received;
                steady_wire_tx_bytes = wire_total_tx_bytes;
                steady_qdrop_bytes = vnet_fwd_queue_dropped_bytes;
                steady_captured = 1;
            }
            if (series_fp && next_sample_tick > 0ULL && steps >= next_sample_tick) {
                uint64_t now_us = steps * 1000ULL / SSCP_TICK_SCALE;
                uint64_t drops = vnet_dropped;
                for (f = 0; f < flows; ++f) {
                    uint32_t cw = a[f].stream ? a[f].stream->cwnd : 0U;
                    const char *mname = (g_cc_list[f] == SSCP_CC_PROB) ? "sscp-prob"
                                      : (g_cc_list[f] == SSCP_CC_CUBIC) ? "sscp-cubic" : "sscp-aimd";
                    fprintf(series_fp, "%" PRIu64 ",%d,%s,%" PRIu64 ",%" PRIu64 ",%u\n",
                            now_us, f, mname, b[f].received, drops, cw);
                }
                while (next_sample_tick <= steps)
                    next_sample_tick += sample_ticks;
            }
            ++events;
            if (flows <= 8)
                check_invariants((events & 255U) == 0U);
            else if ((events & 63U) == 0U)
                check_invariants((events & 1023U) == 0U);
            if (!sequence_ok) { aborted = 1; break; }
            if (!seconds && all_done) { ok = 1; break; }
        }
    }
    if (seconds && !aborted && steps == max_steps && sequence_ok) {
        ok = 1;
        for (f = 0; f < flows; ++f) {
            if (a[f].failed || b[f].failed) ok = 0;
        }
    }
    check_invariants(1);

    if (g_deliv_csv) {
        uint64_t end_us = steps * 1000ULL / SSCP_TICK_SCALE;
        for (f = 0; f < flows; ++f)
            fprintf(g_deliv_csv, "%" PRIu64 ",%d,%" PRIu64 "\n", end_us, f, b[f].received);
    }

    {
        double sum_g = 0.0, sum_g2 = 0.0;
        double sum_sg = 0.0, sum_sg2 = 0.0;
        double win_s = (steady_s && seconds > steady_s)
            ? (double)(seconds - steady_s)
            : (steps ? (double)steps / ((double)SSCP_TICK_SCALE * 1000.0) : 0.0);
        for (f = 0; f < flows; ++f) {
            uint64_t sb = (steady_s && b[f].received >= g_steady_base[f])
                ? (b[f].received - g_steady_base[f]) : b[f].received;
            sum_sent += a[f].sent;
            sum_recv += b[f].received;
            sum_steady += sb;
            sum_rto_a += timeouts_a[f];
            sum_rto_b += timeouts_b[f];
            if (b[f].received == 0U)
                ++zero_delivery_flows;
            if (sb == 0U)
                ++steady_zero_flows;
            if (!seconds) {
                if (a[f].done && b[f].done)
                    ++completed_flows;
                if (a[f].sent != total || b[f].received != total ||
                    a[f].hash != b[f].hash || a[f].peer_hash != a[f].hash)
                    checksum_ok = 0;
                if (ok && (wire_unique_bytes[f][0] != total ||
                           wire_unique_bytes[f][1] != sizeof(a[f].reply)))
                    sequence_ok = 0;
            } else {
                if (b[f].received > 0U && !a[f].failed && !b[f].failed)
                    ++completed_flows;
                if (a[f].failed || b[f].failed)
                    checksum_ok = 0;
            }
            sum_g += (double)b[f].received;
            sum_g2 += (double)b[f].received * (double)b[f].received;
            sum_sg += (double)sb;
            sum_sg2 += (double)sb * (double)sb;
        }
        if (win_s > 0.0)
            steady_mbps = (double)sum_steady * 8.0 / (win_s * 1e6);
        if (sum_recv > 0U) {
            uint64_t amp_tx;
            uint64_t amp_qd;
            uint64_t amp_rx;
            uint64_t link_tx;
            if (steady_s && steady_captured && sum_steady > 0U) {
                amp_tx = wire_total_tx_bytes - steady_wire_tx_bytes;
                amp_qd = vnet_fwd_queue_dropped_bytes - steady_qdrop_bytes;
                amp_rx = sum_steady;
            } else {
                amp_tx = wire_total_tx_bytes;
                amp_qd = vnet_fwd_queue_dropped_bytes;
                amp_rx = sum_recv;
            }
            link_tx = (amp_tx >= amp_qd) ? (amp_tx - amp_qd) : amp_tx;
            jain_valid = 1;
            if (flows > 1 && sum_g2 > 0.0)
                jain = (sum_g * sum_g) / ((double)flows * sum_g2);
            else
                jain = 1.0;
            offer_amp = (double)amp_tx / (double)amp_rx;
            wire_amp = (double)link_tx / (double)amp_rx;
        } else {
            jain_valid = 0;
            offer_amp = 0.0;
            wire_amp = 0.0;
        }
        if (g_qdelay_n > 0U) {
            qsort(g_qdelays, g_qdelay_n, sizeof(*g_qdelays), cmp_u32);
            qdelay_p50_ms = qdelay_pct_ms(0.50);
            qdelay_p95_ms = qdelay_pct_ms(0.95);
            qdelay_p99_ms = qdelay_pct_ms(0.99);
        }
        if (sum_steady > 0U) {
            steady_jain_valid = 1;
            if (flows > 1 && sum_sg2 > 0.0)
                steady_jain = (sum_sg * sum_sg) / ((double)flows * sum_sg2);
            else
                steady_jain = 1.0;
        } else {
            steady_jain_valid = 0;
        }
    }

    for (f = 0; f < flows; ++f) {
        transfer_cleanup(&a[f]);
        transfer_cleanup(&b[f]);
    }
    cleanup_ok = !core_live && !sscp_timer_tree.count && list_empty(&sscp_stream_queue);
    ok = ok && checksum_ok && sequence_ok && cleanup_ok;
    srtt_avg = srtt_samples ? (double)srtt_sum / srtt_samples / SSCP_TICK_SCALE : 0.0;

    fprintf(summary, "{\"success\":%s,\"requested_bytes\":%" PRIu64 ",\"accepted_bytes\":%" PRIu64
            ",\"received_bytes\":%" PRIu64 ",\"checksum_algorithm\":\"FNV-1a-64\""
            ",\"checksum_a\":\"%016" PRIx64 "\",\"checksum_b\":\"%016" PRIx64 "\""
            ",\"simulated_ms\":%.3f,\"simulated_ticks\":%" PRIu64 ",\"tick_scale\":%u"
            ",\"cc\":%d,\"flows\":%d,\"seconds\":%u,\"mbps\":%u,\"delay_ms\":%u"
            ",\"loss_ppm\":%u,\"reorder_ppm\":%u,\"reorder_delay_ms\":%u"
            ",\"jitter_mode\":\"%s\",\"jitter_ms\":%u,\"preserve_order\":%d"
            ",\"bw_schedule\":\"%s\",\"bw_period_ms\":%u,\"queue_bytes\":%" PRIu64 ",\"queue_ms\":%u"
            ",\"policer_burst\":%u,\"blackout_start_ms\":%u,\"blackout_ms\":%u"
            ",\"seed\":%u,\"transport\":\"%s\",\"send_backlog_bytes\":%u"
            ",\"packets\":%" PRIu64 ",\"dropped\":%" PRIu64
            ",\"queue_packets\":%u,\"queue_dropped\":%" PRIu64
            ",\"checksum_ok\":%s,\"sequence_ok\":%s,\"cleanup_ok\":%s"
            ",\"core_live_allocations\":%" PRId64 ",\"active_timers\":%u"
            ",\"timeouts\":%" PRIu64 ",\"retrans_packets\":%" PRIu64 ",\"data_tx_packets\":%" PRIu64
            ",\"timeouts_a\":%" PRIu64 ",\"timeouts_b\":%" PRIu64
            ",\"srtt_max_ms\":%.6f,\"srtt_avg_ms\":%.6f"
            ",\"completed_flows\":%d,\"zero_delivery_flows\":%d"
            ",\"wire_tx_bytes\":%" PRIu64 ",\"jain_index\":",
            ok ? "true" : "false", seconds ? sum_recv : total * (uint64_t)flows,
            sum_sent, sum_recv, a[0].hash, b[0].hash,
            (double)steps / SSCP_TICK_SCALE, steps, SSCP_TICK_SCALE,
            cc, flows, seconds, rate, delay, loss, reorder_ppm, reorder_delay_ms,
            jitter_mode_name(jitter_mode), jitter_ms, preserve_order,
            bw_schedule_str, bw_period_ms, queue_bytes, queue_ms,
            policer_burst, blackout_start_ms, blackout_ms, seed,
            (rate || bw_n > 0) ? "serialized_link" : "fixed_delay", backlog,
            vnet_packets, vnet_dropped, queue_packets, vnet_queue_dropped,
            checksum_ok ? "true" : "false", sequence_ok ? "true" : "false",
            cleanup_ok ? "true" : "false", core_live, sscp_timer_tree.count,
            sum_rto_a + sum_rto_b, retrans_packets, data_tx_packets, sum_rto_a, sum_rto_b,
            (double)srtt_max / SSCP_TICK_SCALE, srtt_avg,
            completed_flows, zero_delivery_flows, wire_total_tx_bytes);
    if (jain_valid)
        fprintf(summary, "%.6f", jain);
    else
        fprintf(summary, "null");
    fprintf(summary, ",\"steady_s\":%u,\"steady_goodput_mbps\":%.6f,\"steady_zero_delivery_flows\":%d,\"steady_jain_index\":",
            steady_s, steady_mbps, steady_zero_flows);
    if (steady_jain_valid)
        fprintf(summary, "%.6f", steady_jain);
    else
        fprintf(summary, "null");
    fprintf(summary, ",\"rev_mbps\":%u,\"rev_delay_ms\":%u,\"rev_loss_ppm\":%u"
            ",\"ge_loss_ppm\":%u,\"ge_burst_ms\":%u,\"sine_period_ms\":%u,\"sine_alpha_pct\":%u"
            ",\"qdelay_p50_ms\":%.3f,\"qdelay_p95_ms\":%.3f,\"qdelay_p99_ms\":%.3f"
            ",\"offer_amp\":%.6f,\"wire_amplification\":%.6f,\"per_flow\":[",
            rev_mbps, rev_delay_ms, rev_loss_ppm, ge_loss_ppm, ge_burst_ms,
            sine_period_ms, sine_alpha_pct,
            qdelay_p50_ms, qdelay_p95_ms, qdelay_p99_ms, offer_amp, wire_amp);
    for (f = 0; f < flows; ++f) {
        double mbps_f = steps ? (double)b[f].received * 8.0 / ((double)steps / SSCP_TICK_SCALE * 1000.0) : 0.0;
        fprintf(summary, "%s{\"flow\":%d,\"cc\":%d,\"received_bytes\":%" PRIu64 ",\"goodput_mbps\":%.3f,\"timeouts\":%" PRIu64 "}",
                f ? "," : "", f, g_cc_list[f], b[f].received, mbps_f, timeouts_a[f]);
    }
    fprintf(summary, "]}\n");

    printf("%s: flows=%d received=%" PRIu64 " virtual_ms=%.3f q95=%.2fms jain=%.4f offer=%.3fx wire=%.3fx dropped=%" PRIu64 "\n",
           ok ? "PASS" : "FAIL", flows, sum_recv, (double)steps / SSCP_TICK_SCALE,
           qdelay_p95_ms, jain, offer_amp, wire_amp, vnet_dropped);
    if (!ok) {
        FILE *repro = fopen("fail.repro", "w");
        if (repro) {
            fprintf(repro, "tick_scale=%u mtu=%u cwnd_win_max=%u\n",
                    (unsigned)SSCP_TICK_SCALE, (unsigned)SSCP_MTU, (unsigned)SSCP_CWND_WIN_MAX);
            fprintf(repro, "cmd=");
            for (i = 0; i < argc; ++i)
                fprintf(repro, "%s%s", i ? " " : "", argv[i]);
            fprintf(repro, "\n");
            fclose(repro);
        }
    }
    fclose(summary);
    if (series_fp) fclose(series_fp);
    if (rec_fp) fclose(rec_fp);
    if (rep_fp) fclose(rep_fp);
    if (g_pkt_csv) fclose(g_pkt_csv);
    if (g_state_csv) fclose(g_state_csv);
    if (g_deliv_csv) fclose(g_deliv_csv);
    sscp_deinit();
    vnet_free();
    free(g_qdelays);
    g_qdelays = NULL;
    g_qdelay_n = 0U;
    g_qdelay_cap = 0U;
    free(a);
    free(b);
    return ok ? 0 : 1;
}
