/*
 * netsim_probe.c — Direct C verification harness for netsim.h
 *
 * Subcommands:
 *   synth <p_bar> <tau_b_ms> <p_b> <p_g> <rate_mbps> <dur_s> <seed_hex> <out_bin>
 *     Sends CBR 1200B wire packets through netsim_transmit(), writing 1 byte per pkt (0=ok, 1=drop)
 *     plus summary stats to stdout.
 *   fifo <cap_mbps> <max_q_ms> <offered_mbps> <dur_s>
 *   policer <cap_mbps> <burst_kb> <offered_mbps> <dur_s>
 *   mahimahi <max_q_ms> <offered_mbps> <dur_s>
 *     Runs 3-step capacity schedule (20M -> 60M -> 10M over 30s) and prints per-second throughput.
 *   trace <csv_path> <hard_slot> <tau_b_ms> <p_b> <p_g> <rate_mbps> <dur_s> <out_bin> [ack_mult]
 *     Drives both dir=0 (data at rate_mbps) and dir=1 (ACKs at ack_mult * 500 pps) through trace,
 *     printing exact loss/delay stats and writing dir=0 drop bitmap to out_bin.
 */
#include "netsim.h"

static void attach_const_trace(struct netsim_link *nl, double p_dn, double p_up, double dur_ms)
{
    nl->n_slots = 2;
    nl->slots = (struct netsim_slot *)calloc(2, sizeof(*nl->slots));
    nl->slots[0].t_ms = 0.0;
    nl->slots[0].p_dn = p_dn;
    nl->slots[0].p_up = p_up;
    nl->slots[0].p_dn_u32 = netsim_prob_to_u32(p_dn);
    nl->slots[0].p_up_u32 = netsim_prob_to_u32(p_up);
    nl->slots[1] = nl->slots[0];
    nl->slots[1].t_ms = dur_ms;
    nl->trace_span_ms = dur_ms * 2.0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: netsim_probe synth|fifo|policer|mahimahi|trace ...\n");
        return 1;
    }

    if (strcmp(argv[1], "synth") == 0 && argc >= 9) {
        double p_bar = atof(argv[2]);
        double tau_b = atof(argv[3]);
        double p_b = atof(argv[4]);
        double p_g = atof(argv[5]);
        double rate_mbps = atof(argv[6]);
        double dur_s = atof(argv[7]);
        uint64_t seed = strtoull(argv[8], NULL, 16);
        const char *out_path = argv[9 - 0]; /* optional if argc >= 10 */
        FILE *fp = (argc >= 10 && strcmp(argv[9], "-") != 0) ? fopen(argv[9], "wb") : NULL;
        (void)out_path;

        struct netsim_link nl;
        netsim_init(&nl, 100.0, seed);
        attach_const_trace(&nl, p_bar, 0.0, dur_s * 1000.0 + 1000.0);
        if (tau_b > 0.0)
            netsim_set_ge(&nl, 0, tau_b, p_b, p_g);

        double wire_bytes = 1200.0;
        double dt_ms = (wire_bytes * 8.0) / (rate_mbps * 1000.0);
        uint64_t n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
        uint64_t dropped = 0;

        for (uint64_t i = 0; i < n_pkts; ++i) {
            double t_ms = (double)i * dt_ms;
            double deliv = 0.0, q = 0.0;
            int reason = 0;
            int ok = netsim_transmit(&nl, 0, t_ms, wire_bytes, &deliv, &q, &reason);
            uint8_t bit = ok ? 0 : 1;
            if (!ok) dropped++;
            if (fp) fwrite(&bit, 1, 1, fp);
        }
        if (fp) fclose(fp);
        printf("SYNTH n_pkts=%llu dropped=%llu loss=%.6f dt_ms=%.6f\n",
               (unsigned long long)n_pkts, (unsigned long long)dropped,
               (double)dropped / (double)(n_pkts ? n_pkts : 1), dt_ms);
        netsim_free(&nl);
        return 0;
    }

    if (strcmp(argv[1], "fifo") == 0 && argc >= 6) {
        double cap = atof(argv[2]);
        double max_q = atof(argv[3]);
        double offered = atof(argv[4]);
        double dur_s = atof(argv[5]);

        struct netsim_link nl;
        netsim_init(&nl, 50.0, 0x12345678ULL);
        netsim_set_fifo(&nl, 0, cap, max_q);

        double wire_bytes = 1250.0;
        double dt_ms = (wire_bytes * 8.0) / (offered * 1000.0);
        uint64_t n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
        uint64_t ok_ss = 0, tot_ss = 0;
        double q_sum_ss = 0.0, q_max = 0.0;
        double warmup_ms = 2000.0;

        for (uint64_t i = 0; i < n_pkts; ++i) {
            double t_ms = (double)i * dt_ms;
            double deliv = 0.0, q = 0.0;
            int reason = 0;
            int ok = netsim_transmit(&nl, 0, t_ms, wire_bytes, &deliv, &q, &reason);
            if (t_ms >= warmup_ms) {
                tot_ss++;
                if (ok) {
                    ok_ss++;
                    q_sum_ss += q;
                    if (q > q_max) q_max = q;
                }
            }
        }
        double ss_s = dur_s - warmup_ms / 1000.0;
        double goodput = ((double)ok_ss * wire_bytes * 8.0) / (ss_s * 1e6);
        double drop_rate = (double)(tot_ss - ok_ss) / (double)(tot_ss ? tot_ss : 1);
        double q_avg = ok_ss ? (q_sum_ss / (double)ok_ss) : 0.0;
        printf("FIFO offered=%.2f goodput=%.3f drop_rate=%.5f q_avg=%.3f q_max=%.3f q_drops=%llu\n",
               offered, goodput, drop_rate, q_avg, q_max, (unsigned long long)nl.ch[0].q_drops);
        netsim_free(&nl);
        return 0;
    }

    if (strcmp(argv[1], "policer") == 0 && argc >= 6) {
        double cap = atof(argv[2]);
        double burst_kb = atof(argv[3]);
        double offered = atof(argv[4]);
        double dur_s = atof(argv[5]);

        struct netsim_link nl;
        netsim_init(&nl, 50.0, 0x12345678ULL);
        netsim_set_policer(&nl, 0, cap, burst_kb);

        double wire_bytes = 1024.0;
        double dt_ms = (wire_bytes * 8.0) / (offered * 1000.0);
        uint64_t n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
        uint64_t first_drop_idx = 0;
        int saw_drop = 0;
        uint64_t ok_ss = 0, tot_ss = 0;
        double q_max = 0.0;
        double warmup_ms = 2000.0;

        for (uint64_t i = 0; i < n_pkts; ++i) {
            double t_ms = (double)i * dt_ms;
            double deliv = 0.0, q = 0.0;
            int reason = 0;
            int ok = netsim_transmit(&nl, 0, t_ms, wire_bytes, &deliv, &q, &reason);
            if (!ok && !saw_drop) {
                saw_drop = 1;
                first_drop_idx = i;
            }
            if (ok && q > q_max) q_max = q;
            if (t_ms >= warmup_ms) {
                tot_ss++;
                if (ok) ok_ss++;
            }
        }
        double ss_s = dur_s - warmup_ms / 1000.0;
        double goodput = ((double)ok_ss * wire_bytes * 8.0) / (ss_s * 1e6);
        double drop_rate = (double)(tot_ss - ok_ss) / (double)(tot_ss ? tot_ss : 1);
        printf("POLICER offered=%.2f goodput=%.3f drop_rate=%.5f q_max=%.6f first_drop_pkt=%llu\n",
               offered, goodput, drop_rate, q_max, (unsigned long long)first_drop_idx);
        netsim_free(&nl);
        return 0;
    }

    if (strcmp(argv[1], "mahimahi") == 0 && argc >= 5) {
        double max_q = atof(argv[2]);
        double offered = atof(argv[3]);
        double dur_s = atof(argv[4]);

        /* Build 3-step Mahimahi opportunity schedule: 0-10s=20M, 10-20s=60M, 20-30s=10M (1500B MTU) */
        size_t cap_opps = 200000;
        double *opps = (double *)malloc(cap_opps * sizeof(double));
        size_t n_opps = 0;
        double cur = 0.0;
        while (cur < dur_s * 1000.0 && n_opps < cap_opps) {
            double mbps = (cur < 10000.0) ? 20.0 : ((cur < 20000.0) ? 60.0 : 10.0);
            double step_ms = (1500.0 * 8.0) / (mbps * 1000.0);
            opps[n_opps++] = cur;
            cur += step_ms;
        }

        struct netsim_link nl;
        netsim_init(&nl, 40.0, 0x12345678ULL);
        netsim_set_mahimahi(&nl, 0, opps, n_opps, dur_s * 1000.0, max_q);

        double wire_bytes = 1500.0;
        double dt_ms = (wire_bytes * 8.0) / (offered * 1000.0);
        uint64_t n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);
        uint64_t sec_bytes[64];
        memset(sec_bytes, 0, sizeof(sec_bytes));

        for (uint64_t i = 0; i < n_pkts; ++i) {
            double t_ms = (double)i * dt_ms;
            double deliv = 0.0, q = 0.0;
            int reason = 0;
            if (netsim_transmit(&nl, 0, t_ms, wire_bytes, &deliv, &q, &reason)) {
                int sec = (int)(t_ms / 1000.0);
                if (sec >= 0 && sec < 64) sec_bytes[sec] += (uint64_t)wire_bytes;
            }
        }
        printf("MAHIMAHI");
        for (int s = 0; s < (int)dur_s && s < 64; ++s) {
            printf(" s%d=%.2f", s, (double)sec_bytes[s] * 8.0 / 1e6);
        }
        printf("\n");
        free(opps);
        netsim_free(&nl);
        return 0;
    }

    if (strcmp(argv[1], "trace") == 0 && argc >= 9) {
        const char *csv_path = argv[2];
        int hard_slot = atoi(argv[3]);
        double tau_b = atof(argv[4]);
        double p_b = atof(argv[5]);
        double p_g = atof(argv[6]);
        double rate_mbps = atof(argv[7]);
        double dur_s = atof(argv[8]);
        const char *out_bin = (argc >= 10 && strcmp(argv[9], "-") != 0) ? argv[9] : NULL;
        int ack_mult = (argc >= 11) ? atoi(argv[10]) : 1;

        struct netsim_link nl;
        netsim_init(&nl, 180.0, 0x9E3779B97F4A7C15ULL);
        nl.hard_slot_legacy = hard_slot;
        if (netsim_load_trace(&nl, csv_path) != 0) {
            fprintf(stderr, "Failed to load trace: %s\n", csv_path);
            return 2;
        }
        if (!hard_slot && tau_b > 0.0)
            netsim_set_ge(&nl, 0, tau_b, p_b, p_g);

        FILE *fp = out_bin ? fopen(out_bin, "wb") : NULL;
        double wire_bytes = 1200.0;
        double dt_ms = (wire_bytes * 8.0) / (rate_mbps * 1000.0);
        uint64_t n_pkts = (uint64_t)((dur_s * 1000.0) / dt_ms);

        uint64_t dn_drop = 0, up_drop = 0, up_tx = 0;
        double up_delay_min = 1e9, dn_delay_min = 1e9;
        uint64_t up_zero_cnt = 0;

        for (uint64_t i = 0; i < n_pkts; ++i) {
            double t_ms = (double)i * dt_ms;
            double deliv = 0.0, q = 0.0;
            int reason = 0;
            int ok = netsim_transmit(&nl, 0, t_ms, wire_bytes, &deliv, &q, &reason);
            uint8_t bit = ok ? 0 : 1;
            if (!ok) dn_drop++;
            else {
                double d = deliv - t_ms;
                if (d < dn_delay_min) dn_delay_min = d;
            }
            if (fp) fwrite(&bit, 1, 1, fp);

            /* Interleave reverse ACKs */
            if ((i % 4) == 0) {
                for (int a = 0; a < ack_mult; ++a) {
                    double t_ack = t_ms + 0.01 * a;
                    double adeliv = 0.0, aq = 0.0;
                    int ar = 0;
                    up_tx++;
                    int aok = netsim_transmit(&nl, 1, t_ack, 64.0, &adeliv, &aq, &ar);
                    if (!aok) up_drop++;
                    else {
                        double ad = adeliv - t_ack;
                        if (ad < up_delay_min) up_delay_min = ad;
                        if (ad <= 90.0001) up_zero_cnt++;
                    }
                }
            }
        }
        if (fp) fclose(fp);
        printf("TRACE n_dn=%llu dn_drop=%llu dn_loss=%.5f n_up=%llu up_drop=%llu up_loss=%.5f "
               "dn_blk=%llu up_blk=%llu up_zero_extra=%llu dt_ms=%.6f\n",
               (unsigned long long)n_pkts, (unsigned long long)dn_drop,
               (double)dn_drop / (double)(n_pkts ? n_pkts : 1),
               (unsigned long long)up_tx, (unsigned long long)up_drop,
               (double)up_drop / (double)(up_tx ? up_tx : 1),
               (unsigned long long)nl.ch[0].blk_drops,
               (unsigned long long)nl.ch[1].blk_drops,
               (unsigned long long)up_zero_cnt, dt_ms);
        netsim_free(&nl);
        return 0;
    }

    fprintf(stderr, "Invalid args\n");
    return 1;
}
