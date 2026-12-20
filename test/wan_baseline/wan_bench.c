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

static uint64_t g_now_tick = 0;
uint64_t sscp_now_time(void) { return g_now_tick; }

#define SSCP_CORE_INCLUDED
#include "../../sscp.c"

enum { MAX_F = 128, WHEEL_SIZE = 65536, WHEEL_MASK = 65535, POOL_CAP = 65536 };

struct pkt_ev {
    struct pkt_ev *next;
    size_t len;
    uint8_t data[MTU + 64];
};

static struct pkt_ev *g_pool = NULL, *g_free_head = NULL;
static struct pkt_ev *g_wheel_head[WHEEL_SIZE], *g_wheel_tail[WHEEL_SIZE];

static int g_link_mode = 0; /* 0=trace+fifo, 1=policer, 2=shallow */
static double g_cap_mbps = 100.0;
static double g_base_rtt_ms = 180.0;
static double g_max_q_ms = 250.0;
static double g_tb_tokens = 0.0;
static double g_tb_burst = 32768.0;
static double g_tb_last_ms = 0.0;

static double g_next_tx_ms[2];
static uint64_t g_last_deliv[2][MAX_F];
static uint64_t g_tx_bytes_all = 0, g_q_drops = 0, g_p_drops = 0;

struct tslot { uint8_t lost; float up_ms; float dn_ms; };
static struct tslot *g_trace = NULL;
static size_t g_trace_n = 0;
static double g_trace_dt = 50.0;

static void pool_reset(void) {
    memset(g_wheel_head, 0, sizeof(g_wheel_head));
    memset(g_wheel_tail, 0, sizeof(g_wheel_tail));
    g_free_head = NULL;
    for (int i = POOL_CAP - 1; i >= 0; --i) {
        g_pool[i].next = g_free_head;
        g_free_head = &g_pool[i];
    }
    g_next_tx_ms[0] = g_next_tx_ms[1] = 0.0;
    memset(g_last_deliv, 0, sizeof(g_last_deliv));
    g_tx_bytes_all = 0;
    g_q_drops = 0;
    g_p_drops = 0;
    g_tb_last_ms = 0.0;
}

static int load_trace(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    free(g_trace);
    size_t cap = 4096;
    g_trace = (struct tslot *)calloc(cap, sizeof(*g_trace));
    g_trace_n = 0;
    char line[256];
    if (!fgets(line, sizeof(line), fp)) { fclose(fp); return -1; }
    double prev_t = -1.0;
    while (fgets(line, sizeof(line), fp)) {
        long seq; double sm; int lost; float up, dn;
        if (sscanf(line, "%ld,%lf,%d,%f,%f", &seq, &sm, &lost, &up, &dn) < 5) continue;
        if (prev_t >= 0.0 && g_trace_n == 1 && (sm - prev_t) > 0.5)
            g_trace_dt = sm - prev_t;
        prev_t = sm;
        if (g_trace_n == cap) {
            cap *= 2;
            g_trace = (struct tslot *)realloc(g_trace, cap * sizeof(*g_trace));
        }
        g_trace[g_trace_n].lost = (uint8_t)(lost ? 1 : 0);
        g_trace[g_trace_n].up_ms = up > 0 ? up : 0;
        g_trace[g_trace_n].dn_ms = dn > 0 ? dn : 0;
        g_trace_n++;
    }
    fclose(fp);
    return g_trace_n > 20 ? 0 : -1;
}

struct ep { int dir; int fid; };

static int link_send(void *user, const void *buf, size_t len) {
    struct ep *e = (struct ep *)user;
    int dir = e->dir;
    int fid = e->fid & (MAX_F - 1);
    double now = (double)g_now_tick / (double)SSCP_TICK_SCALE;
    double wire_len = (double)len + 42.0;
    if (dir == 0) g_tx_bytes_all += (uint64_t)wire_len;

    double prop_ms = 0.5 * g_base_rtt_ms;
    if (g_link_mode == 0 && g_trace_n > 0) {
        size_t idx = (size_t)(now / g_trace_dt) % g_trace_n;
        if (dir == 0) {
            if (g_trace[idx].lost) { g_p_drops++; return (int)len; }
            prop_ms += g_trace[idx].dn_ms;
        } else {
            prop_ms += g_trace[idx].up_ms;
        }
    }

    double q_ms = 0.0;
    if (dir == 0) {
        if (g_link_mode == 1) {
            double dt_ms = now - g_tb_last_ms;
            if (dt_ms > 0.0) {
                g_tb_tokens += (g_cap_mbps * 125.0) * dt_ms;
                if (g_tb_tokens > g_tb_burst) g_tb_tokens = g_tb_burst;
                g_tb_last_ms = now;
            }
            if (g_tb_tokens < wire_len) {
                g_p_drops++;
                return (int)len;
            }
            g_tb_tokens -= wire_len;
            q_ms = 0.0;
        } else {
            double start = g_next_tx_ms[0] > now ? g_next_tx_ms[0] : now;
            double ser_ms = (wire_len * 8.0) / (g_cap_mbps * 1000.0);
            if (g_max_q_ms > 0.0 && (start - now) + ser_ms > g_max_q_ms) {
                g_q_drops++;
                return (int)len;
            }
            g_next_tx_ms[0] = start + ser_ms;
            q_ms = g_next_tx_ms[0] - now;
        }
    }

    uint64_t deliv = (uint64_t)((now + prop_ms + q_ms) * (double)SSCP_TICK_SCALE + 0.5);
    if (deliv <= g_now_tick) deliv = g_now_tick + 1;
    if (deliv < g_last_deliv[dir][fid]) deliv = g_last_deliv[dir][fid];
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
            double qn = g_next_tx_ms[0] > now_ms ? (g_next_tx_ms[0] - now_ms) : 0.0;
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
    double wire = tot_all ? (double)g_tx_bytes_all / (double)tot_all : 0.0;
    double jain = (nflows > 1 && sum_r2 > 1e-12) ? (sum_r * sum_r) / ((double)nflows * sum_r2) : 1.0;

    printf("RESULT goodput_mbps=%.2f q50_ms=%.2f q95_ms=%.2f wire_amp=%.3f jain=%.4f min_flow_mbps=%.2f qdrops=%llu\n",
           mbps, q50, q95, wire, jain, (nflows > 1 ? min_r : mbps), (unsigned long long)g_q_drops);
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
            double qn = g_next_tx_ms[0] > now_ms ? (g_next_tx_ms[0] - now_ms) : 0.0;
            qs[nq++] = qn;
        }
    }

    qsort(qs, nq, sizeof(double), cmp_dbl);
    double q95 = nq ? qs[(size_t)(nq * 0.95)] : 0.0;
    free(qs);

    double s1 = 0.0, s2 = 0.0;
    double ss_s = (double)(dur_ticks - m_after) / (double)tps;
    for (int i = 0; i < NL; ++i) {
        double r = (double)l_rx_ss[i] * 8.0 / (ss_s * 1e6);
        s1 += r; s2 += r * r;
    }
    double jain = (s2 > 1e-12) ? (s1 * s1) / ((double)NL * s2) : 0.0;

    double fcts[50];
    int nf = 0;
    for (int j = 0; j < NS; ++j) if (s_done[j]) fcts[nf++] = s_done_ms[j];
    qsort(fcts, (size_t)nf, sizeof(double), cmp_dbl);
    double p50 = nf ? fcts[nf / 2] : 99999.0;
    double p95 = nf ? fcts[(size_t)(nf * 0.95)] : 99999.0;

    printf("MIXED long_mbps=%.2f long_jain=%.4f short_comp=%d/%d fct_p50_ms=%.0f fct_p95_ms=%.0f q95_ms=%.2f\n",
           s1, jain, nf, NS, p50, p95, q95);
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
        g_link_mode = 0;
        g_base_rtt_ms = 180.0;
        g_max_q_ms = 250.0;
        if (load_trace(argv[2]) != 0) { fprintf(stderr, "trace load err: %s\n", argv[2]); return 2; }
        g_cap_mbps = atof(argv[4]);
        rc = run_nflows(1, atof(argv[3]), parse_cc(argv[5]), 0);
    } else if (strcmp(argv[1], "policer") == 0 && argc >= 8) {
        g_link_mode = 1;
        g_cap_mbps = atof(argv[4]);
        g_base_rtt_ms = atof(argv[5]);
        g_tb_burst = atof(argv[6]) * 1024.0;
        g_tb_tokens = g_tb_burst;
        rc = run_nflows(atoi(argv[2]), atof(argv[3]), parse_cc(argv[7]), 0);
    } else if (strcmp(argv[1], "shallow") == 0 && argc >= 8) {
        g_link_mode = 2;
        g_cap_mbps = atof(argv[4]);
        g_base_rtt_ms = atof(argv[5]);
        g_max_q_ms = atof(argv[6]);
        rc = run_nflows(atoi(argv[2]), atof(argv[3]), parse_cc(argv[7]), 0);
    } else if (strcmp(argv[1], "mixed") == 0 && argc >= 6) {
        g_link_mode = 0;
        g_base_rtt_ms = 180.0;
        g_max_q_ms = 250.0;
        if (load_trace(argv[2]) != 0) { fprintf(stderr, "trace load err: %s\n", argv[2]); return 2; }
        g_cap_mbps = atof(argv[4]);
        rc = run_mixed(atof(argv[3]), parse_cc(argv[5]));
    } else if (strcmp(argv[1], "multiflow") == 0 && argc >= 7) {
        g_link_mode = 0;
        g_base_rtt_ms = 180.0;
        g_max_q_ms = 250.0;
        if (load_trace(argv[2]) != 0) { fprintf(stderr, "trace load err: %s\n", argv[2]); return 2; }
        g_cap_mbps = atof(argv[5]);
        rc = run_nflows(atoi(argv[3]), atof(argv[4]), parse_cc(argv[6]), 1);
    } else {
        fprintf(stderr, "Invalid arguments\n");
        rc = 1;
    }

    free(g_trace);
    free(g_pool);
    return rc;
}
