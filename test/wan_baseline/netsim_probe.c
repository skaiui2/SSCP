/*
 * netsim_probe.c — Direct C verification harness for test/sim/netlink + trace
 *
 * Subcommands:
 *   synth <p_bar> <tau_b_ms> <p_b> <p_g> <rate_mbps> <dur_s> <seed_hex> <out_bin>
 *   fifo <cap_mbps> <max_q_ms> <offered_mbps> <dur_s>
 *   policer <cap_mbps> <burst_kb> <offered_mbps> <dur_s>
 *   mahimahi <max_q_ms> <offered_mbps> <dur_s>
 *   trace <csv_path> <hard_slot> <tau_b_ms> <p_b> <p_g> <rate_mbps> <dur_s> <out_bin> [ack_mult]
 *   jitter <uniform|exp> <param_ms> <preserve_order> <n_pkts> <seed_hex>
 *   bwstep <drop52|step3>
 */
#include "netlink.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t ms_to_ns_u64(double ms)
{
    if (ms <= 0.0)
        return 0ULL;
    return (uint64_t)(ms * 1000000.0 + 0.5);
}

static int run_synth(int argc, char **argv)
{
    double p_bar;
    double tau_b;
    double p_b;
    double p_g;
    double rate_mbps;
    double dur_s;
    uint64_t seed;
    FILE *fp;
    struct netlink_ch ch;
    double wire_bytes;
    double dt_ms;
    uint64_t n_pkts;
    uint64_t dropped;
    uint64_t i;

    p_bar = atof(argv[2]);
    tau_b = atof(argv[3]);
    p_b = atof(argv[4]);
    p_g = atof(argv[5]);
    rate_mbps = atof(argv[6]);
    dur_s = atof(argv[7]);
    seed = strtoull(argv[8], NULL, 16);
    fp = (argc >= 10 && strcmp(argv[9], "-") != 0) ? fopen(argv[9], "wb") : NULL;

    netlink_ch_init(&ch, 0, ms_to_ns_u64(50.0), seed);
    ch.pre_loss_p = p_bar;
    if (tau_b > 0.0)
        netlink_ch_set_ge(&ch, tau_b, p_b, p_g);

    wire_bytes = 1200.0;
    dt_ms = (wire_bytes * 8.0) / (rate_mbps * 1000.0);
    n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
    dropped = 0ULL;

    for (i = 0; i < n_pkts; ++i) {
        uint64_t now_ns;
        uint64_t deliv_ns;
        uint64_t q_ns;
        int rc;
        uint8_t bit;

        now_ns = ms_to_ns_u64((double)i * dt_ms);
        rc = netlink_step(&ch, now_ns, 0U, (size_t)wire_bytes, 0ULL, &deliv_ns, &q_ns);
        bit = (rc == NETLINK_PASS) ? 0U : 1U;
        if (rc != NETLINK_PASS)
            dropped++;
        if (fp)
            fwrite(&bit, 1, 1, fp);
    }
    if (fp)
        fclose(fp);

    printf("SYNTH n_pkts=%llu dropped=%llu loss=%.6f dt_ms=%.6f\n",
           (unsigned long long)n_pkts, (unsigned long long)dropped,
           (double)dropped / (double)(n_pkts ? n_pkts : 1ULL), dt_ms);
    netlink_ch_free(&ch);
    return 0;
}

static int run_fifo(char **argv)
{
    double cap;
    double max_q;
    double offered;
    double dur_s;
    struct netlink_ch ch;
    double wire_bytes;
    double dt_ms;
    uint64_t n_pkts;
    uint64_t ok_ss;
    uint64_t tot_ss;
    double q_sum_ss;
    double q_max;
    double warmup_ms;
    double ss_s;
    double goodput;
    double drop_rate;
    double q_avg;
    uint64_t i;

    cap = atof(argv[2]);
    max_q = atof(argv[3]);
    offered = atof(argv[4]);
    dur_s = atof(argv[5]);

    netlink_ch_init(&ch, 0, ms_to_ns_u64(25.0), 0x12345678ULL);
    netlink_ch_set_fifo(&ch, cap, ms_to_ns_u64(max_q));

    wire_bytes = 1250.0;
    dt_ms = (wire_bytes * 8.0) / (offered * 1000.0);
    n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
    ok_ss = 0ULL;
    tot_ss = 0ULL;
    q_sum_ss = 0.0;
    q_max = 0.0;
    warmup_ms = 2000.0;

    for (i = 0; i < n_pkts; ++i) {
        double t_ms;
        uint64_t deliv_ns;
        uint64_t q_ns;
        int rc;

        t_ms = (double)i * dt_ms;
        rc = netlink_step(&ch, ms_to_ns_u64(t_ms), 0U, (size_t)wire_bytes, 0ULL, &deliv_ns, &q_ns);
        if (t_ms >= warmup_ms) {
            tot_ss++;
            if (rc == NETLINK_PASS) {
                double q_ms;

                q_ms = (double)q_ns * 1e-6;
                ok_ss++;
                q_sum_ss += q_ms;
                if (q_ms > q_max)
                    q_max = q_ms;
            }
        }
    }

    ss_s = dur_s - warmup_ms / 1000.0;
    goodput = ((double)ok_ss * wire_bytes * 8.0) / (ss_s * 1e6);
    drop_rate = (double)(tot_ss - ok_ss) / (double)(tot_ss ? tot_ss : 1ULL);
    q_avg = ok_ss ? (q_sum_ss / (double)ok_ss) : 0.0;
    printf("FIFO offered=%.2f goodput=%.3f drop_rate=%.5f q_avg=%.3f q_max=%.3f q_drops=%llu\n",
           offered, goodput, drop_rate, q_avg, q_max, (unsigned long long)ch.q_drops);
    netlink_ch_free(&ch);
    return 0;
}

static int run_policer(char **argv)
{
    double cap;
    double burst_kb;
    double offered;
    double dur_s;
    struct netlink_ch ch;
    double wire_bytes;
    double dt_ms;
    uint64_t n_pkts;
    uint64_t first_drop_idx;
    int saw_drop;
    uint64_t ok_ss;
    uint64_t tot_ss;
    double q_max;
    double warmup_ms;
    double ss_s;
    double goodput;
    double drop_rate;
    uint64_t i;

    cap = atof(argv[2]);
    burst_kb = atof(argv[3]);
    offered = atof(argv[4]);
    dur_s = atof(argv[5]);

    netlink_ch_init(&ch, 0, ms_to_ns_u64(25.0), 0x12345678ULL);
    netlink_ch_set_policer(&ch, cap, burst_kb * 1024.0);

    wire_bytes = 1024.0;
    dt_ms = (wire_bytes * 8.0) / (offered * 1000.0);
    n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
    first_drop_idx = 0ULL;
    saw_drop = 0;
    ok_ss = 0ULL;
    tot_ss = 0ULL;
    q_max = 0.0;
    warmup_ms = 2000.0;

    for (i = 0; i < n_pkts; ++i) {
        double t_ms;
        uint64_t deliv_ns;
        uint64_t q_ns;
        int rc;

        t_ms = (double)i * dt_ms;
        rc = netlink_step(&ch, ms_to_ns_u64(t_ms), 0U, (size_t)wire_bytes, 0ULL, &deliv_ns, &q_ns);
        if (rc != NETLINK_PASS && !saw_drop) {
            saw_drop = 1;
            first_drop_idx = i;
        }
        if (rc == NETLINK_PASS && (double)q_ns * 1e-6 > q_max)
            q_max = (double)q_ns * 1e-6;
        if (t_ms >= warmup_ms) {
            tot_ss++;
            if (rc == NETLINK_PASS)
                ok_ss++;
        }
    }

    ss_s = dur_s - warmup_ms / 1000.0;
    goodput = ((double)ok_ss * wire_bytes * 8.0) / (ss_s * 1e6);
    drop_rate = (double)(tot_ss - ok_ss) / (double)(tot_ss ? tot_ss : 1ULL);
    printf("POLICER offered=%.2f goodput=%.3f drop_rate=%.5f q_max=%.6f first_drop_pkt=%llu\n",
           offered, goodput, drop_rate, q_max, (unsigned long long)first_drop_idx);
    netlink_ch_free(&ch);
    return 0;
}

static int run_mahimahi(char **argv)
{
    double max_q;
    double offered;
    double dur_s;
    size_t cap_opps;
    uint64_t *opps;
    size_t n_opps;
    double cur;
    struct netlink_ch ch;
    double wire_bytes;
    double dt_ms;
    uint64_t n_pkts;
    uint64_t sec_bytes[64];
    uint64_t i;
    int s;

    max_q = atof(argv[2]);
    offered = atof(argv[3]);
    dur_s = atof(argv[4]);

    cap_opps = 200000U;
    opps = (uint64_t *)malloc(cap_opps * sizeof(*opps));
    if (!opps)
        return 1;
    n_opps = 0U;
    cur = 0.0;
    while (cur < dur_s * 1000.0 && n_opps < cap_opps) {
        double mbps;
        double step_ms;

        if (cur < 10000.0)
            mbps = 20.0;
        else if (cur < 20000.0)
            mbps = 60.0;
        else
            mbps = 10.0;
        step_ms = (1500.0 * 8.0) / (mbps * 1000.0);
        opps[n_opps++] = ms_to_ns_u64(cur);
        cur += step_ms;
    }

    netlink_ch_init(&ch, 0, ms_to_ns_u64(20.0), 0x12345678ULL);
    netlink_ch_set_mahimahi(&ch, opps, n_opps, ms_to_ns_u64(dur_s * 1000.0), ms_to_ns_u64(max_q));

    wire_bytes = 1500.0;
    dt_ms = (wire_bytes * 8.0) / (offered * 1000.0);
    n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
    memset(sec_bytes, 0, sizeof(sec_bytes));

    for (i = 0; i < n_pkts; ++i) {
        double t_ms;
        uint64_t deliv_ns;
        uint64_t q_ns;

        t_ms = (double)i * dt_ms;
        if (netlink_step(&ch, ms_to_ns_u64(t_ms), 0U, (size_t)wire_bytes, 0ULL, &deliv_ns, &q_ns) == NETLINK_PASS) {
            int sec;

            sec = (int)(t_ms / 1000.0);
            if (sec >= 0 && sec < 64)
                sec_bytes[sec] += (uint64_t)wire_bytes;
        }
    }

    printf("MAHIMAHI");
    for (s = 0; s < (int)dur_s && s < 64; ++s)
        printf(" s%d=%.2f", s, (double)sec_bytes[s] * 8.0 / 1e6);
    printf("\n");
    free(opps);
    netlink_ch_free(&ch);
    return 0;
}

static int run_trace(int argc, char **argv)
{
    const char *csv_path;
    int hard_slot;
    double tau_b;
    double p_b;
    double p_g;
    double rate_mbps;
    double dur_s;
    const char *out_bin;
    int ack_mult;
    struct sim_trace tr;
    struct netlink_ch ch[2];
    FILE *fp;
    double wire_bytes;
    double dt_ms;
    uint64_t n_pkts;
    uint64_t dn_drop;
    uint64_t up_drop;
    uint64_t up_tx;
    uint64_t up_zero_cnt;
    uint64_t i;

    csv_path = argv[2];
    hard_slot = atoi(argv[3]);
    tau_b = atof(argv[4]);
    p_b = atof(argv[5]);
    p_g = atof(argv[6]);
    rate_mbps = atof(argv[7]);
    dur_s = atof(argv[8]);
    out_bin = (argc >= 10 && strcmp(argv[9], "-") != 0) ? argv[9] : NULL;
    ack_mult = (argc >= 11) ? atoi(argv[10]) : 1;

    if (sim_trace_load(&tr, csv_path) != 0) {
        fprintf(stderr, "Failed to load trace: %s\n", csv_path);
        return 2;
    }

    netlink_ch_init(&ch[0], 0, ms_to_ns_u64(90.0), NETLINK_DEFAULT_SEED);
    netlink_ch_init(&ch[1], 1, ms_to_ns_u64(90.0), NETLINK_DEFAULT_SEED);
    ch[0].hard_slot_legacy = hard_slot;
    ch[1].hard_slot_legacy = hard_slot;
    ch[0].enforce_flow_fifo = 1;
    ch[1].enforce_flow_fifo = 1;
    netlink_ch_set_trace(&ch[0], &tr);
    netlink_ch_set_trace(&ch[1], &tr);
    if (!hard_slot && tau_b > 0.0)
        netlink_ch_set_ge(&ch[0], tau_b, p_b, p_g);

    fp = out_bin ? fopen(out_bin, "wb") : NULL;
    wire_bytes = 1200.0;
    dt_ms = (wire_bytes * 8.0) / (rate_mbps * 1000.0);
    n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
    dn_drop = 0ULL;
    up_drop = 0ULL;
    up_tx = 0ULL;
    up_zero_cnt = 0ULL;

    for (i = 0; i < n_pkts; ++i) {
        double t_ms;
        uint64_t now_ns;
        uint64_t deliv_ns;
        uint64_t q_ns;
        int rc;
        uint8_t bit;

        t_ms = (double)i * dt_ms;
        now_ns = ms_to_ns_u64(t_ms);
        rc = netlink_step(&ch[0], now_ns, 0U, (size_t)wire_bytes, 0ULL, &deliv_ns, &q_ns);
        bit = (rc == NETLINK_PASS) ? 0U : 1U;
        if (rc != NETLINK_PASS)
            dn_drop++;
        if (fp)
            fwrite(&bit, 1, 1, fp);

        if ((i & 3ULL) == 0ULL) {
            int a;

            for (a = 0; a < ack_mult; ++a) {
                uint64_t t_ack_ns;
                uint64_t adeliv_ns;
                uint64_t aq_ns;
                int arc;

                t_ack_ns = ms_to_ns_u64(t_ms + 0.01 * (double)a);
                up_tx++;
                arc = netlink_step(&ch[1], t_ack_ns, 0U, 64U, 0ULL, &adeliv_ns, &aq_ns);
                if (arc != NETLINK_PASS) {
                    up_drop++;
                } else if (adeliv_ns - t_ack_ns <= 90000100ULL) {
                    up_zero_cnt++;
                }
            }
        }
    }

    if (fp)
        fclose(fp);
    printf("TRACE n_dn=%llu dn_drop=%llu dn_loss=%.5f n_up=%llu up_drop=%llu up_loss=%.5f "
           "dn_blk=%llu up_blk=%llu up_zero_extra=%llu dt_ms=%.6f\n",
           (unsigned long long)n_pkts, (unsigned long long)dn_drop,
           (double)dn_drop / (double)(n_pkts ? n_pkts : 1ULL),
           (unsigned long long)up_tx, (unsigned long long)up_drop,
           (double)up_drop / (double)(up_tx ? up_tx : 1ULL),
           (unsigned long long)ch[0].blk_drops,
           (unsigned long long)ch[1].blk_drops,
           (unsigned long long)up_zero_cnt, dt_ms);
    netlink_ch_free(&ch[0]);
    netlink_ch_free(&ch[1]);
    sim_trace_free(&tr);
    return 0;
}

static int cmp_double(const void *a, const void *b)
{
    double da;
    double db;

    da = *(const double *)a;
    db = *(const double *)b;
    if (da < db)
        return -1;
    if (da > db)
        return 1;
    return 0;
}

static int run_jitter(char **argv)
{
    enum netlink_jitter_mode mode;
    double param_ms;
    int preserve_order;
    uint64_t n_pkts;
    uint64_t seed;
    uint64_t base_prop_ns;
    struct netlink_ch ch;
    double *vals;
    double sum_ms;
    double min_ms;
    double max_ms;
    double p95_ms;
    uint64_t prev_deliv_ns;
    uint64_t ooo;
    uint64_t i;

    if (strcmp(argv[2], "uniform") == 0)
        mode = NETLINK_JITTER_UNIFORM;
    else if (strcmp(argv[2], "exp") == 0)
        mode = NETLINK_JITTER_EXP;
    else
        return 2;

    param_ms = atof(argv[3]);
    preserve_order = atoi(argv[4]);
    n_pkts = strtoull(argv[5], NULL, 10);
    seed = strtoull(argv[6], NULL, 16);
    if (n_pkts == 0ULL)
        return 2;

    vals = (double *)malloc((size_t)n_pkts * sizeof(*vals));
    if (!vals)
        return 1;

    base_prop_ns = ms_to_ns_u64(50.0);
    netlink_ch_init(&ch, 0, base_prop_ns, seed);
    netlink_ch_set_jitter(&ch, mode, ms_to_ns_u64(param_ms));
    ch.enforce_flow_fifo = preserve_order ? 1 : 0;

    sum_ms = 0.0;
    min_ms = 1e18;
    max_ms = 0.0;
    prev_deliv_ns = 0ULL;
    ooo = 0ULL;
    for (i = 0; i < n_pkts; ++i) {
        uint64_t now_ns;
        uint64_t deliv_ns;
        uint64_t q_ns;
        double extra_ms;

        now_ns = i * 1000000ULL;
        netlink_step(&ch, now_ns, 0U, 1200U, 0ULL, &deliv_ns, &q_ns);
        if (i > 0ULL && deliv_ns < prev_deliv_ns)
            ooo++;
        prev_deliv_ns = deliv_ns;
        extra_ms = (double)(deliv_ns - now_ns - base_prop_ns) * 1e-6;
        vals[i] = extra_ms;
        sum_ms += extra_ms;
        if (extra_ms < min_ms)
            min_ms = extra_ms;
        if (extra_ms > max_ms)
            max_ms = extra_ms;
    }

    qsort(vals, (size_t)n_pkts, sizeof(*vals), cmp_double);
    p95_ms = vals[(size_t)((n_pkts - 1ULL) * 95ULL / 100ULL)];
    printf("JITTER mean_ms=%.4f min_ms=%.4f max_ms=%.4f p95_ms=%.4f ooo=%llu fifo_clamped=%llu\n",
           sum_ms / (double)n_pkts, min_ms, max_ms, p95_ms,
           (unsigned long long)ooo, (unsigned long long)ch.fifo_clamped);
    free(vals);
    netlink_ch_free(&ch);
    return 0;
}

static int run_bwstep_drop52(void)
{
    struct netlink_ch ch;
    struct netlink_bw_seg segs[1];
    double wire_bytes;
    double dt_ms;
    double dur_s;
    double warmup_ms;
    uint64_t n_pkts;
    double first_drop_ms;
    int saw_drop;
    uint64_t ok_ss;
    double ss_mbps;
    uint64_t i;

    netlink_ch_init(&ch, 0, ms_to_ns_u64(25.0), 0x12345678ULL);
    netlink_ch_set_fifo(&ch, 100.0, 0ULL);
    ch.max_q_bytes = 500000ULL;
    segs[0].start_ns = 0ULL;
    segs[0].rate_bps = (uint64_t)(20.0 * 125000.0 + 0.5);
    netlink_ch_set_bw_schedule(&ch, segs, 1U, 0ULL);

    wire_bytes = 1250.0;
    dt_ms = (wire_bytes * 8.0) / (70.0 * 1000.0);
    dur_s = 2.0;
    warmup_ms = 500.0;
    n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
    first_drop_ms = -1.0;
    saw_drop = 0;
    ok_ss = 0ULL;

    for (i = 0; i < n_pkts; ++i) {
        double t_ms;
        uint64_t deliv_ns;
        uint64_t q_ns;
        int rc;

        t_ms = (double)i * dt_ms;
        rc = netlink_step(&ch, ms_to_ns_u64(t_ms), 0U, (size_t)wire_bytes, 0ULL, &deliv_ns, &q_ns);
        if (rc != NETLINK_PASS && !saw_drop) {
            saw_drop = 1;
            first_drop_ms = t_ms;
        }
        if (t_ms >= warmup_ms && rc == NETLINK_PASS)
            ok_ss++;
    }

    ss_mbps = ((double)ok_ss * wire_bytes * 8.0) / ((dur_s - warmup_ms / 1000.0) * 1e6);
    printf("BWSTEP first_drop_ms=%.3f ss_mbps=%.3f q_drops=%llu\n",
           first_drop_ms, ss_mbps, (unsigned long long)ch.q_drops);
    netlink_ch_free(&ch);
    return 0;
}

static int run_bwstep_step3(void)
{
    struct netlink_ch ch;
    struct netlink_bw_seg segs[3];
    double wire_bytes;
    double dt_ms;
    uint64_t n_pkts;
    uint64_t sec_bytes[64];
    uint64_t i;
    int s;

    netlink_ch_init(&ch, 0, ms_to_ns_u64(20.0), 0x12345678ULL);
    netlink_ch_set_fifo(&ch, 20.0, ms_to_ns_u64(50.0));
    segs[0].start_ns = 0ULL;
    segs[0].rate_bps = (uint64_t)(20.0 * 125000.0 + 0.5);
    segs[1].start_ns = ms_to_ns_u64(10000.0);
    segs[1].rate_bps = (uint64_t)(60.0 * 125000.0 + 0.5);
    segs[2].start_ns = ms_to_ns_u64(20000.0);
    segs[2].rate_bps = (uint64_t)(10.0 * 125000.0 + 0.5);
    netlink_ch_set_bw_schedule(&ch, segs, 3U, 0ULL);

    wire_bytes = 1500.0;
    dt_ms = (wire_bytes * 8.0) / (80.0 * 1000.0);
    n_pkts = (uint64_t)(30000.0 / dt_ms);
    memset(sec_bytes, 0, sizeof(sec_bytes));

    for (i = 0; i < n_pkts; ++i) {
        double t_ms;
        uint64_t deliv_ns;
        uint64_t q_ns;

        t_ms = (double)i * dt_ms;
        if (netlink_step(&ch, ms_to_ns_u64(t_ms), 0U, (size_t)wire_bytes, 0ULL, &deliv_ns, &q_ns) == NETLINK_PASS) {
            int sec;

            sec = (int)(t_ms / 1000.0);
            if (sec >= 0 && sec < 64)
                sec_bytes[sec] += (uint64_t)wire_bytes;
        }
    }

    printf("BWSTEP");
    for (s = 0; s < 30; ++s)
        printf(" s%d=%.2f", s, (double)sec_bytes[s] * 8.0 / 1e6);
    printf("\n");
    netlink_ch_free(&ch);
    return 0;
}

static int run_bwstep_periodic(void)
{
    struct netlink_ch ch;
    struct netlink_bw_seg seg1[1];
    struct netlink_bw_seg seg2[2];
    uint64_t deliv_ns;
    uint64_t q_ns;
    int rc1;
    int rc2;
    double ser1_ms;
    double ser2_ms;

    /* 1. 10 kbps (1250 B/s) with 1 ms period: 1460 B spans 1168 periods (>1024). */
    netlink_ch_init(&ch, 0, 0ULL, 0x12345678ULL);
    netlink_ch_set_fifo(&ch, 0.01, 0ULL);
    seg1[0].start_ns = 0ULL;
    seg1[0].rate_bps = 1250ULL;
    netlink_ch_set_bw_schedule(&ch, seg1, 1U, 1000000ULL);
    rc1 = netlink_step(&ch, 0ULL, 0U, 1460U, 0ULL, &deliv_ns, &q_ns);
    ser1_ms = (double)deliv_ns * 1e-6;
    netlink_ch_free(&ch);

    /* 2. 50% duty TDD (0:2500 B/s, 0.5ms:0 B/s, period 1ms): 1460 B finishes at 1167.5 ms. */
    netlink_ch_init(&ch, 0, 0ULL, 0x12345678ULL);
    netlink_ch_set_fifo(&ch, 0.02, 0ULL);
    seg2[0].start_ns = 0ULL;
    seg2[0].rate_bps = 2500ULL;
    seg2[1].start_ns = 500000ULL;
    seg2[1].rate_bps = 0ULL;
    netlink_ch_set_bw_schedule(&ch, seg2, 2U, 1000000ULL);
    rc2 = netlink_step(&ch, 0ULL, 0U, 1460U, 0ULL, &deliv_ns, &q_ns);
    ser2_ms = (double)deliv_ns * 1e-6;
    netlink_ch_free(&ch);

    printf("BWSTEP rc1=%d ser1_ms=%.3f rc2=%d ser2_ms=%.3f\n", rc1, ser1_ms, rc2, ser2_ms);
    return 0;
}

static int run_bwstep(char **argv)
{
    if (strcmp(argv[2], "drop52") == 0)
        return run_bwstep_drop52();
    if (strcmp(argv[2], "step3") == 0)
        return run_bwstep_step3();
    if (strcmp(argv[2], "periodic") == 0)
        return run_bwstep_periodic();
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: netsim_probe synth|fifo|policer|mahimahi|trace|jitter|bwstep ...\n");
        return 1;
    }
    if (strcmp(argv[1], "synth") == 0 && argc >= 9)
        return run_synth(argc, argv);
    if (strcmp(argv[1], "fifo") == 0 && argc >= 6)
        return run_fifo(argv);
    if (strcmp(argv[1], "policer") == 0 && argc >= 6)
        return run_policer(argv);
    if (strcmp(argv[1], "mahimahi") == 0 && argc >= 5)
        return run_mahimahi(argv);
    if (strcmp(argv[1], "trace") == 0 && argc >= 9)
        return run_trace(argc, argv);
    if (strcmp(argv[1], "jitter") == 0 && argc >= 7)
        return run_jitter(argv);
    if (strcmp(argv[1], "bwstep") == 0 && argc >= 3)
        return run_bwstep(argv);

    fprintf(stderr, "Invalid args\n");
    return 1;
}
