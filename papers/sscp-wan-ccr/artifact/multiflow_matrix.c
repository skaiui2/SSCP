/*
 * Deterministic 1ms fixed-tick shared-bottleneck multi-flow & multi-topology
 * matrix directly executing the exact sscp-relay-wan sscp.c (9062b8e),
 * using an O(1) timing wheel for instant execution.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

static uint32_t g_now_ms = 0;
uint32_t sscp_now_time(void) { return g_now_ms; }

#define SSCP_CORE_INCLUDED
#include "sscp.c"

enum { MAX_N = 8, WHEEL_SIZE = 4096, WHEEL_MASK = 4095, POOL_CAP = 32768 };

struct pkt_ev {
    struct pkt_ev *next;
    uint32_t deliver_ms;
    size_t len;
    uint8_t data[MTU];
};

static struct pkt_ev *g_pool;
static struct pkt_ev *g_free_head;
static struct pkt_ev *g_wheel_head[WHEEL_SIZE];
static struct pkt_ev *g_wheel_tail[WHEEL_SIZE];
static uint64_t g_rng;
static uint32_t g_one_way_ms;
static double g_mbps;
static uint32_t g_loss_ppm;
static uint32_t g_q_limit;
static double g_next_tx_ms[2];
static uint64_t g_wire_tx_bytes[MAX_N];
static uint64_t g_wire_rx_bytes[MAX_N];
static uint64_t g_delivered[MAX_N];
static uint64_t g_q_drops, g_r_drops;

static void pool_reset(void) {
    memset(g_wheel_head, 0, sizeof(g_wheel_head));
    memset(g_wheel_tail, 0, sizeof(g_wheel_tail));
    g_free_head = NULL;
    for (int i = POOL_CAP - 1; i >= 0; --i) {
        g_pool[i].next = g_free_head;
        g_free_head = &g_pool[i];
    }
}

static uint32_t xorshift32(void) {
    uint64_t x = g_rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    g_rng = x;
    return (uint32_t)((x * 2685821657736338717ULL) >> 32);
}

struct ep_ctx { int dir; int idx; };

static int link_send(void *user, const void *buf, size_t len) {
    struct ep_ctx *ep = (struct ep_ctx *)user;
    int dir = ep->dir;
    if (dir == 0) g_wire_tx_bytes[ep->idx] += len;
    else          g_wire_rx_bytes[ep->idx] += len;

    if (g_loss_ppm > 0) {
        if ((xorshift32() % 1000000U) < g_loss_ppm) { g_r_drops++; return (int)len; }
    }

    double now = (double)g_now_ms;
    double ser_ms = ((double)len * 8.0) / (g_mbps * 1000.0);
    if (g_next_tx_ms[dir] < now) g_next_tx_ms[dir] = now;
    double q_delay = g_next_tx_ms[dir] - now;
    double pkt_ser = ((double)MTU * 8.0) / (g_mbps * 1000.0);
    uint32_t queued_pkts = pkt_ser > 0.0 ? (uint32_t)(q_delay / pkt_ser) : 0;
    if (dir == 0 && g_q_limit > 0 && queued_pkts >= g_q_limit) {
        g_q_drops++;
        return (int)len;
    }
    g_next_tx_ms[dir] += ser_ms;
    uint32_t deliver = (uint32_t)(g_next_tx_ms[dir] + (double)g_one_way_ms + 0.5);
    if (deliver <= g_now_ms) deliver = g_now_ms + 1;
    if (deliver - g_now_ms >= WHEEL_SIZE) deliver = g_now_ms + WHEEL_SIZE - 1;

    struct pkt_ev *ev = g_free_head;
    if (!ev) return (int)len;
    g_free_head = ev->next;
    ev->next = NULL;
    ev->deliver_ms = deliver;
    ev->len = len;
    memcpy(ev->data, buf, len);

    uint32_t slot = deliver & WHEEL_MASK;
    if (!g_wheel_head[slot]) {
        g_wheel_head[slot] = g_wheel_tail[slot] = ev;
    } else {
        g_wheel_tail[slot]->next = ev;
        g_wheel_tail[slot] = ev;
    }
    return (int)len;
}

static void run_case(FILE *csv, const char *group, const char *cc_name, enum sscp_cc_id cc_id,
                     int nflows, double mbps, uint32_t rtt_ms, uint32_t q_pkts,
                     uint32_t loss_ppm, uint32_t dur_ms, uint32_t seed) {
    struct sscp_transport_class tr_s[MAX_N], tr_r[MAX_N];
    struct ep_ctx ep_s[MAX_N], ep_r[MAX_N];
    struct sscp_stream *ss[MAX_N], *sr[MAX_N];
    static uint8_t tx_buf[16384], rx_buf[16384];
    memset(tx_buf, 0x42, sizeof(tx_buf));

    g_now_ms = 1000;
    g_rng = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)seed * 0xbf58476d1ce4e5b9ULL);
    g_one_way_ms = rtt_ms / 2;
    g_mbps = mbps;
    g_loss_ppm = loss_ppm;
    g_q_limit = q_pkts;
    g_next_tx_ms[0] = g_next_tx_ms[1] = (double)g_now_ms;
    g_q_drops = g_r_drops = 0;
    memset(g_wire_tx_bytes, 0, sizeof(g_wire_tx_bytes));
    memset(g_wire_rx_bytes, 0, sizeof(g_wire_rx_bytes));
    memset(g_delivered, 0, sizeof(g_delivered));
    pool_reset();

    sscp_init(64);
    for (int i = 0; i < nflows; ++i) {
        int sfd = 10 + i * 2;
        int rfd = 11 + i * 2;
        ep_s[i].dir = 0; ep_s[i].idx = i;
        ep_r[i].dir = 1; ep_r[i].idx = i;
        memset(&tr_s[i], 0, sizeof(tr_s[i]));
        memset(&tr_r[i], 0, sizeof(tr_r[i]));
        tr_s[i].send = link_send; tr_s[i].user = &ep_s[i];
        tr_r[i].send = link_send; tr_r[i].user = &ep_r[i];
        ss[i] = sscp_stream_alloc(&tr_s[i], sfd, rfd);
        sr[i] = sscp_stream_alloc(&tr_r[i], rfd, sfd);
        sscp_set_cc(sfd, cc_id);
        sscp_set_cc(rfd, cc_id);
        if (cc_id == SSCP_CC_PROB) {
            sscp_prob_configure(ss[i], 100, 8000);
            sscp_prob_configure(sr[i], 100, 8000);
        }
        sscp_connect(sfd);
    }

    uint32_t end_ms = g_now_ms + dur_ms;
    for (; g_now_ms <= end_ms; ++g_now_ms) {
        uint32_t slot = g_now_ms & WHEEL_MASK;
        struct pkt_ev *ev = g_wheel_head[slot];
        g_wheel_head[slot] = g_wheel_tail[slot] = NULL;
        while (ev) {
            struct pkt_ev *nxt = ev->next;
            sscp_input(NULL, ev->data, ev->len);
            ev->next = g_free_head;
            g_free_head = ev;
            ev = nxt;
        }
        sscp_timer_process();
        for (int i = 0; i < nflows; ++i) {
            int sfd = 10 + i * 2;
            int rfd = 11 + i * 2;
            if (ss[i]->state == SSCP_ESTABLISHED) {
                while (ss[i]->snd_seq_q - ss[i]->snd_una < 2 * 1024 * 1024) {
                    if (sscp_send(sfd, tx_buf, sizeof(tx_buf)) != 0) break;
                }
            }
            if (sr[i]->state == SSCP_ESTABLISHED) {
                for (;;) {
                    int r = sscp_recv(rfd, rx_buf, sizeof(rx_buf));
                    if (r <= 0) break;
                    g_delivered[i] += (uint64_t)r;
                }
            }
        }
    }

    double sum_gp = 0.0, sum_sq = 0.0, min_gp = 1e9;
    uint64_t tot_deliv = 0, tot_tx = 0, tot_rx = 0, tot_rtx = 0;
    double srtt_sum = 0.0;
    for (int i = 0; i < nflows; ++i) {
        double gp = ((double)g_delivered[i] * 8.0) / ((double)dur_ms * 1000.0);
        sum_gp += gp;
        sum_sq += gp * gp;
        if (gp < min_gp) min_gp = gp;
        tot_deliv += g_delivered[i];
        tot_tx += g_wire_tx_bytes[i];
        tot_rx += g_wire_rx_bytes[i];
        tot_rtx += ss[i]->rtx_cnt;
        srtt_sum += (double)ss[i]->srtt;
        sscp_stream_free(ss[i]);
        sscp_stream_free(sr[i]);
    }
    double jain = (sum_sq > 0.0) ? ((sum_gp * sum_gp) / ((double)nflows * sum_sq)) : 0.0;
    double weak_share = (sum_gp > 0.0) ? (min_gp / (sum_gp / (double)nflows)) : 0.0;
    double amp = tot_deliv > 0 ? ((double)(tot_tx + tot_rx) / (double)tot_deliv) : 0.0;
    double avg_srtt = srtt_sum / (double)nflows;

    fprintf(csv, "%s,%s,%d,%.0f,%u,%u,%.1f,%u,%.3f,%.4f,%.4f,%.3f,%.1f,%llu,%llu,%llu\n",
            group, cc_name, nflows, mbps, rtt_ms, q_pkts, (double)loss_ppm / 10000.0, seed,
            sum_gp, jain, weak_share, amp, avg_srtt,
            (unsigned long long)tot_rtx, (unsigned long long)g_q_drops, (unsigned long long)g_r_drops);
}

int main(int argc, char **argv) {
    const char *out_path = argc > 1 ? argv[1] : "multiflow_matrix.csv";
    FILE *csv = fopen(out_path, "w");
    if (!csv) return 1;
    g_pool = (struct pkt_ev *)calloc(POOL_CAP, sizeof(struct pkt_ev));
    if (!g_pool) return 1;

    fprintf(csv, "group,cc,nflows,bw_mbps,rtt_ms,q_pkts,loss_pct,seed,agg_mbps,jain,weak_ratio,wire_amp,avg_srtt_ms,rtx_cnt,q_drops,r_drops\n");

    const int nlist[] = {2, 4, 8};
    const uint32_t qlist[] = {32, 256};
    const uint32_t llist[] = {10000, 50000, 100000, 200000};
    for (int ni = 0; ni < 3; ++ni)
        for (int qi = 0; qi < 2; ++qi)
            for (int li = 0; li < 4; ++li)
                for (uint32_t s = 1; s <= 3; ++s)
                    run_case(csv, "multiflow", "prob", SSCP_CC_PROB,
                             nlist[ni], 50.0, 200, qlist[qi], llist[li], 20000, s);

    struct topo { double bw; uint32_t rtt; uint32_t q; } topos[] = {
        {10.0,  50,  16},
        {10.0,  200, 64},
        {50.0,  100, 32},
        {50.0,  200, 256},
        {100.0, 250, 64},
        {100.0, 250, 500},
    };
    const uint32_t losses2[] = {0, 10000, 50000, 100000, 200000};
    const enum sscp_cc_id ccs[] = {SSCP_CC_PROB, SSCP_CC_CUBIC, SSCP_CC_AIMD};
    const char *cc_names[] = {"prob", "cubic", "aimd"};
    for (int ti = 0; ti < 6; ++ti)
        for (int li = 0; li < 5; ++li)
            for (int ci = 0; ci < 3; ++ci)
                for (uint32_t s = 1; s <= 3; ++s)
                    run_case(csv, "matrix", cc_names[ci], ccs[ci],
                             1, topos[ti].bw, topos[ti].rtt, topos[ti].q, losses2[li], 15000, s);

    fclose(csv);
    free(g_pool);
    printf("DONE %s\n", out_path);
    return 0;
}
