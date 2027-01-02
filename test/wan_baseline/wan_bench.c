/*
 * wan_bench.c — Real-WAN Trace & Torture Benchmark Harness on unified test/sim/vnet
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
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sscp.h"
#include "vnet.h"

#include "sscp.c"

#define WAN_WIRE_OVERHEAD 42U
#define WAN_MAX_FLOWS     256
#define WAN_MIX_LONG      8
#define WAN_MIX_SHORT     50
#define WAN_SHORT_BYTES   (256U * 1024U)
#define WAN_NS_PER_TICK   (1000000ULL / (uint64_t)SSCP_TICK_SCALE)

static uint64_t ms_to_ns_u64(double ms)
{
    if (ms <= 0.0)
        return 0ULL;
    return (uint64_t)(ms * 1000000.0 + 0.5);
}

static int cmp_dbl(const void *a, const void *b)
{
    double x;
    double y;

    x = *(const double *)a;
    y = *(const double *)b;
    return (x > y) - (x < y);
}

static enum sscp_cc_id parse_cc(const char *s)
{
    if (strcmp(s, "cubic") == 0)
        return SSCP_CC_CUBIC;
    if (strcmp(s, "aimd") == 0)
        return SSCP_CC_AIMD;
    return SSCP_CC_PROB;
}

static uint64_t next_timer_or(uint64_t limit)
{
    uint64_t exp;

    if (!sscp_timer_tree.first_node)
        return limit;
    exp = container_of(sscp_timer_tree.first_node, struct sscp_timer, node)->expire;
    if (exp < limit)
        return exp;
    return limit;
}

static double sample_fwd_q_ms(uint64_t t)
{
    struct netlink_ch *ch0;
    uint64_t now_ns;

    ch0 = vnet_channel(0);
    now_ns = t * WAN_NS_PER_TICK;
    if (ch0->bn_mode == NETLINK_BN_FIFO && ch0->next_tx_free_ns > now_ns)
        return (double)(ch0->next_tx_free_ns - now_ns) * 1e-6;
    return 0.0;
}

static void feed_long_flow(struct sscp_stream *st, struct sscp_stream *sr,
                           int sid_tx, int sid_rx, uint8_t *sbuf, size_t slen,
                           uint8_t *rbuf, size_t rlen, uint64_t t, uint64_t m_after,
                           uint64_t *rx_all, uint64_t *rx_ss)
{
    int k;

    if (st && st->state == SSCP_ESTABLISHED) {
        for (k = 0; k < 16; ++k) {
            if (st->snd_seq_q - st->snd_nxt >= 6U * 1024U * 1024U)
                break;
            if (sscp_send(sid_tx, sbuf, slen) != 0)
                break;
        }
    }
    if (sr && sr->state == SSCP_ESTABLISHED) {
        for (k = 0; k < 16; ++k) {
            int n;

            n = sscp_recv(sid_rx, rbuf, rlen);
            if (n <= 0)
                break;
            *rx_all += (uint64_t)n;
            if (t >= m_after)
                *rx_ss += (uint64_t)n;
        }
    }
}

static int run_nflows(int nflows, double dur_s, enum sscp_cc_id cc, int staggered)
{
    static struct vnet_endpoint ep_tx[WAN_MAX_FLOWS];
    static struct vnet_endpoint ep_rx[WAN_MAX_FLOWS];
    static struct sscp_transport_class tr_tx[WAN_MAX_FLOWS];
    static struct sscp_transport_class tr_rx[WAN_MAX_FLOWS];
    static uint8_t sbuf[4096];
    static uint8_t rbuf[16384];
    struct sscp_stream *st[WAN_MAX_FLOWS];
    struct sscp_stream *sr[WAN_MAX_FLOWS];
    int sid_tx[WAN_MAX_FLOWS];
    int sid_rx[WAN_MAX_FLOWS];
    int started[WAN_MAX_FLOWS];
    uint64_t starts[WAN_MAX_FLOWS];
    uint64_t rx_all[WAN_MAX_FLOWS];
    uint64_t rx_ss[WAN_MAX_FLOWS];
    uint64_t tpm;
    uint64_t tps;
    uint64_t dur_ticks;
    uint64_t m_after;
    uint64_t sample_step;
    uint64_t next_sample;
    uint64_t t;
    double *qs;
    size_t nq;
    double q50;
    double q95;
    uint64_t tot_all;
    uint64_t tot_ss;
    double sum_r;
    double sum_r2;
    double min_r;
    double ss_s;
    double mbps;
    double wire;
    double jain;
    struct netlink_ch *ch0;
    struct netlink_ch *ch1;
    int i;

    if (nflows > WAN_MAX_FLOWS)
        nflows = WAN_MAX_FLOWS;
    sscp_init((size_t)nflows * 4U + 32U);
    memset(st, 0, sizeof(st));
    memset(sr, 0, sizeof(sr));
    memset(started, 0, sizeof(started));
    memset(rx_all, 0, sizeof(rx_all));
    memset(rx_ss, 0, sizeof(rx_ss));
    memset(sbuf, 0x5A, sizeof(sbuf));

    tpm = (uint64_t)SSCP_TICK_SCALE;
    tps = 1000ULL * tpm;
    for (i = 0; i < nflows; ++i) {
        int grp;

        ep_tx[i] = (struct vnet_endpoint) { .direction = 0U, .fid = (uint32_t)i };
        ep_rx[i] = (struct vnet_endpoint) { .direction = 1U, .fid = (uint32_t)i };
        memset(&tr_tx[i], 0, sizeof(tr_tx[i]));
        memset(&tr_rx[i], 0, sizeof(tr_rx[i]));
        tr_tx[i].send = vnet_send;
        tr_tx[i].user = &ep_tx[i];
        tr_rx[i].send = vnet_send;
        tr_rx[i].user = &ep_rx[i];
        sid_tx[i] = 100 + i * 2;
        sid_rx[i] = 101 + i * 2;
        grp = (nflows >= 4) ? (nflows / 4) : 1;
        starts[i] = staggered ? ((uint64_t)(i / grp) * 15000ULL * tpm) : 0ULL;
    }

    dur_ticks = (uint64_t)(dur_s * (double)tps);
    if (staggered)
        m_after = 55000ULL * tpm;
    else if (dur_ticks > 15000ULL * tpm)
        m_after = 5000ULL * tpm;
    else
        m_after = 0ULL;
    if (m_after >= dur_ticks)
        m_after = dur_ticks / 2ULL;

    sample_step = 10ULL * tpm;
    next_sample = m_after;
    qs = (double *)malloc((size_t)(dur_s * 100.0 + 32.0) * sizeof(*qs));
    if (!qs) {
#ifndef SSCP_LEGACY_CORE
        sscp_deinit();
#endif
        return 1;
    }
    nq = 0U;
    t = 0ULL;

    for (;;) {
        uint64_t target;

        for (i = 0; i < nflows; ++i) {
            if (!started[i] && t >= starts[i]) {
                st[i] = sscp_stream_alloc(&tr_tx[i], sid_tx[i], sid_rx[i]);
                sr[i] = sscp_stream_alloc(&tr_rx[i], sid_rx[i], sid_tx[i]);
                sscp_set_cc(sid_tx[i], cc);
                sscp_set_cc(sid_rx[i], SSCP_CC_AIMD);
                sscp_connect(sid_tx[i], 0, NULL, 0);
                started[i] = 1;
            }
            if (started[i]) {
                feed_long_flow(st[i], sr[i], sid_tx[i], sid_rx[i],
                               sbuf, sizeof(sbuf), rbuf, sizeof(rbuf),
                               t, m_after, &rx_all[i], &rx_ss[i]);
            }
        }
        while (next_sample <= t && next_sample < dur_ticks) {
            qs[nq++] = sample_fwd_q_ms(next_sample);
            next_sample += sample_step;
        }
        if (t >= dur_ticks)
            break;

        target = dur_ticks;
        if (next_sample < target)
            target = next_sample;
        for (i = 0; i < nflows; ++i) {
            if (!started[i] && starts[i] < target)
                target = starts[i];
        }
        target = next_timer_or(target);
        vnet_step_to(target);
        t = sscp_now_time();
    }

    qsort(qs, nq, sizeof(*qs), cmp_dbl);
    q50 = nq ? qs[nq / 2U] : 0.0;
    q95 = nq ? qs[(size_t)((double)nq * 0.95)] : 0.0;
    free(qs);

    tot_all = 0ULL;
    tot_ss = 0ULL;
    sum_r = 0.0;
    sum_r2 = 0.0;
    min_r = 1e9;
    ss_s = (double)(dur_ticks - m_after) / (double)tps;
    for (i = 0; i < nflows; ++i) {
        double r;

        tot_all += rx_all[i];
        tot_ss += rx_ss[i];
        r = (double)rx_ss[i] * 8.0 / (ss_s * 1e6);
        sum_r += r;
        sum_r2 += r * r;
        if (r < min_r)
            min_r = r;
        if (st[i])
            sscp_stream_free(st[i]);
        if (sr[i])
            sscp_stream_free(sr[i]);
    }

    ch0 = vnet_channel(0);
    ch1 = vnet_channel(1);
    mbps = (double)tot_ss * 8.0 / (ss_s * 1e6);
    wire = tot_all ? ((double)ch0->tx_bytes / (double)tot_all) : 0.0;
    jain = (nflows > 1 && sum_r2 > 1e-12) ? ((sum_r * sum_r) / ((double)nflows * sum_r2)) : 1.0;

    printf("RESULT goodput_mbps=%.2f q50_ms=%.2f q95_ms=%.2f wire_amp=%.3f jain=%.4f min_flow_mbps=%.2f qdrops=%llu fifo_clamped=%llu\n",
           mbps, q50, q95, wire, jain, (nflows > 1 ? min_r : mbps),
           (unsigned long long)ch0->q_drops,
           (unsigned long long)(ch0->fifo_clamped + ch1->fifo_clamped));
#ifndef SSCP_LEGACY_CORE
    sscp_deinit();
#endif
    return 0;
}

static int run_mixed(double dur_s, enum sscp_cc_id cc)
{
    static struct vnet_endpoint ep_ltx[WAN_MIX_LONG];
    static struct vnet_endpoint ep_lrx[WAN_MIX_LONG];
    static struct vnet_endpoint ep_stx[WAN_MIX_SHORT];
    static struct vnet_endpoint ep_srx[WAN_MIX_SHORT];
    static struct sscp_transport_class tr_ltx[WAN_MIX_LONG];
    static struct sscp_transport_class tr_lrx[WAN_MIX_LONG];
    static struct sscp_transport_class tr_stx[WAN_MIX_SHORT];
    static struct sscp_transport_class tr_srx[WAN_MIX_SHORT];
    static uint8_t sbuf[4096];
    static uint8_t rbuf[16384];
    struct sscp_stream *lst[WAN_MIX_LONG];
    struct sscp_stream *lsr[WAN_MIX_LONG];
    struct sscp_stream *sst[WAN_MIX_SHORT];
    struct sscp_stream *ssr[WAN_MIX_SHORT];
    uint64_t l_rx[WAN_MIX_LONG];
    uint64_t l_rx_ss[WAN_MIX_LONG];
    uint64_t s_start[WAN_MIX_SHORT];
    uint32_t s_sent[WAN_MIX_SHORT];
    uint32_t s_recv[WAN_MIX_SHORT];
    double s_done_ms[WAN_MIX_SHORT];
    int s_active[WAN_MIX_SHORT];
    int s_done[WAN_MIX_SHORT];
    uint64_t tpm;
    uint64_t tps;
    uint64_t dur_ticks;
    uint64_t m_after;
    uint64_t sample_step;
    uint64_t next_sample;
    uint64_t t;
    double *qs;
    size_t nq;
    double q95;
    double s1;
    double s2;
    double min_l;
    double ss_s;
    double jain;
    double fcts[WAN_MIX_SHORT];
    int nf;
    double p50;
    double p95;
    int i;
    int j;

    sscp_init(160);
    memset(l_rx, 0, sizeof(l_rx));
    memset(l_rx_ss, 0, sizeof(l_rx_ss));
    memset(sst, 0, sizeof(sst));
    memset(ssr, 0, sizeof(ssr));
    memset(s_sent, 0, sizeof(s_sent));
    memset(s_recv, 0, sizeof(s_recv));
    memset(s_done_ms, 0, sizeof(s_done_ms));
    memset(s_active, 0, sizeof(s_active));
    memset(s_done, 0, sizeof(s_done));
    memset(sbuf, 0x5A, sizeof(sbuf));

    for (i = 0; i < WAN_MIX_LONG; ++i) {
        ep_ltx[i] = (struct vnet_endpoint) { .direction = 0U, .fid = (uint32_t)i };
        ep_lrx[i] = (struct vnet_endpoint) { .direction = 1U, .fid = (uint32_t)i };
        memset(&tr_ltx[i], 0, sizeof(tr_ltx[i]));
        memset(&tr_lrx[i], 0, sizeof(tr_lrx[i]));
        tr_ltx[i].send = vnet_send;
        tr_ltx[i].user = &ep_ltx[i];
        tr_lrx[i].send = vnet_send;
        tr_lrx[i].user = &ep_lrx[i];
        lst[i] = sscp_stream_alloc(&tr_ltx[i], 100 + i * 2, 101 + i * 2);
        lsr[i] = sscp_stream_alloc(&tr_lrx[i], 101 + i * 2, 100 + i * 2);
        sscp_set_cc(100 + i * 2, cc);
        sscp_set_cc(101 + i * 2, SSCP_CC_AIMD);
        sscp_connect(100 + i * 2, 0, NULL, 0);
    }

    tpm = (uint64_t)SSCP_TICK_SCALE;
    tps = 1000ULL * tpm;
    for (j = 0; j < WAN_MIX_SHORT; ++j) {
        s_start[j] = (10000ULL + (uint64_t)j * 2000ULL) * tpm;
        ep_stx[j] = (struct vnet_endpoint) { .direction = 0U, .fid = (uint32_t)(WAN_MIX_LONG + j) };
        ep_srx[j] = (struct vnet_endpoint) { .direction = 1U, .fid = (uint32_t)(WAN_MIX_LONG + j) };
        memset(&tr_stx[j], 0, sizeof(tr_stx[j]));
        memset(&tr_srx[j], 0, sizeof(tr_srx[j]));
        tr_stx[j].send = vnet_send;
        tr_stx[j].user = &ep_stx[j];
        tr_srx[j].send = vnet_send;
        tr_srx[j].user = &ep_srx[j];
    }

    dur_ticks = (uint64_t)(dur_s * (double)tps);
    m_after = 10000ULL * tpm;
    sample_step = 10ULL * tpm;
    next_sample = m_after;
    qs = (double *)malloc((size_t)(dur_s * 100.0 + 32.0) * sizeof(*qs));
    if (!qs) {
#ifndef SSCP_LEGACY_CORE
        sscp_deinit();
#endif
        return 1;
    }
    nq = 0U;
    t = 0ULL;

    for (;;) {
        uint64_t target;

        for (j = 0; j < WAN_MIX_SHORT; ++j) {
            if (!s_active[j] && !s_done[j] && t >= s_start[j]) {
                int sfd;
                int rfd;

                sfd = 300 + j * 2;
                rfd = 301 + j * 2;
                sst[j] = sscp_stream_alloc(&tr_stx[j], sfd, rfd);
                ssr[j] = sscp_stream_alloc(&tr_srx[j], rfd, sfd);
                sscp_set_cc(sfd, cc);
                sscp_set_cc(rfd, SSCP_CC_AIMD);
                sscp_connect(sfd, 0, NULL, 0);
                s_active[j] = 1;
            }
        }
        for (i = 0; i < WAN_MIX_LONG; ++i) {
            feed_long_flow(lst[i], lsr[i], 100 + i * 2, 101 + i * 2,
                           sbuf, sizeof(sbuf), rbuf, sizeof(rbuf),
                           t, m_after, &l_rx[i], &l_rx_ss[i]);
        }
        for (j = 0; j < WAN_MIX_SHORT; ++j) {
            int sfd;
            int rfd;
            int k;

            if (!s_active[j] || s_done[j])
                continue;
            sfd = 300 + j * 2;
            rfd = 301 + j * 2;
            if (sst[j] && sst[j]->state == SSCP_ESTABLISHED && s_sent[j] < WAN_SHORT_BYTES) {
                for (k = 0; k < 16 && s_sent[j] < WAN_SHORT_BYTES; ++k) {
                    uint32_t rem;
                    uint32_t chunk;

                    rem = WAN_SHORT_BYTES - s_sent[j];
                    chunk = (rem < sizeof(sbuf)) ? rem : (uint32_t)sizeof(sbuf);
                    if (sscp_send(sfd, sbuf, chunk) != 0)
                        break;
                    s_sent[j] += chunk;
                }
            }
            if (ssr[j] && ssr[j]->state == SSCP_ESTABLISHED) {
                for (k = 0; k < 16; ++k) {
                    int n;

                    n = sscp_recv(rfd, rbuf, sizeof(rbuf));
                    if (n <= 0)
                        break;
                    s_recv[j] += (uint32_t)n;
                }
                if (s_recv[j] >= WAN_SHORT_BYTES) {
                    s_done[j] = 1;
                    s_active[j] = 0;
                    s_done_ms[j] = (double)(t - s_start[j]) / (double)tpm;
                    if (sst[j])
                        sscp_stream_free(sst[j]);
                    if (ssr[j])
                        sscp_stream_free(ssr[j]);
                    sst[j] = NULL;
                    ssr[j] = NULL;
                }
            }
        }
        while (next_sample <= t && next_sample < dur_ticks) {
            qs[nq++] = sample_fwd_q_ms(next_sample);
            next_sample += sample_step;
        }
        if (t >= dur_ticks)
            break;

        target = dur_ticks;
        if (next_sample < target)
            target = next_sample;
        for (j = 0; j < WAN_MIX_SHORT; ++j) {
            if (!s_active[j] && !s_done[j] && s_start[j] < target)
                target = s_start[j];
        }
        target = next_timer_or(target);
        vnet_step_to(target);
        t = sscp_now_time();
    }

    qsort(qs, nq, sizeof(*qs), cmp_dbl);
    q95 = nq ? qs[(size_t)((double)nq * 0.95)] : 0.0;
    free(qs);

    s1 = 0.0;
    s2 = 0.0;
    min_l = 1e9;
    ss_s = (double)(dur_ticks - m_after) / (double)tps;
    for (i = 0; i < WAN_MIX_LONG; ++i) {
        double r;

        r = (double)l_rx_ss[i] * 8.0 / (ss_s * 1e6);
        s1 += r;
        s2 += r * r;
        if (r < min_l)
            min_l = r;
        if (lst[i])
            sscp_stream_free(lst[i]);
        if (lsr[i])
            sscp_stream_free(lsr[i]);
    }
    for (j = 0; j < WAN_MIX_SHORT; ++j) {
        if (sst[j])
            sscp_stream_free(sst[j]);
        if (ssr[j])
            sscp_stream_free(ssr[j]);
    }

    jain = (s2 > 1e-12) ? ((s1 * s1) / ((double)WAN_MIX_LONG * s2)) : 0.0;
    nf = 0;
    for (j = 0; j < WAN_MIX_SHORT; ++j) {
        if (s_done[j])
            fcts[nf++] = s_done_ms[j];
    }
    qsort(fcts, (size_t)nf, sizeof(*fcts), cmp_dbl);
    p50 = nf ? fcts[nf / 2] : 99999.0;
    p95 = nf ? fcts[(size_t)((double)nf * 0.95)] : 99999.0;

    printf("MIXED long_mbps=%.2f long_jain=%.4f min_long_mbps=%.2f short_comp=%d/%d fct_p50_ms=%.0f fct_p95_ms=%.0f q95_ms=%.2f\n",
           s1, jain, min_l, nf, WAN_MIX_SHORT, p50, p95, q95);
#ifndef SSCP_LEGACY_CORE
    sscp_deinit();
#endif
    return 0;
}

static void setup_wan_base(double rtt_ms, const struct sim_trace *tr)
{
    struct netlink_ch *ch0;
    struct netlink_ch *ch1;
    uint64_t prop_ns;

    vnet_init(0U, 0U, 0U, 1U);
    ch0 = vnet_channel(0);
    ch1 = vnet_channel(1);
    prop_ns = ms_to_ns_u64(0.5 * rtt_ms);
    ch0->base_prop_ns = prop_ns;
    ch1->base_prop_ns = prop_ns;
    ch0->wire_overhead = WAN_WIRE_OVERHEAD;
    ch1->wire_overhead = WAN_WIRE_OVERHEAD;
    ch0->enforce_flow_fifo = 1;
    ch1->enforce_flow_fifo = 1;
    netlink_ch_reseed(ch0, NETLINK_DEFAULT_SEED);
    netlink_ch_reseed(ch1, NETLINK_DEFAULT_SEED);
    if (tr) {
        netlink_ch_set_trace(ch0, tr);
        netlink_ch_set_trace(ch1, tr);
    }
}

int main(int argc, char **argv)
{
    struct sim_trace tr;
    int has_trace;
    int rc;

    if (argc < 5) {
        fprintf(stderr, "Usage: wan_bench single|policer|shallow|mixed|multiflow ...\n");
        return 1;
    }

    memset(&tr, 0, sizeof(tr));
    has_trace = 0;
    rc = 0;

    if (strcmp(argv[1], "single") == 0 && argc >= 6) {
        if (sim_trace_load(&tr, argv[2]) != 0) {
            fprintf(stderr, "trace load err: %s\n", argv[2]);
            return 2;
        }
        has_trace = 1;
        setup_wan_base(180.0, &tr);
        netlink_ch_set_fifo(vnet_channel(0), atof(argv[4]), ms_to_ns_u64(250.0));
        rc = run_nflows(1, atof(argv[3]), parse_cc(argv[5]), 0);
    } else if (strcmp(argv[1], "policer") == 0 && argc >= 8) {
        setup_wan_base(atof(argv[5]), NULL);
        netlink_ch_set_policer(vnet_channel(0), atof(argv[4]), atof(argv[6]) * 1024.0);
        rc = run_nflows(atoi(argv[2]), atof(argv[3]), parse_cc(argv[7]), 0);
    } else if (strcmp(argv[1], "shallow") == 0 && argc >= 8) {
        setup_wan_base(atof(argv[5]), NULL);
        netlink_ch_set_fifo(vnet_channel(0), atof(argv[4]), ms_to_ns_u64(atof(argv[6])));
        rc = run_nflows(atoi(argv[2]), atof(argv[3]), parse_cc(argv[7]), 0);
    } else if (strcmp(argv[1], "mixed") == 0 && argc >= 6) {
        if (sim_trace_load(&tr, argv[2]) != 0) {
            fprintf(stderr, "trace load err: %s\n", argv[2]);
            return 2;
        }
        has_trace = 1;
        setup_wan_base(180.0, &tr);
        netlink_ch_set_fifo(vnet_channel(0), atof(argv[4]), ms_to_ns_u64(250.0));
        rc = run_mixed(atof(argv[3]), parse_cc(argv[5]));
    } else if (strcmp(argv[1], "multiflow") == 0 && argc >= 7) {
        if (sim_trace_load(&tr, argv[2]) != 0) {
            fprintf(stderr, "trace load err: %s\n", argv[2]);
            return 2;
        }
        has_trace = 1;
        setup_wan_base(180.0, &tr);
        netlink_ch_set_fifo(vnet_channel(0), atof(argv[5]), ms_to_ns_u64(250.0));
        rc = run_nflows(atoi(argv[3]), atof(argv[4]), parse_cc(argv[6]), 1);
    } else {
        fprintf(stderr, "Invalid arguments\n");
        rc = 1;
    }

    vnet_free();
    if (has_trace)
        sim_trace_free(&tr);
    return rc;
}
