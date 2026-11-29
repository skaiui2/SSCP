/*
 * Deterministic 1ms fixed-tick Dynamic Bottleneck Congestion Responsiveness
 * benchmark executing the exact production sscp-relay-wan sscp.c (9062b8e).
 *
 * Scenario:
 *   RTT = 250 ms, constant bidirectional random loss = 15.0%
 *   Phase 1 [ 0..20 s]: C = 100 Mbit/s
 *   Phase 2 [20..45 s]: C =  20 Mbit/s  (5x capacity drop, SAME 15% random loss)
 *   Phase 3 [45..65 s]: C = 100 Mbit/s  (capacity recovery)
 *
 * Also runs a same-Wmax (2 MiB) controlled parameter comparison (100/8k vs 200/16k)
 * on the identical dynamic path so there is zero Wmax confound.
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

enum { WHEEL_SIZE = 4096, WHEEL_MASK = 4095, POOL_CAP = 32768 };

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
static uint64_t g_wire_tx_bytes, g_wire_rx_bytes, g_delivered;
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

static int link_send(void *user, const void *buf, size_t len) {
    int dir = *(int *)user;
    if (dir == 0) g_wire_tx_bytes += len;
    else          g_wire_rx_bytes += len;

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

static void run_dynamic(const char *csv_path, const char *label,
                        uint32_t span_ms, uint32_t loss_q16,
                        uint32_t rtt_ms, uint32_t q_pkts, uint32_t loss_ppm,
                        double bw1, double bw2, double bw3, uint32_t seed) {
    FILE *f = fopen(csv_path, "w");
    if (!f) return;
    fprintf(f, "t_s,cap_mbps,goodput_mbps,wire_mbps,cwnd_kib,flight_kib,srtt_ms,rtt_base_ms,q_norm,cc_phase,p_ema_pct,q_drops_win,r_drops_win\n");

    struct sscp_transport_class tr_s, tr_r;
    int dir_s = 0, dir_r = 1;
    static uint8_t tx_buf[16384], rx_buf[16384];
    memset(tx_buf, 0x55, sizeof(tx_buf));

    g_now_ms = 1000;
    uint32_t t0 = g_now_ms;
    g_rng = 0x9e3779b97f4a7c15ULL ^ ((uint64_t)seed * 0xbf58476d1ce4e5b9ULL);
    g_one_way_ms = rtt_ms / 2;
    g_mbps = bw1;
    g_loss_ppm = loss_ppm;
    g_q_limit = q_pkts;
    g_next_tx_ms[0] = g_next_tx_ms[1] = (double)g_now_ms;
    g_wire_tx_bytes = g_wire_rx_bytes = g_delivered = 0;
    g_q_drops = g_r_drops = 0;
    pool_reset();

    sscp_init(16);
    memset(&tr_s, 0, sizeof(tr_s));
    memset(&tr_r, 0, sizeof(tr_r));
    tr_s.send = link_send; tr_s.user = &dir_s;
    tr_r.send = link_send; tr_r.user = &dir_r;
    struct sscp_stream *ss = sscp_stream_alloc(&tr_s, 10, 11);
    struct sscp_stream *sr = sscp_stream_alloc(&tr_r, 11, 10);
    sscp_set_cc(10, SSCP_CC_PROB);
    sscp_set_cc(11, SSCP_CC_PROB);
    sscp_prob_configure(ss, span_ms, loss_q16);
    sscp_prob_configure(sr, span_ms, loss_q16);
    sscp_connect(10);

    uint32_t dur_ms = 65000;
    uint32_t end_ms = t0 + dur_ms;
    uint64_t prev_deliv = 0, prev_wire = 0, prev_qd = 0, prev_rd = 0;
    uint32_t sample_ms = 500;

    /* Phase summary accumulators: [0]=5..20s, [1]=25..45s, [2]=50..65s */
    double ph_gp[3] = {0}, ph_wr[3] = {0}, ph_cw[3] = {0}, ph_srtt[3] = {0}, ph_q[3] = {0};
    uint64_t ph_qd[3] = {0};
    int ph_n[3] = {0}, ph_dec[3] = {0};

    for (; g_now_ms <= end_ms; ++g_now_ms) {
        uint32_t el = g_now_ms - t0;
        if (el < 20000)      g_mbps = bw1;
        else if (el < 45000) g_mbps = bw2;
        else                 g_mbps = bw3;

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

        if (ss->state == SSCP_ESTABLISHED) {
            while (ss->snd_seq_q - ss->snd_una < 2 * 1024 * 1024) {
                if (sscp_send(10, tx_buf, sizeof(tx_buf)) != 0) break;
            }
        }
        if (sr->state == SSCP_ESTABLISHED) {
            for (;;) {
                int r = sscp_recv(11, rx_buf, sizeof(rx_buf));
                if (r <= 0) break;
                g_delivered += (uint64_t)r;
            }
        }

        if (el > 0 && (el % sample_ms) == 0) {
            double dt = (double)sample_ms / 1000.0;
            double gp = ((double)(g_delivered - prev_deliv) * 8.0) / (dt * 1e6);
            double wr = ((double)(g_wire_tx_bytes + g_wire_rx_bytes - prev_wire) * 8.0) / (dt * 1e6);
            uint64_t qdw = g_q_drops - prev_qd;
            uint64_t rdw = g_r_drops - prev_rd;
            prev_deliv = g_delivered;
            prev_wire = g_wire_tx_bytes + g_wire_rx_bytes;
            prev_qd = g_q_drops;
            prev_rd = g_r_drops;

            double cw = (double)ss->cwnd / 1024.0;
            double fl = (double)(ss->snd_nxt - ss->snd_una) / 1024.0;
            double qn = (double)ss->cong_q / 65535.0;
            double pe = (double)ss->p_ema * 100.0 / 65536.0;
            fprintf(f, "%.1f,%.1f,%.3f,%.3f,%.1f,%.1f,%u,%u,%.4f,%u,%.2f,%llu,%llu\n",
                    (double)el / 1000.0, g_mbps, gp, wr, cw, fl, ss->srtt, ss->rtt_base,
                    qn, (unsigned)ss->cc_phase, pe,
                    (unsigned long long)qdw, (unsigned long long)rdw);

            int pidx = -1;
            if (el >= 5000 && el <= 20000) pidx = 0;
            else if (el >= 25000 && el <= 45000) pidx = 1;
            else if (el >= 50000 && el <= 65000) pidx = 2;
            if (pidx >= 0) {
                ph_gp[pidx] += gp;
                ph_wr[pidx] += wr;
                ph_cw[pidx] += cw;
                ph_srtt[pidx] += (double)ss->srtt;
                ph_q[pidx] += qn;
                ph_qd[pidx] += qdw;
                ph_n[pidx]++;
                if (ss->cc_phase == SSCP_CC_PHASE_DEC) ph_dec[pidx]++;
            }
        }
    }

    printf("=== %s (q=%u, loss=%.1f%%, Wmax=%uKiB) ===\n",
           label, q_pkts, (double)loss_ppm / 10000.0, (unsigned)(CWND_WIN_MAX / 1024));
    const char *pnames[3] = {"P1 (5-20s,  100M)", "P2 (25-45s,  20M)", "P3 (50-65s, 100M)"};
    for (int i = 0; i < 3; ++i) {
        double n = (double)ph_n[i];
        double amp = ph_gp[i] > 0 ? ph_wr[i] / ph_gp[i] : 0;
        printf("  %s | gp=%5.2f Mbps | wire=%5.2f Mbps (%.2fx) | cwnd=%6.1f KiB | srtt=%5.1f ms | q=%.3f | DEC=%4.1f%% | q_drops=%llu\n",
               pnames[i], ph_gp[i]/n, ph_wr[i]/n, amp, ph_cw[i]/n, ph_srtt[i]/n, ph_q[i]/n,
               100.0 * ph_dec[i] / n, (unsigned long long)ph_qd[i]);
    }
    sscp_stream_free(ss);
    sscp_stream_free(sr);
    fclose(f);
}

int main(void) {
    g_pool = (struct pkt_ev *)calloc(POOL_CAP, sizeof(struct pkt_ev));
    if (!g_pool) return 1;

    /* 1. Recommended 100/8k on 250ms, 15% loss, q=256 and q=64 */
    run_dynamic("dyn_100_8k_q256_loss15.csv", "prob-100-8k @ 15% loss (q256)",
                100, 8192, 250, 256, 150000, 100.0, 20.0, 100.0, 1);
    run_dynamic("dyn_100_8k_q64_loss15.csv",  "prob-100-8k @ 15% loss (q64)",
                100, 8192, 250, 64,  150000, 100.0, 20.0, 100.0, 1);

    /* 2. Same-Wmax (2 MiB) 200/16k comparison on identical 15% loss q256 path */
    run_dynamic("dyn_200_16k_q256_loss15.csv", "prob-200-16k @ 15% loss (q256, same Wmax)",
                200, 16384, 250, 256, 150000, 100.0, 20.0, 100.0, 1);

    /* 3. Zero-loss dynamic drop (100 -> 20 -> 100 Mbps at 0% random loss, q=256) */
    run_dynamic("dyn_100_8k_q256_loss0.csv",  "prob-100-8k @ 0% loss (q256)",
                100, 8192, 250, 256, 0,      100.0, 20.0, 100.0, 1);

    /* 4. 5% random loss 100 -> 15 -> 100 Mbps (higher utilization regime) */
    run_dynamic("dyn_100_8k_q256_loss5.csv",  "prob-100-8k @ 5% loss (100->15->100, q256)",
                100, 8192, 250, 256, 50000,  100.0, 15.0, 100.0, 1);

    /* 5. 10% random loss 50 -> 10 -> 50 Mbps (q256 & q64) */
    run_dynamic("dyn_100_8k_q256_loss10.csv", "prob-100-8k @ 10% loss (50->10->50, q256)",
                100, 8192, 250, 256, 100000, 50.0,  10.0, 50.0,  1);
    run_dynamic("dyn_100_8k_q64_loss10.csv",  "prob-100-8k @ 10% loss (50->10->50, q64)",
                100, 8192, 250, 64,  100000, 50.0,  10.0, 50.0,  1);

    free(g_pool);
    return 0;
}
