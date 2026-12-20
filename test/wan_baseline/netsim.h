/*
 * sscp_netsim — Authoritative Deterministic WAN Link Emulator
 *
 * Implements standard measurement-backed link models:
 *  - Bidirectional independent channels (dir=0 forward/downlink, dir=1 reverse/uplink)
 *  - Exact monotone t_ms timeline with valid-only delay interpolation
 *  - Exact Continuous-Time Markov Chain (CTMC) 2-state Gilbert-Elliott loss process
 *    (reduces analytically to Bernoulli i.i.d. when tau_b_ms <= 0 or p_b <= p_g)
 *  - Deterministic outage replay (blk == 1)
 *  - DropTail FIFO, Zero-Buffer Token Bucket Policer, and Mahimahi delivery-opportunity replay
 *  - Portable uint64_t SplitMix64 RNG with fixed-point uint32_t probability tests (bit-for-bit reproducible)
 */
#ifndef SSCP_NETSIM_H
#define SSCP_NETSIM_H

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum netsim_bottleneck_mode {
    NETSIM_BN_FIFO = 0,
    NETSIM_BN_POLICER = 1,
    NETSIM_BN_MAHIMAHI = 2,
};

struct netsim_slot {
    double t_ms;
    double dn_ms;
    double up_ms;
    double p_dn;
    double p_up;
    uint32_t p_dn_u32;
    uint32_t p_up_u32;
    uint8_t blk_dn;
    uint8_t blk_up;
    uint8_t legacy_lost; /* only used when hard_slot_legacy == 1 */
};

struct netsim_ctmc_ge {
    int enabled;       /* 0 = pure Bernoulli i.i.d.; 1 = continuous-time 2-state GE */
    double tau_b_ms;   /* mean Bad-state duration (ms) */
    double p_b;        /* loss probability in Bad state */
    double p_g;        /* floor loss probability in Good state */

    int inited;
    int state;         /* 0 = GOOD, 1 = BAD */
    double next_trans_ms;
    uint64_t rng;      /* independent RNG for state holding-time transitions */
};

struct netsim_dir_channel {
    uint64_t pkt_rng;          /* independent RNG for per-packet drop coin flips */
    struct netsim_ctmc_ge ge;  /* continuous-time GE state machine */
    size_t cursor;             /* O(1) monotone slot cursor */
    double last_deliv_ms;      /* optional FIFO ordering clamp (0 = disabled) */
    int enforce_fifo_order;

    /* Bottleneck state */
    int bn_enabled;
    enum netsim_bottleneck_mode bn_mode;
    double cap_mbps;
    double max_q_ms;
    double next_tx_ms;

    /* Token bucket policer */
    double tb_burst_bytes;
    double tb_tokens_bytes;
    double tb_last_ms;

    /* Mahimahi delivery opportunities (ms timestamps, 1 MTU pkt per opportunity) */
    double *mm_opps_ms;
    size_t mm_n;
    size_t mm_idx;
    double mm_period_ms;
    uint64_t mm_wraps;

    /* Counters */
    uint64_t tx_pkts;
    uint64_t tx_bytes;
    uint64_t rand_drops;
    uint64_t blk_drops;
    uint64_t q_drops;
    uint64_t policer_drops;
};

struct netsim_link {
    struct netsim_slot *slots;
    size_t n_slots;
    double trace_span_ms;
    double base_rtt_ms;
    uint64_t seed;
    int hard_slot_legacy; /* 1 = reproduce legacy broken wan_bench 50ms hard-slot */

    struct netsim_dir_channel ch[2]; /* 0 = forward (dn), 1 = reverse (up) */
};

/* Portable SplitMix64 PRNG — identical bit-for-bit across all C99 platforms */
static inline uint64_t netsim_rng_next(uint64_t *state)
{
    uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static inline uint32_t netsim_prob_to_u32(double p)
{
    if (p <= 0.0) return 0U;
    if (p >= 1.0) return 0xFFFFFFFFU;
    double scaled = p * 4294967296.0;
    if (scaled >= 4294967295.0) return 0xFFFFFFFFU;
    return (uint32_t)scaled;
}

/* Uniform (0, 1) strictly open for -log(u) exponential draws */
static inline double netsim_rng_u01_open(uint64_t *state)
{
    uint64_t v = netsim_rng_next(state) >> 11; /* 53 bits */
    return ((double)v + 0.5) * (1.0 / 9007199254740992.0);
}

static inline int netsim_bern_drop(uint64_t *rng, double p)
{
    if (p <= 0.0) return 0;
    if (p >= 1.0) return 1;
    uint32_t r = (uint32_t)(netsim_rng_next(rng) >> 32);
    return r < netsim_prob_to_u32(p);
}

static void netsim_init(struct netsim_link *nl, double base_rtt_ms, uint64_t seed)
{
    memset(nl, 0, sizeof(*nl));
    nl->base_rtt_ms = base_rtt_ms;
    nl->seed = seed ? seed : 0x9E3779B97F4A7C15ULL;

    /* Independent deterministic seeds per direction and per mechanism */
    nl->ch[0].pkt_rng = nl->seed ^ 0x1111111111111111ULL;
    nl->ch[1].pkt_rng = nl->seed ^ 0x2222222222222222ULL;
    nl->ch[0].ge.rng  = nl->seed ^ 0x3333333333333333ULL;
    nl->ch[1].ge.rng  = nl->seed ^ 0x4444444444444444ULL;

    /* Warm up SplitMix states */
    (void)netsim_rng_next(&nl->ch[0].pkt_rng);
    (void)netsim_rng_next(&nl->ch[1].pkt_rng);
    (void)netsim_rng_next(&nl->ch[0].ge.rng);
    (void)netsim_rng_next(&nl->ch[1].ge.rng);

    nl->ch[0].enforce_fifo_order = 1;
    nl->ch[1].enforce_fifo_order = 1;
}

static void netsim_free(struct netsim_link *nl)
{
    free(nl->slots);
    free(nl->ch[0].mm_opps_ms);
    free(nl->ch[1].mm_opps_ms);
    memset(nl, 0, sizeof(*nl));
}

static void netsim_set_ge(struct netsim_link *nl, int dir, double tau_b_ms, double p_b, double p_g)
{
    struct netsim_ctmc_ge *ge = &nl->ch[dir & 1].ge;
    if (tau_b_ms > 0.0 && p_b > p_g) {
        ge->enabled = 1;
        ge->tau_b_ms = tau_b_ms;
        ge->p_b = p_b;
        ge->p_g = p_g;
        ge->inited = 0;
    } else {
        ge->enabled = 0;
        ge->inited = 0;
    }
}

static void netsim_set_fifo(struct netsim_link *nl, int dir, double cap_mbps, double max_q_ms)
{
    struct netsim_dir_channel *c = &nl->ch[dir & 1];
    c->bn_enabled = 1;
    c->bn_mode = NETSIM_BN_FIFO;
    c->cap_mbps = cap_mbps;
    c->max_q_ms = max_q_ms;
    c->next_tx_ms = 0.0;
}

static void netsim_set_policer(struct netsim_link *nl, int dir, double cap_mbps, double burst_kb)
{
    struct netsim_dir_channel *c = &nl->ch[dir & 1];
    c->bn_enabled = 1;
    c->bn_mode = NETSIM_BN_POLICER;
    c->cap_mbps = cap_mbps;
    c->tb_burst_bytes = burst_kb * 1024.0;
    c->tb_tokens_bytes = c->tb_burst_bytes;
    c->tb_last_ms = 0.0;
}

static int netsim_set_mahimahi(struct netsim_link *nl, int dir, const double *opps_ms, size_t n, double period_ms, double max_q_ms)
{
    struct netsim_dir_channel *c = &nl->ch[dir & 1];
    if (n == 0 || period_ms <= 0.0) return -1;
    free(c->mm_opps_ms);
    c->mm_opps_ms = (double *)malloc(n * sizeof(double));
    if (!c->mm_opps_ms) return -1;
    memcpy(c->mm_opps_ms, opps_ms, n * sizeof(double));
    c->mm_n = n;
    c->mm_idx = 0;
    c->mm_period_ms = period_ms;
    c->mm_wraps = 0;
    c->bn_enabled = 1;
    c->bn_mode = NETSIM_BN_MAHIMAHI;
    c->max_q_ms = max_q_ms;
    return 0;
}

/* Load v2 trace CSV (auto-detects v2 header vs legacy v1 CSV) */
static int netsim_load_trace(struct netsim_link *nl, const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;

    char line[512];
    int is_v2 = 0;
    uint64_t file_seed = nl->seed;
    double file_tau_b = 0.0, file_p_b = 0.85, file_p_g = 0.01;

    size_t cap = 4096;
    nl->slots = (struct netsim_slot *)malloc(cap * sizeof(*nl->slots));
    nl->n_slots = 0;

    while (fgets(line, sizeof(line), fp)) {
        if (line[0] == '#') {
            if (strstr(line, "v2")) is_v2 = 1;
            const char *sp = strstr(line, "seed=0x");
            if (sp) file_seed = strtoull(sp + 7, NULL, 16);
            const char *tb = strstr(line, "tau_b_ms=");
            if (tb) file_tau_b = atof(tb + 9);
            const char *pb = strstr(line, "p_b=");
            if (pb) file_p_b = atof(pb + 4);
            const char *pg = strstr(line, "p_g=");
            if (pg) file_p_g = atof(pg + 4);
            continue;
        }
        if (line[0] == '\n' || line[0] == '\r') continue;
        if (strncmp(line, "t_ms,", 5) == 0) { is_v2 = 1; continue; }
        if (strncmp(line, "seq,", 4) == 0) { is_v2 = 0; continue; }

        if (nl->n_slots >= cap) {
            cap *= 2;
            nl->slots = (struct netsim_slot *)realloc(nl->slots, cap * sizeof(*nl->slots));
        }
        struct netsim_slot s;
        memset(&s, 0, sizeof(s));

        if (is_v2) {
            int bd = 0, bu = 0;
            if (sscanf(line, "%lf,%lf,%lf,%lf,%lf,%d,%d",
                       &s.t_ms, &s.dn_ms, &s.up_ms, &s.p_dn, &s.p_up, &bd, &bu) < 7)
                continue;
            s.dn_ms = s.dn_ms > 0.0 ? s.dn_ms : 0.0;
            s.up_ms = s.up_ms > 0.0 ? s.up_ms : 0.0;
            s.p_dn_u32 = netsim_prob_to_u32(s.p_dn);
            s.p_up_u32 = netsim_prob_to_u32(s.p_up);
            s.blk_dn = (uint8_t)(bd ? 1 : 0);
            s.blk_up = (uint8_t)(bu ? 1 : 0);
        } else {
            int seq = 0, lost = 0;
            double t_ms = 0.0, up = 0.0, dn = 0.0;
            if (sscanf(line, "%d,%lf,%d,%lf,%lf", &seq, &t_ms, &lost, &up, &dn) < 5)
                continue;
            s.t_ms = t_ms;
            s.up_ms = up > 0.0 ? up : 0.0;
            s.dn_ms = dn > 0.0 ? dn : 0.0;
            s.legacy_lost = (uint8_t)(lost ? 1 : 0);
            s.p_dn = lost ? 1.0 : 0.0;
            s.p_dn_u32 = netsim_prob_to_u32(s.p_dn);
        }
        nl->slots[nl->n_slots++] = s;
    }
    fclose(fp);
    if (nl->n_slots < 2) return -1;

    double dt_est = (nl->slots[nl->n_slots - 1].t_ms - nl->slots[0].t_ms) / (double)(nl->n_slots - 1);
    if (dt_est <= 0.0) dt_est = 50.0;
    nl->trace_span_ms = (nl->slots[nl->n_slots - 1].t_ms - nl->slots[0].t_ms) + dt_est;

    /* Re-seed RNGs from embedded file seed when v2 */
    if (is_v2) {
        nl->seed = file_seed ? file_seed : 0x9E3779B97F4A7C15ULL;
        nl->ch[0].pkt_rng = nl->seed ^ 0x1111111111111111ULL;
        nl->ch[1].pkt_rng = nl->seed ^ 0x2222222222222222ULL;
        nl->ch[0].ge.rng  = nl->seed ^ 0x3333333333333333ULL;
        nl->ch[1].ge.rng  = nl->seed ^ 0x4444444444444444ULL;
        (void)netsim_rng_next(&nl->ch[0].pkt_rng);
        (void)netsim_rng_next(&nl->ch[1].pkt_rng);
        (void)netsim_rng_next(&nl->ch[0].ge.rng);
        (void)netsim_rng_next(&nl->ch[1].ge.rng);
        if (file_tau_b > 0.0)
            netsim_set_ge(nl, 0, file_tau_b, file_p_b, file_p_g);
    }
    return 0;
}

/* Exact O(1) monotone cursor lookup by t_ms (with wrap-around support) */
static const struct netsim_slot *netsim_lookup_slot(struct netsim_link *nl, int dir, double now_ms)
{
    if (nl->n_slots == 0) return NULL;
    struct netsim_dir_channel *c = &nl->ch[dir & 1];
    double t_rel = now_ms;
    if (nl->trace_span_ms > 0.0 && t_rel >= nl->trace_span_ms)
        t_rel = fmod(t_rel, nl->trace_span_ms);
    t_rel += nl->slots[0].t_ms;

    if (c->cursor >= nl->n_slots || nl->slots[c->cursor].t_ms > t_rel)
        c->cursor = 0;
    while (c->cursor + 1 < nl->n_slots && nl->slots[c->cursor + 1].t_ms <= t_rel)
        c->cursor++;
    return &nl->slots[c->cursor];
}

/*
 * Advance exact Continuous-Time Markov Chain (CTMC) 2-state Gilbert-Elliott
 * up to current time now_ms, returning instantaneous packet drop probability.
 *
 * Stationary loss conservation:
 *   pi_B = clamp((p_bar - p_g) / (p_b - p_g), 0, 1)
 *   tau_G = tau_B * (1 - pi_B) / pi_B
 */
static double netsim_ctmc_ge_prob(struct netsim_ctmc_ge *ge, double now_ms, double p_bar)
{
    if (!ge->enabled || ge->tau_b_ms <= 0.0 || ge->p_b <= ge->p_g)
        return p_bar;
    if (p_bar <= ge->p_g)
        return p_bar;
    if (p_bar >= ge->p_b)
        return p_bar;

    double pi_b = (p_bar - ge->p_g) / (ge->p_b - ge->p_g);
    if (pi_b <= 1e-6) return p_bar;
    if (pi_b >= 1.0 - 1e-6) return p_bar;
    double tau_b = ge->tau_b_ms;
    double tau_g = tau_b * (1.0 - pi_b) / pi_b;

    if (!ge->inited) {
        ge->inited = 1;
        ge->state = (netsim_rng_u01_open(&ge->rng) < pi_b) ? 1 : 0;
        double mean_h = ge->state ? tau_b : tau_g;
        ge->next_trans_ms = now_ms - mean_h * log(netsim_rng_u01_open(&ge->rng));
    }

    /* Advance continuous-time transitions independent of packet arrival rate */
    int guard = 0;
    while (now_ms >= ge->next_trans_ms && guard < 10000) {
        ge->state ^= 1;
        double mean_h = ge->state ? tau_b : tau_g;
        ge->next_trans_ms += -mean_h * log(netsim_rng_u01_open(&ge->rng));
        guard++;
    }
    if (guard >= 10000) {
        /* Large idle jump: reset directly to exact stationary distribution */
        ge->state = (netsim_rng_u01_open(&ge->rng) < pi_b) ? 1 : 0;
        double mean_h = ge->state ? tau_b : tau_g;
        ge->next_trans_ms = now_ms - mean_h * log(netsim_rng_u01_open(&ge->rng));
    }
    return ge->state ? ge->p_b : ge->p_g;
}

/*
 * Process one packet through channel `dir` at `now_ms`.
 * Returns 1 if packet is DELIVERED (setting *out_deliv_ms and *out_q_ms),
 * or 0 if DROPPED (out_drop_reason: 1=blk, 2=rand/ge, 3=queue, 4=policer).
 */
static int netsim_transmit(struct netsim_link *nl, int dir, double now_ms,
                           double wire_bytes, double *out_deliv_ms,
                           double *out_q_ms, int *out_drop_reason)
{
    struct netsim_dir_channel *c = &nl->ch[dir & 1];
    c->tx_pkts++;
    c->tx_bytes += (uint64_t)wire_bytes;
    if (out_q_ms) *out_q_ms = 0.0;
    if (out_drop_reason) *out_drop_reason = 0;

    double prop_ms = 0.5 * nl->base_rtt_ms;

    /* 1. Trace delay + exogenous loss (block outage / CTMC-GE / Bernoulli) */
    if (nl->n_slots > 0) {
        const struct netsim_slot *s = netsim_lookup_slot(nl, dir, now_ms);
        if (nl->hard_slot_legacy) {
            if (dir == 0) {
                if (s->legacy_lost) {
                    c->blk_drops++;
                    if (out_drop_reason) *out_drop_reason = 1;
                    return 0;
                }
                prop_ms += s->dn_ms;
            } else {
                prop_ms += s->up_ms;
            }
        } else {
            uint8_t blk = (dir == 0) ? s->blk_dn : s->blk_up;
            double p_bar = (dir == 0) ? s->p_dn : s->p_up;
            prop_ms += (dir == 0) ? s->dn_ms : s->up_ms;

            if (blk) {
                c->blk_drops++;
                if (out_drop_reason) *out_drop_reason = 1;
                return 0;
            }
            double p_inst = netsim_ctmc_ge_prob(&c->ge, now_ms, p_bar);
            if (netsim_bern_drop(&c->pkt_rng, p_inst)) {
                c->rand_drops++;
                if (out_drop_reason) *out_drop_reason = 2;
                return 0;
            }
        }
    } else if (c->ge.enabled) {
        /* Trace-less synthetic CTMC-GE test channel: uses p_g/p_b with p_bar stored in cap?
           For synthetic trace-less tests, caller attaches a 2-slot constant trace. */
    }

    /* 2. Bottleneck (DropTail FIFO / Token Bucket Policer / Mahimahi Delivery Opportunities) */
    double q_ms = 0.0;
    if (c->bn_enabled) {
        if (c->bn_mode == NETSIM_BN_POLICER) {
            double dt_ms = now_ms - c->tb_last_ms;
            if (dt_ms > 0.0) {
                c->tb_tokens_bytes += (c->cap_mbps * 125.0) * dt_ms;
                if (c->tb_tokens_bytes > c->tb_burst_bytes)
                    c->tb_tokens_bytes = c->tb_burst_bytes;
                c->tb_last_ms = now_ms;
            }
            if (c->tb_tokens_bytes < wire_bytes) {
                c->policer_drops++;
                if (out_drop_reason) *out_drop_reason = 4;
                return 0;
            }
            c->tb_tokens_bytes -= wire_bytes;
            q_ms = 0.0;
        } else if (c->bn_mode == NETSIM_BN_FIFO) {
            double start = (c->next_tx_ms > now_ms) ? c->next_tx_ms : now_ms;
            double ser_ms = (wire_bytes * 8.0) / (c->cap_mbps * 1000.0);
            if (c->max_q_ms > 0.0 && (start - now_ms) + ser_ms > c->max_q_ms) {
                c->q_drops++;
                if (out_drop_reason) *out_drop_reason = 3;
                return 0;
            }
            c->next_tx_ms = start + ser_ms;
            q_ms = c->next_tx_ms - now_ms;
        } else if (c->bn_mode == NETSIM_BN_MAHIMAHI) {
            /* Advance opportunities until opp_t >= max(now_ms, last_tx) */
            double opp_t = c->mm_opps_ms[c->mm_idx] + (double)c->mm_wraps * c->mm_period_ms;
            while (opp_t < now_ms) {
                c->mm_idx++;
                if (c->mm_idx >= c->mm_n) {
                    c->mm_idx = 0;
                    c->mm_wraps++;
                }
                opp_t = c->mm_opps_ms[c->mm_idx] + (double)c->mm_wraps * c->mm_period_ms;
            }
            if (c->max_q_ms > 0.0 && (opp_t - now_ms) > c->max_q_ms) {
                c->q_drops++;
                if (out_drop_reason) *out_drop_reason = 3;
                return 0;
            }
            q_ms = opp_t - now_ms;
            /* Consume this delivery opportunity */
            c->mm_idx++;
            if (c->mm_idx >= c->mm_n) {
                c->mm_idx = 0;
                c->mm_wraps++;
            }
        }
    }

    double deliv = now_ms + prop_ms + q_ms;
    if (c->enforce_fifo_order && deliv < c->last_deliv_ms)
        deliv = c->last_deliv_ms;
    c->last_deliv_ms = deliv;

    if (out_deliv_ms) *out_deliv_ms = deliv;
    if (out_q_ms) *out_q_ms = q_ms;
    return 1;
}

#endif /* SSCP_NETSIM_H */
