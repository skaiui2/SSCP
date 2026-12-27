/*
 * wan_bench.c — Portable Real-WAN Trace & Torture Benchmark Harness for SSCP CI
 *
 * Directly #includes ../../sscp.c so it works identically on main and feature
 * branches across Linux (gcc/clang) and Windows (MinGW).
 *
 * Modes:
 *   single    <trace_csv> <dur_s> <cap_mbps> <cc:prob|cubic|aimd>
 *   policer   <nflows> <dur_s> <cap_mbps> <rtt_ms> <burst_kb> <cc>
 *   shallow   <nflows> <dur_s> <cap_mbps> <rtt_ms> <maxq_ms> <cc>
 *   mixed     <trace_csv> <dur_s> <cap_mbps> <cc>
 *   multiflow <trace_csv> <nflows> <dur_s> <cap_mbps> <cc>
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#include "sscp.h"
#include "netsim.h"

static uint64_t g_now_tick = 0;
uint64_t sscp_now_time(void) { return g_now_tick; }

#define SSCP_CORE_INCLUDED
#include "sscp.c"

enum { MAX_F = 128, WHEEL_SIZE = 65536, WHEEL_MASK = 65535, POOL_CAP = 65536 };

struct pkt_ev {
    struct pkt_ev *next;
    size_t len;
    uint8_t data[MTU + 64];
};

static struct pkt_ev *g_pool = NULL, *g_free_head = NULL;
static struct pkt_ev *g_wheel_head[WHEEL_SIZE], *g_wheel_tail[WHEEL_SIZE];

static struct netsim_link g_link;
/*
 * Per-flow FIFO delivery horizon: netsim_lookup_slot() uses zero-order hold
 * over sparse trace samples, so downward delay steps across slot boundaries
 * violate dD/dt >= -1 and fabricate unphysical single-path reordering.
 * Keeping netsim's cross-flow enforce_fifo_order=0 while clamping per-(dir,fid)
 * here preserves single-path FIFO causality without coupling independent flows.
 */
static uint64_t g_last_deliv[2][MAX_F];
static uint64_t g_fifo_clamped;

static void pool_reset(void) {
    memset(g_wheel_head, 0, sizeof(g_wheel_head));
    memset(g_wheel_tail, 0, sizeof(g_wheel_tail));
    g_free_head = NULL;
    for (int i = POOL_CAP - 1; i >= 0; --i) {
        g_pool[i].next = g_free_head;
        g_free_head = &g_pool[i];
    }
    memset(g_last_deliv, 0, sizeof(g_last_deliv));
    g_fifo_clamped = 0;
}

struct ep { int dir; int fid; };

static int link_send(void *user, const void *buf, size_t len) {
    struct ep *e = (struct ep *)user;
    int dir = e->dir;
    int fid = e->fid & (MAX_F - 1);
    double now = (double)g_now_tick / (double)SSCP_TICK_SCALE;
    double wire_len = (double)len + 42.0;
    double deliv_ms = 0.0, q_ms = 0.0;
    int reason = 0;

    if (!netsim_transmit(&g_link, dir, now, wire_len, &deliv_ms, &q_ms, &reason))
        return (int)len;

    uint64_t deliv = (uint64_t)(deliv_ms * (double)SSCP_TICK_SCALE + 0.5);
    if (deliv <= g_now_tick) deliv = g_now_tick + 1;
    if (deliv < g_last_deliv[dir][fid]) {
        deliv = g_last_deliv[dir][fid];
        ++g_fifo_clamped;
    }
    g_last_deliv[dir][fid] = deliv;

    struct pkt_ev *ev = g_free_head;
    if (!ev || len > sizeof(ev->data)) return (int)len;
    g_free_head = ev->next;
    ev->next = NULL;
    ev->len = len;
    memcpy(ev->data, buf, len);
    uint32_t slot = (uint32_t)deliv & WHEEL_MASK;
    if (!g_wheel_head[slot]) g_wheel_head[slot] = g_wheel_tail[slot] = ev;
    else { g_wheel_tail[slot]->next = ev; g_wheel_tail[slot] = ev; }
    return (int)len;
}

static int cmp_dbl(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static enum sscp_cc_id parse_cc(const char *s) {
    if (strcmp(s, "cubic") == 0) return SSCP_CC_CUBIC;
    if (strcmp(s, "aimd") == 0) return SSCP_CC_AIMD;
    return SSCP_CC_PROB;
}

static void pump_wheel(uint64_t t) {
    uint32_t slot = (uint32_t)t & WHEEL_MASK;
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
}

static int run_nflows(int nflows, double dur_s, enum sscp_cc_id cc, int staggered) {
    if (nflows > 32) nflows = 32;
    sscp_init(128);

    static struct ep ep_tx[32], ep_rx[32];
    static struct sscp_transport_class tr_tx[32], tr_rx[32];
    int sid_tx[32], sid_rx[32], started[32];
    uint64_t starts[32];
    uint64_t rx_all[32], rx_ss[32];
    uint64_t tpm = (uint64_t)SSCP_TICK_SCALE;
    uint64_t tps = 1000ULL * tpm;
    memset(started, 0, sizeof(started));
    memset(rx_all, 0, sizeof(rx_all));
    memset(rx_ss, 0, sizeof(rx_ss));

    for (int i = 0; i < nflows; ++i) {
        ep_tx[i].dir = 0; ep_tx[i].fid = i;
        ep_rx[i].dir = 1; ep_rx[i].fid = i;
        memset(&tr_tx[i], 0, sizeof(tr_tx[i]));
        memset(&tr_rx[i], 0, sizeof(tr_rx[i]));
        tr_tx[i].send = link_send; tr_tx[i].user = &ep_tx[i];
        tr_rx[i].send = link_send; tr_rx[i].user = &ep_rx[i];
        sid_tx[i] = 100 + i * 2;
        sid_rx[i] = 101 + i * 2;
        starts[i] = staggered ? ((uint64_t)(i / (nflows >= 4 ? (nflows / 4) : 1)) * 15000ULL * tpm) : 0U;
    }

    static uint8_t sbuf[4096], rbuf[16384];
    memset(sbuf, 0x5A, sizeof(sbuf));

    uint64_t dur_ticks = (uint64_t)(dur_s * (double)tps);
    uint64_t m_after = staggered ? (55000ULL * tpm) : ((dur_ticks > 15000ULL * tpm) ? (5000ULL * tpm) : 0ULL);
    if (m_after >= dur_ticks) m_after = dur_ticks / 2;

    double *qs = (double *)malloc((size_t)(dur_s * 100.0 + 32.0) * sizeof(double));
    size_t nq = 0;

    for (uint64_t t = 0; t < dur_ticks; ++t) {
        g_now_tick = (uint64_t)t;
        for (int i = 0; i < nflows; ++i) {
            if (!started[i] && t >= starts[i]) {
                sscp_stream_alloc(&tr_tx[i], sid_tx[i], sid_rx[i]);
                sscp_stream_alloc(&tr_rx[i], sid_rx[i], sid_tx[i]);
                sscp_set_cc(sid_tx[i], cc);
                sscp_set_cc(sid_rx[i], SSCP_CC_AIMD);
                sscp_connect(sid_tx[i], 0, NULL, 0);
                started[i] = 1;
            }
        }
        pump_wheel((uint64_t)t);
        for (int i = 0; i < nflows; ++i) {
            if (!started[i]) continue;
            struct sscp_stream *st = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sid_tx[i]);
            if (st && st->state == SSCP_ESTABLISHED) {
                for (int k = 0; k < 16; ++k) {
                    if (st->snd_seq_q - st->snd_nxt >= 6 * 1024 * 1024) break;
                    if (sscp_send(sid_tx[i], sbuf, sizeof(sbuf)) != 0) break;
                }
            }
            struct sscp_stream *sr = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sid_rx[i]);
            if (sr && sr->state == SSCP_ESTABLISHED) {
                for (int k = 0; k < 16; ++k) {
                    int n = sscp_recv(sid_rx[i], rbuf, sizeof(rbuf));
                    if (n <= 0) break;
                    rx_all[i] += (uint64_t)n;
                    if (t >= m_after) rx_ss[i] += (uint64_t)n;
                }
            }
        }
        if ((t % (10ULL * tpm)) == 0ULL && t >= m_after) {
            double now_ms = (double)t / (double)tpm;
            double qn = (g_link.ch[0].bn_mode == NETSIM_BN_FIFO && g_link.ch[0].next_tx_ms > now_ms)
                            ? (g_link.ch[0].next_tx_ms - now_ms) : 0.0;
            qs[nq++] = qn;
        }
    }

    qsort(qs, nq, sizeof(double), cmp_dbl);
    double q50 = nq ? qs[nq / 2] : 0.0;
    double q95 = nq ? qs[(size_t)(nq * 0.95)] : 0.0;
    free(qs);

    uint64_t tot_all = 0, tot_ss = 0;
    double sum_r = 0.0, sum_r2 = 0.0, min_r = 1e9;
    double ss_s = (double)(dur_ticks - m_after) / (double)tps;
    for (int i = 0; i < nflows; ++i) {
        tot_all += rx_all[i];
        tot_ss += rx_ss[i];
        double r = (double)rx_ss[i] * 8.0 / (ss_s * 1e6);
        sum_r += r; sum_r2 += r * r;
        if (r < min_r) min_r = r;
        struct sscp_stream *st = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sid_tx[i]);
        struct sscp_stream *sr = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sid_rx[i]);
        if (st) sscp_stream_free(st);
        if (sr) sscp_stream_free(sr);
    }
    double mbps = (double)tot_ss * 8.0 / (ss_s * 1e6);
    double wire = tot_all ? (double)g_link.ch[0].tx_bytes / (double)tot_all : 0.0;
    double jain = (nflows > 1 && sum_r2 > 1e-12) ? (sum_r * sum_r) / ((double)nflows * sum_r2) : 1.0;

    printf("RESULT goodput_mbps=%.2f q50_ms=%.2f q95_ms=%.2f wire_amp=%.3f jain=%.4f min_flow_mbps=%.2f qdrops=%llu fifo_clamped=%llu\n",
           mbps, q50, q95, wire, jain, (nflows > 1 ? min_r : mbps),
           (unsigned long long)g_link.ch[0].q_drops,
           (unsigned long long)g_fifo_clamped);
    return 0;
}

static int run_mixed(double dur_s, enum sscp_cc_id cc) {
    const int NL = 8, NS = 50;
    const uint32_t SHORT_BYTES = 256U * 1024U;
    sscp_init(160);

    static struct ep ep_ltx[8], ep_lrx[8], ep_stx[50], ep_srx[50];
    static struct sscp_transport_class tr_ltx[8], tr_lrx[8], tr_stx[50], tr_srx[50];
    uint64_t l_rx[8], l_rx_ss[8];
    memset(l_rx, 0, sizeof(l_rx));
    memset(l_rx_ss, 0, sizeof(l_rx_ss));

    for (int i = 0; i < NL; ++i) {
        ep_ltx[i].dir = 0; ep_ltx[i].fid = i;
        ep_lrx[i].dir = 1; ep_lrx[i].fid = i;
        memset(&tr_ltx[i], 0, sizeof(tr_ltx[i]));
        memset(&tr_lrx[i], 0, sizeof(tr_lrx[i]));
        tr_ltx[i].send = link_send; tr_ltx[i].user = &ep_ltx[i];
        tr_lrx[i].send = link_send; tr_lrx[i].user = &ep_lrx[i];
        sscp_stream_alloc(&tr_ltx[i], 100 + i * 2, 101 + i * 2);
        sscp_stream_alloc(&tr_lrx[i], 101 + i * 2, 100 + i * 2);
        sscp_set_cc(100 + i * 2, cc);
        sscp_set_cc(101 + i * 2, SSCP_CC_AIMD);
        sscp_connect(100 + i * 2, 0, NULL, 0);
    }

    uint64_t tpm = (uint64_t)SSCP_TICK_SCALE;
    uint64_t tps = 1000ULL * tpm;
    uint64_t s_start[50];
    uint32_t s_sent[50], s_recv[50];
    double s_done_ms[50];
    int s_active[50], s_done[50];
    memset(s_sent, 0, sizeof(s_sent));
    memset(s_recv, 0, sizeof(s_recv));
    memset(s_done_ms, 0, sizeof(s_done_ms));
    memset(s_active, 0, sizeof(s_active));
    memset(s_done, 0, sizeof(s_done));
    for (int j = 0; j < NS; ++j) {
        s_start[j] = (uint64_t)((10000ULL + (uint64_t)j * 2000ULL) * tpm);
        ep_stx[j].dir = 0; ep_stx[j].fid = NL + j;
        ep_srx[j].dir = 1; ep_srx[j].fid = NL + j;
        memset(&tr_stx[j], 0, sizeof(tr_stx[j]));
        memset(&tr_srx[j], 0, sizeof(tr_srx[j]));
        tr_stx[j].send = link_send; tr_stx[j].user = &ep_stx[j];
        tr_srx[j].send = link_send; tr_srx[j].user = &ep_srx[j];
    }

    static uint8_t sbuf[4096], rbuf[16384];
    memset(sbuf, 0x5A, sizeof(sbuf));

    uint64_t dur_ticks = (uint64_t)(dur_s * (double)tps);
    uint64_t m_after = 10000ULL * tpm;
    double *qs = (double *)malloc((size_t)(dur_s * 100.0 + 32.0) * sizeof(double));
    size_t nq = 0;

    for (uint64_t t = 0; t < dur_ticks; ++t) {
        g_now_tick = (uint64_t)t;
        for (int j = 0; j < NS; ++j) {
            if (!s_active[j] && !s_done[j] && t >= s_start[j]) {
                int sfd = 300 + j * 2, rfd = 301 + j * 2;
                sscp_stream_alloc(&tr_stx[j], sfd, rfd);
                sscp_stream_alloc(&tr_srx[j], rfd, sfd);
                sscp_set_cc(sfd, cc);
                sscp_set_cc(rfd, SSCP_CC_AIMD);
                sscp_connect(sfd, 0, NULL, 0);
                s_active[j] = 1;
            }
        }
        pump_wheel((uint64_t)t);
        for (int i = 0; i < NL; ++i) {
            int sfd = 100 + i * 2, rfd = 101 + i * 2;
            struct sscp_stream *st = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sfd);
            if (st && st->state == SSCP_ESTABLISHED) {
                for (int k = 0; k < 16; ++k) {
                    if (st->snd_seq_q - st->snd_nxt >= 6 * 1024 * 1024) break;
                    if (sscp_send(sfd, sbuf, sizeof(sbuf)) != 0) break;
                }
            }
            struct sscp_stream *sr = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)rfd);
            if (sr && sr->state == SSCP_ESTABLISHED) {
                for (int k = 0; k < 16; ++k) {
                    int n = sscp_recv(rfd, rbuf, sizeof(rbuf));
                    if (n <= 0) break;
                    l_rx[i] += (uint64_t)n;
                    if (t >= m_after) l_rx_ss[i] += (uint64_t)n;
                }
            }
        }
        for (int j = 0; j < NS; ++j) {
            if (!s_active[j] || s_done[j]) continue;
            int sfd = 300 + j * 2, rfd = 301 + j * 2;
            struct sscp_stream *st = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sfd);
            if (st && st->state == SSCP_ESTABLISHED && s_sent[j] < SHORT_BYTES) {
                for (int k = 0; k < 16 && s_sent[j] < SHORT_BYTES; ++k) {
                    uint32_t rem = SHORT_BYTES - s_sent[j];
                    uint32_t ch = rem < sizeof(sbuf) ? rem : (uint32_t)sizeof(sbuf);
                    if (sscp_send(sfd, sbuf, ch) != 0) break;
                    s_sent[j] += ch;
                }
            }
            struct sscp_stream *sr = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)rfd);
            if (sr && sr->state == SSCP_ESTABLISHED) {
                for (int k = 0; k < 16; ++k) {
                    int n = sscp_recv(rfd, rbuf, sizeof(rbuf));
                    if (n <= 0) break;
                    s_recv[j] += (uint32_t)n;
                }
                if (s_recv[j] >= SHORT_BYTES) {
                    s_done[j] = 1;
                    s_active[j] = 0;
                    s_done_ms[j] = (double)(t - s_start[j]) / (double)tpm;
                    struct sscp_stream *ct = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sfd);
                    struct sscp_stream *cr = (struct sscp_stream *)hashmap_get(&sscp_stream_map, (void *)(uintptr_t)rfd);
                    if (ct) sscp_stream_free(ct);
                    if (cr) sscp_stream_free(cr);
                }
            }
        }
        if ((t % (10ULL * tpm)) == 0ULL && t >= m_after) {
            double now_ms = (double)t / (double)tpm;
            double qn = (g_link.ch[0].bn_mode == NETSIM_BN_FIFO && g_link.ch[0].next_tx_ms > now_ms)
                            ? (g_link.ch[0].next_tx_ms - now_ms) : 0.0;
            qs[nq++] = qn;
        }
    }

    qsort(qs, nq, sizeof(double), cmp_dbl);
    double q95 = nq ? qs[(size_t)(nq * 0.95)] : 0.0;
    free(qs);

    double s1 = 0.0, s2 = 0.0, min_l = 1e9;
    double ss_s = (double)(dur_ticks - m_after) / (double)tps;
    for (int i = 0; i < NL; ++i) {
        double r = (double)l_rx_ss[i] * 8.0 / (ss_s * 1e6);
        s1 += r; s2 += r * r;
        if (r < min_l) min_l = r;
    }
    double jain = (s2 > 1e-12) ? (s1 * s1) / ((double)NL * s2) : 0.0;

    double fcts[50];
    int nf = 0;
    for (int j = 0; j < NS; ++j) if (s_done[j]) fcts[nf++] = s_done_ms[j];
    qsort(fcts, (size_t)nf, sizeof(double), cmp_dbl);
    double p50 = nf ? fcts[nf / 2] : 99999.0;
    double p95 = nf ? fcts[(size_t)(nf * 0.95)] : 99999.0;

    printf("MIXED long_mbps=%.2f long_jain=%.4f min_long_mbps=%.2f short_comp=%d/%d fct_p50_ms=%.0f fct_p95_ms=%.0f q95_ms=%.2f\n",
           s1, jain, min_l, nf, NS, p50, p95, q95);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: wan_bench single|policer|shallow|mixed|multiflow ...\n");
        return 1;
    }
    g_pool = (struct pkt_ev *)calloc(POOL_CAP, sizeof(*g_pool));
    pool_reset();

    int rc = 0;
    if (strcmp(argv[1], "single") == 0 && argc >= 6) {
        netsim_init(&g_link, 180.0, 0x9E3779B97F4A7C15ULL);
        g_link.ch[0].enforce_fifo_order = 0;
        g_link.ch[1].enforce_fifo_order = 0;
        if (argc >= 7 && strcmp(argv[6], "--hard-slot") == 0)
            g_link.hard_slot_legacy = 1;
        if (netsim_load_trace(&g_link, argv[2]) != 0) { fprintf(stderr, "trace load err: %s\n", argv[2]); return 2; }
        netsim_set_fifo(&g_link, 0, atof(argv[4]), 250.0);
        rc = run_nflows(1, atof(argv[3]), parse_cc(argv[5]), 0);
    } else if (strcmp(argv[1], "policer") == 0 && argc >= 8) {
        netsim_init(&g_link, atof(argv[5]), 0x9E3779B97F4A7C15ULL);
        g_link.ch[0].enforce_fifo_order = 0;
        g_link.ch[1].enforce_fifo_order = 0;
        netsim_set_policer(&g_link, 0, atof(argv[4]), atof(argv[6]));
        rc = run_nflows(atoi(argv[2]), atof(argv[3]), parse_cc(argv[7]), 0);
    } else if (strcmp(argv[1], "shallow") == 0 && argc >= 8) {
        netsim_init(&g_link, atof(argv[5]), 0x9E3779B97F4A7C15ULL);
        g_link.ch[0].enforce_fifo_order = 0;
        g_link.ch[1].enforce_fifo_order = 0;
        netsim_set_fifo(&g_link, 0, atof(argv[4]), atof(argv[6]));
        rc = run_nflows(atoi(argv[2]), atof(argv[3]), parse_cc(argv[7]), 0);
    } else if (strcmp(argv[1], "mixed") == 0 && argc >= 6) {
        netsim_init(&g_link, 180.0, 0x9E3779B97F4A7C15ULL);
        g_link.ch[0].enforce_fifo_order = 0;
        g_link.ch[1].enforce_fifo_order = 0;
        if (netsim_load_trace(&g_link, argv[2]) != 0) { fprintf(stderr, "trace load err: %s\n", argv[2]); return 2; }
        netsim_set_fifo(&g_link, 0, atof(argv[4]), 250.0);
        rc = run_mixed(atof(argv[3]), parse_cc(argv[5]));
    } else if (strcmp(argv[1], "multiflow") == 0 && argc >= 7) {
        netsim_init(&g_link, 180.0, 0x9E3779B97F4A7C15ULL);
        g_link.ch[0].enforce_fifo_order = 0;
        g_link.ch[1].enforce_fifo_order = 0;
        if (netsim_load_trace(&g_link, argv[2]) != 0) { fprintf(stderr, "trace load err: %s\n", argv[2]); return 2; }
        netsim_set_fifo(&g_link, 0, atof(argv[5]), 250.0);
        rc = run_nflows(atoi(argv[3]), atof(argv[4]), parse_cc(argv[6]), 1);
    } else {
        fprintf(stderr, "Invalid arguments\n");
        rc = 1;
    }

    netsim_free(&g_link);
    free(g_pool);
    return rc;
}
