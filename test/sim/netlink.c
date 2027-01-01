#include "netlink.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define NS_PER_SEC    1000000000ULL
#define NS_PER_MS     1000000.0
#define GE_STEP_GUARD 10000

static uint64_t splitmix64(uint64_t *state)
{
    uint64_t z;

    *state += 0x9E3779B97F4A7C15ULL;
    z = *state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static uint32_t prob_to_u32(double p)
{
    double scaled;

    if (p <= 0.0)
        return 0U;
    if (p >= 1.0)
        return 0xFFFFFFFFU;
    scaled = p * 4294967296.0;
    if (scaled >= 4294967295.0)
        return 0xFFFFFFFFU;
    return (uint32_t)scaled;
}

static double rng_u01_open(uint64_t *state)
{
    uint64_t v;

    v = splitmix64(state) >> 11;
    return ((double)v + 0.5) * (1.0 / 9007199254740992.0);
}

static int bern_drop(uint64_t *rng, double p)
{
    uint32_t r;

    if (p <= 0.0)
        return 0;
    if (p >= 1.0)
        return 1;
    r = (uint32_t)(splitmix64(rng) >> 32);
    return r < prob_to_u32(p);
}

static void ring_flush(struct netlink_ch *c, uint64_t now_ns)
{
    while (c->ring_count > 0U) {
        if (c->pkt_fin_ring[c->ring_head] > now_ns)
            break;
        c->ring_head++;
        if (c->ring_head == c->max_q_pkts)
            c->ring_head = 0U;
        c->ring_count--;
    }
}

static void ring_push(struct netlink_ch *c, uint64_t fin_ns)
{
    uint32_t tail;

    tail = c->ring_head + c->ring_count;
    if (tail >= c->max_q_pkts)
        tail -= c->max_q_pkts;
    c->pkt_fin_ring[tail] = fin_ns;
    c->ring_count++;
}

static uint64_t calc_ser_ns(uint64_t wire_bytes, uint64_t rate_bps)
{
    if (rate_bps == 0ULL || wire_bytes == 0ULL)
        return 0ULL;
    return (wire_bytes * NS_PER_SEC + (rate_bps >> 1)) / rate_bps;
}

static uint64_t work_bytes_of(uint64_t wait_ns, uint64_t rate_bps)
{
    uint64_t sec;
    uint64_t rem;

    sec = wait_ns / NS_PER_SEC;
    rem = wait_ns - sec * NS_PER_SEC;
    return sec * rate_bps + (rem * rate_bps) / NS_PER_SEC;
}

static uint64_t bw_seg_at(const struct netlink_ch *c, uint64_t t_ns, uint64_t *seg_end_ns)
{
    uint64_t base;
    uint64_t t_mod;
    size_t k;

    base = 0ULL;
    t_mod = t_ns;
    if (c->bw_period_ns > 0ULL) {
        uint64_t wraps;

        wraps = t_ns / c->bw_period_ns;
        base = wraps * c->bw_period_ns;
        t_mod = t_ns - base;
    }

    if (t_mod < c->bw_segs[0].start_ns) {
        *seg_end_ns = base + c->bw_segs[0].start_ns;
        return c->rate_bps;
    }
    k = 0U;
    while (k + 1U < c->bw_n && c->bw_segs[k + 1U].start_ns <= t_mod)
        k++;
    if (k + 1U < c->bw_n)
        *seg_end_ns = base + c->bw_segs[k + 1U].start_ns;
    else if (c->bw_period_ns > 0ULL)
        *seg_end_ns = base + c->bw_period_ns;
    else
        *seg_end_ns = UINT64_MAX;
    return c->bw_segs[k].rate_bps;
}

static double bw_period_cap(const struct netlink_ch *c)
{
    double cap;
    size_t k;
    uint64_t t0;

    if (c->bw_period_ns == 0ULL || c->bw_n == 0U)
        return 0.0;
    cap = 0.0;
    t0 = 0ULL;
    if (c->bw_segs[0].start_ns > 0ULL) {
        cap += (double)c->rate_bps * (double)c->bw_segs[0].start_ns * 1e-9;
        t0 = c->bw_segs[0].start_ns;
    }
    for (k = 0U; k < c->bw_n; ++k) {
        uint64_t end;

        end = (k + 1U < c->bw_n) ? c->bw_segs[k + 1U].start_ns : c->bw_period_ns;
        if (end > t0) {
            cap += (double)c->bw_segs[k].rate_bps * (double)(end - t0) * 1e-9;
            t0 = end;
        }
    }
    return cap;
}

static uint64_t bw_ser_ns(const struct netlink_ch *c, uint64_t start_ns, uint64_t wire_bytes)
{
    uint64_t t;
    double rem;
    size_t limit;
    size_t step;

    if (wire_bytes == 0ULL)
        return 0ULL;
    if (c->bw_n == 0U)
        return calc_ser_ns(wire_bytes, c->rate_bps);

    t = start_ns;
    rem = (double)wire_bytes;
    if (c->bw_period_ns > 0ULL) {
        double pcap;

        pcap = bw_period_cap(c);
        if (pcap <= 0.0)
            return UINT64_MAX;
        if (rem > pcap) {
            uint64_t full;

            full = (uint64_t)((rem - 1e-9) / pcap);
            if (full > (UINT64_MAX - t) / c->bw_period_ns)
                return UINT64_MAX;
            t += full * c->bw_period_ns;
            rem -= (double)full * pcap;
        }
    }

    limit = (c->bw_n + 2U) * 3U;
    for (step = 0U; step < limit && rem > 1e-9; ++step) {
        uint64_t seg_end;
        uint64_t r;
        uint64_t avail_ns;
        double cap;

        r = bw_seg_at(c, t, &seg_end);
        if (seg_end == UINT64_MAX) {
            if (r == 0ULL)
                return UINT64_MAX;
            t += (uint64_t)(rem * 1e9 / (double)r + 0.5);
            return t - start_ns;
        }
        avail_ns = seg_end - t;
        cap = (double)r * (double)avail_ns * 1e-9;
        if (r > 0ULL && rem <= cap + 1e-12) {
            t += (uint64_t)(rem * 1e9 / (double)r + 0.5);
            return t - start_ns;
        }
        rem -= cap;
        t = seg_end;
    }
    return rem > 1e-9 ? UINT64_MAX : (t - start_ns);
}

static uint64_t bw_bytes_between(const struct netlink_ch *c, uint64_t t0_ns, uint64_t t1_ns)
{
    uint64_t t;
    double sum;
    size_t limit;
    size_t step;

    if (t1_ns <= t0_ns)
        return 0ULL;
    if (c->bw_n == 0U)
        return work_bytes_of(t1_ns - t0_ns, c->rate_bps);

    t = t0_ns;
    sum = 0.0;
    if (c->bw_period_ns > 0ULL) {
        uint64_t full;

        full = (t1_ns - t0_ns) / c->bw_period_ns;
        if (full > 0ULL) {
            sum += (double)full * bw_period_cap(c);
            t += full * c->bw_period_ns;
        }
    }

    limit = (c->bw_n + 2U) * 2U;
    for (step = 0U; step < limit && t < t1_ns; ++step) {
        uint64_t seg_end;
        uint64_t r;
        uint64_t end;

        r = bw_seg_at(c, t, &seg_end);
        end = (seg_end < t1_ns) ? seg_end : t1_ns;
        sum += (double)r * (double)(end - t) * 1e-9;
        t = end;
    }
    return (uint64_t)(sum + 0.5);
}

static double ctmc_ge_prob(struct netlink_ge *ge, uint64_t now_ns, double p_bar)
{
    double now;
    double pi_b;
    double tau_b;
    double tau_g;
    double mean_h;
    int guard;

    if (!ge->enabled || ge->tau_b_ns <= 0.0 || ge->p_b <= ge->p_g)
        return p_bar;
    if (p_bar <= ge->p_g || p_bar >= ge->p_b)
        return p_bar;

    pi_b = (p_bar - ge->p_g) / (ge->p_b - ge->p_g);
    if (pi_b <= 1e-6 || pi_b >= 1.0 - 1e-6)
        return p_bar;

    now = (double)now_ns;
    tau_b = ge->tau_b_ns;
    tau_g = tau_b * (1.0 - pi_b) / pi_b;

    if (!ge->inited) {
        ge->inited = 1;
        ge->state = (rng_u01_open(&ge->rng) < pi_b) ? 1 : 0;
        mean_h = ge->state ? tau_b : tau_g;
        ge->next_trans_ns = now - mean_h * log(rng_u01_open(&ge->rng));
    }

    guard = 0;
    while (now >= ge->next_trans_ns && guard < GE_STEP_GUARD) {
        ge->state ^= 1;
        mean_h = ge->state ? tau_b : tau_g;
        ge->next_trans_ns += -mean_h * log(rng_u01_open(&ge->rng));
        guard++;
    }
    if (guard >= GE_STEP_GUARD) {
        ge->state = (rng_u01_open(&ge->rng) < pi_b) ? 1 : 0;
        mean_h = ge->state ? tau_b : tau_g;
        ge->next_trans_ns = now - mean_h * log(rng_u01_open(&ge->rng));
    }
    return ge->state ? ge->p_b : ge->p_g;
}

static int apply_fifo(struct netlink_ch *c, uint64_t now_ns, uint64_t wire_bytes,
                      uint64_t *out_fin_ns, uint64_t *out_q_ns)
{
    uint64_t start;
    uint64_t wait_ns;
    uint64_t ser_ns;
    uint64_t fin_ns;

    if (c->max_q_pkts > 0U) {
        ring_flush(c, now_ns);
        if (c->ring_count >= c->max_q_pkts) {
            c->q_drops++;
            return NETLINK_DROP_QUEUE;
        }
    }

    start = now_ns;
    if (c->next_tx_free_ns > start)
        start = c->next_tx_free_ns;
    wait_ns = start - now_ns;
    ser_ns = bw_ser_ns(c, start, wire_bytes);
    if (ser_ns == UINT64_MAX) {
        c->q_drops++;
        return NETLINK_DROP_QUEUE;
    }

    if (c->max_q_ns > 0ULL && wait_ns + ser_ns > c->max_q_ns) {
        c->q_drops++;
        return NETLINK_DROP_QUEUE;
    }
    if (c->max_q_bytes > 0ULL &&
        bw_bytes_between(c, now_ns, start) + wire_bytes > c->max_q_bytes) {
        c->q_drops++;
        return NETLINK_DROP_QUEUE;
    }

    fin_ns = start + ser_ns;
    if (c->rate_bps > 0ULL || c->bw_n > 0U)
        c->next_tx_free_ns = fin_ns;
    if (c->max_q_pkts > 0U)
        ring_push(c, fin_ns);

    *out_fin_ns = fin_ns;
    *out_q_ns = fin_ns - now_ns;
    return NETLINK_PASS;
}

static int apply_policer(struct netlink_ch *c, uint64_t now_ns, uint64_t wire_bytes,
                         uint64_t *out_fin_ns, uint64_t *out_q_ns)
{
    double dt_s;

    if (now_ns > c->tb_last_ns) {
        dt_s = (double)(now_ns - c->tb_last_ns) * 1e-9;
        c->tb_tokens_bytes += (double)c->rate_bps * dt_s;
        if (c->tb_tokens_bytes > c->tb_burst_bytes)
            c->tb_tokens_bytes = c->tb_burst_bytes;
        c->tb_last_ns = now_ns;
    }
    if (c->tb_tokens_bytes < (double)wire_bytes) {
        c->police_drops++;
        return NETLINK_DROP_POLICE;
    }
    c->tb_tokens_bytes -= (double)wire_bytes;
    *out_fin_ns = now_ns;
    *out_q_ns = 0ULL;
    return NETLINK_PASS;
}

static int apply_mahimahi(struct netlink_ch *c, uint64_t now_ns,
                          uint64_t *out_fin_ns, uint64_t *out_q_ns)
{
    uint64_t opp_ns;

    if (c->mm_n == 0U || c->mm_period_ns == 0ULL) {
        *out_fin_ns = now_ns;
        *out_q_ns = 0ULL;
        return NETLINK_PASS;
    }

    opp_ns = c->mm_opps_ns[c->mm_idx] + c->mm_wraps * c->mm_period_ns;
    while (opp_ns < now_ns) {
        c->mm_idx++;
        if (c->mm_idx >= c->mm_n) {
            c->mm_idx = 0U;
            c->mm_wraps++;
        }
        opp_ns = c->mm_opps_ns[c->mm_idx] + c->mm_wraps * c->mm_period_ns;
    }
    if (c->max_q_ns > 0ULL && (opp_ns - now_ns) > c->max_q_ns) {
        c->q_drops++;
        return NETLINK_DROP_QUEUE;
    }

    c->mm_idx++;
    if (c->mm_idx >= c->mm_n) {
        c->mm_idx = 0U;
        c->mm_wraps++;
    }
    *out_fin_ns = opp_ns;
    *out_q_ns = opp_ns - now_ns;
    return NETLINK_PASS;
}

static int clamp_flow_fifo(struct netlink_ch *c, uint32_t fid, uint64_t *deliv_ns)
{
    uint32_t new_cap;
    uint64_t *next;

    if (fid >= c->flow_cap) {
        new_cap = c->flow_cap ? c->flow_cap : 64U;
        while (new_cap <= fid)
            new_cap <<= 1;
        next = (uint64_t *)realloc(c->flow_last_deliv_ns, new_cap * sizeof(*next));
        if (!next)
            return -1;
        memset(next + c->flow_cap, 0, (new_cap - c->flow_cap) * sizeof(*next));
        c->flow_last_deliv_ns = next;
        c->flow_cap = new_cap;
    }

    if (*deliv_ns < c->flow_last_deliv_ns[fid]) {
        *deliv_ns = c->flow_last_deliv_ns[fid];
        c->fifo_clamped++;
    }
    c->flow_last_deliv_ns[fid] = *deliv_ns;
    return 0;
}

void netlink_ch_reseed(struct netlink_ch *c, uint64_t seed)
{
    uint64_t s;
    int d;

    s = seed ? seed : NETLINK_DEFAULT_SEED;
    d = c->dir & 1;
    c->pre_rng    = s ^ (d ? 0x2222222222222222ULL : 0x1111111111111111ULL);
    c->ge.rng     = s ^ (d ? 0x4444444444444444ULL : 0x3333333333333333ULL);
    c->post_rng   = s ^ (d ? 0x6666666666666666ULL : 0x5555555555555555ULL);
    c->jitter_rng = s ^ (d ? 0x8888888888888888ULL : 0x7777777777777777ULL);
    (void)splitmix64(&c->pre_rng);
    (void)splitmix64(&c->ge.rng);
    (void)splitmix64(&c->post_rng);
    (void)splitmix64(&c->jitter_rng);
    c->ge.inited = 0;
}

void netlink_ch_init(struct netlink_ch *c, int dir, uint64_t base_prop_ns, uint64_t seed)
{
    memset(c, 0, sizeof(*c));
    c->dir = dir & 1;
    c->base_prop_ns = base_prop_ns;
    netlink_ch_reseed(c, seed);
}

void netlink_ch_free(struct netlink_ch *c)
{
    free(c->pkt_fin_ring);
    free(c->bw_segs);
    free(c->mm_opps_ns);
    free(c->flow_last_deliv_ns);
    memset(c, 0, sizeof(*c));
}

void netlink_ch_set_trace(struct netlink_ch *c, const struct sim_trace *tr)
{
    c->trace = tr;
    c->trace_cursor = 0U;
    if (!tr || !tr->is_v2)
        return;
    netlink_ch_reseed(c, tr->seed);
    if (c->dir == 0 && tr->tau_b_ms > 0.0)
        netlink_ch_set_ge(c, tr->tau_b_ms, tr->p_b, tr->p_g);
}

void netlink_ch_set_ge(struct netlink_ch *c, double tau_b_ms, double p_b, double p_g)
{
    if (tau_b_ms > 0.0 && p_b > p_g) {
        c->ge.enabled = 1;
        c->ge.tau_b_ns = tau_b_ms * NS_PER_MS;
        c->ge.p_b = p_b;
        c->ge.p_g = p_g;
        c->ge.inited = 0;
        return;
    }
    c->ge.enabled = 0;
    c->ge.inited = 0;
}

static uint64_t sample_jitter_ns(struct netlink_ch *c)
{
    if (c->jitter_ns == 0ULL)
        return 0ULL;
    switch (c->jitter_mode) {
    case NETLINK_JITTER_UNIFORM:
        return (uint64_t)(rng_u01_open(&c->jitter_rng) * (double)c->jitter_ns);
    case NETLINK_JITTER_EXP:
        return (uint64_t)(-(double)c->jitter_ns * log(rng_u01_open(&c->jitter_rng)));
    case NETLINK_JITTER_NONE:
    default:
        return 0ULL;
    }
}

void netlink_ch_set_jitter(struct netlink_ch *c, enum netlink_jitter_mode mode, uint64_t param_ns)
{
    c->jitter_mode = mode;
    c->jitter_ns = param_ns;
}

void netlink_ch_set_fifo(struct netlink_ch *c, double cap_mbps, uint64_t max_q_ns)
{
    c->bn_mode = NETLINK_BN_FIFO;
    c->rate_bps = (cap_mbps > 0.0) ? (uint64_t)(cap_mbps * 125000.0 + 0.5) : 0ULL;
    c->max_q_ns = max_q_ns;
    c->next_tx_free_ns = 0ULL;
}

int netlink_ch_set_pkt_limit(struct netlink_ch *c, uint32_t max_pkts)
{
    free(c->pkt_fin_ring);
    c->pkt_fin_ring = NULL;
    c->max_q_pkts = 0U;
    c->ring_head = 0U;
    c->ring_count = 0U;
    if (max_pkts == 0U)
        return 0;

    c->pkt_fin_ring = (uint64_t *)malloc(max_pkts * sizeof(*c->pkt_fin_ring));
    if (!c->pkt_fin_ring)
        return -1;
    c->max_q_pkts = max_pkts;
    return 0;
}

void netlink_ch_set_policer(struct netlink_ch *c, double cap_mbps, double burst_bytes)
{
    c->bn_mode = NETLINK_BN_POLICER;
    c->rate_bps = (cap_mbps > 0.0) ? (uint64_t)(cap_mbps * 125000.0 + 0.5) : 0ULL;
    c->bw_n = 0U;
    c->bw_period_ns = 0ULL;
    c->tb_burst_bytes = burst_bytes;
    c->tb_tokens_bytes = burst_bytes;
    c->tb_last_ns = 0ULL;
}

int netlink_ch_set_bw_schedule(struct netlink_ch *c, const struct netlink_bw_seg *segs,
                               size_t n, uint64_t period_ns)
{
    size_t i;

    free(c->bw_segs);
    c->bw_segs = NULL;
    c->bw_n = 0U;
    c->bw_period_ns = 0ULL;
    if (n == 0U || !segs)
        return 0;

    for (i = 1U; i < n; ++i) {
        if (segs[i].start_ns <= segs[i - 1U].start_ns)
            return -1;
    }
    if (period_ns > 0ULL && period_ns <= segs[n - 1U].start_ns)
        return -1;

    c->bw_segs = (struct netlink_bw_seg *)malloc(n * sizeof(*c->bw_segs));
    if (!c->bw_segs)
        return -1;
    memcpy(c->bw_segs, segs, n * sizeof(*c->bw_segs));
    c->bw_n = n;
    c->bw_period_ns = period_ns;
    if (c->bn_mode == NETLINK_BN_NONE)
        c->bn_mode = NETLINK_BN_FIFO;
    return 0;
}

int netlink_ch_set_sine(struct netlink_ch *c, double base_mbps, double alpha,
                        uint64_t period_ns)
{
    struct netlink_bw_seg segs[64];
    size_t k;
    double pi2;

    if (base_mbps <= 0.0 || alpha < 0.0 || alpha >= 0.99 || period_ns == 0ULL)
        return -1;
    pi2 = 6.28318530717958647692;
    for (k = 0U; k < 64U; ++k) {
        double phase;
        double mbps;

        phase = pi2 * ((double)k + 0.5) / 64.0;
        mbps = base_mbps * (1.0 + alpha * sin(phase));
        if (mbps < 0.1)
            mbps = 0.1;
        segs[k].start_ns = (period_ns * (uint64_t)k) / 64U;
        segs[k].rate_bps = (uint64_t)(mbps * 125000.0 + 0.5);
    }
    return netlink_ch_set_bw_schedule(c, segs, 64U, period_ns);
}

int netlink_ch_set_mahimahi(struct netlink_ch *c, const uint64_t *opps_ns,
                            size_t n, uint64_t period_ns, uint64_t max_q_ns)
{
    if (n == 0U || period_ns == 0ULL)
        return -1;

    free(c->mm_opps_ns);
    c->mm_opps_ns = (uint64_t *)malloc(n * sizeof(*c->mm_opps_ns));
    if (!c->mm_opps_ns)
        return -1;
    memcpy(c->mm_opps_ns, opps_ns, n * sizeof(*c->mm_opps_ns));
    c->mm_n = n;
    c->mm_idx = 0U;
    c->mm_period_ns = period_ns;
    c->mm_wraps = 0ULL;
    c->bn_mode = NETLINK_BN_MAHIMAHI;
    c->max_q_ns = max_q_ns;
    return 0;
}

static int eval_pre_stage(struct netlink_ch *c, uint64_t now_ns, uint64_t *out_add_ns)
{
    const struct sim_trace_slot *s;
    double p_bar;
    double p_inst;
    uint8_t blk;

    *out_add_ns = 0ULL;
    if (c->blackout_end_ns > c->blackout_start_ns &&
        now_ns >= c->blackout_start_ns && now_ns < c->blackout_end_ns) {
        c->blk_drops++;
        return NETLINK_DROP_BLK;
    }

    p_bar = c->pre_loss_p;
    if (c->trace && c->trace->n_slots > 0U) {
        s = sim_trace_lookup(c->trace, &c->trace_cursor, now_ns);
        if (c->hard_slot_legacy) {
            if (c->dir == 0) {
                if (s->legacy_lost) {
                    c->blk_drops++;
                    return NETLINK_DROP_BLK;
                }
                *out_add_ns = s->dn_ns;
            } else {
                *out_add_ns = s->up_ns;
            }
            return NETLINK_PASS;
        }
        blk = (c->dir == 0) ? s->blk_dn : s->blk_up;
        p_bar = (c->dir == 0) ? s->p_dn : s->p_up;
        *out_add_ns = (c->dir == 0) ? s->dn_ns : s->up_ns;
        if (blk) {
            c->blk_drops++;
            return NETLINK_DROP_BLK;
        }
    }

    p_inst = ctmc_ge_prob(&c->ge, now_ns, p_bar);
    if (bern_drop(&c->pre_rng, p_inst)) {
        c->pre_drops++;
        return NETLINK_DROP_PRE;
    }
    return NETLINK_PASS;
}

int netlink_step(struct netlink_ch *c, uint64_t now_ns, uint32_t fid,
                 size_t payload_len, uint64_t extra_ns,
                 uint64_t *out_deliver_ns, uint64_t *out_q_ns)
{
    uint64_t wire_bytes;
    uint64_t add_ns;
    uint64_t fin_ns;
    uint64_t q_ns;
    uint64_t deliv_ns;
    int rc;

    wire_bytes = (uint64_t)payload_len + (uint64_t)c->wire_overhead;
    c->tx_pkts++;
    c->tx_bytes += wire_bytes;
    if (out_q_ns)
        *out_q_ns = 0ULL;

    rc = eval_pre_stage(c, now_ns, &add_ns);
    if (rc != NETLINK_PASS)
        return rc;

    fin_ns = now_ns;
    q_ns = 0ULL;
    switch (c->bn_mode) {
    case NETLINK_BN_FIFO:
        rc = apply_fifo(c, now_ns, wire_bytes, &fin_ns, &q_ns);
        break;
    case NETLINK_BN_POLICER:
        rc = apply_policer(c, now_ns, wire_bytes, &fin_ns, &q_ns);
        break;
    case NETLINK_BN_MAHIMAHI:
        rc = apply_mahimahi(c, now_ns, &fin_ns, &q_ns);
        break;
    case NETLINK_BN_NONE:
    default:
        rc = NETLINK_PASS;
        break;
    }
    if (rc != NETLINK_PASS)
        return rc;

    if (c->post_loss_p > 0.0 && bern_drop(&c->post_rng, c->post_loss_p)) {
        c->post_drops++;
        return NETLINK_DROP_POST;
    }

    deliv_ns = fin_ns + c->base_prop_ns + add_ns + extra_ns + sample_jitter_ns(c);
    if (c->reorder_p > 0.0 && c->reorder_extra_ns > 0ULL &&
        bern_drop(&c->jitter_rng, c->reorder_p)) {
        deliv_ns += c->reorder_extra_ns;
    }
    if (c->enforce_flow_fifo)
        clamp_flow_fifo(c, fid, &deliv_ns);

    if (out_deliver_ns)
        *out_deliver_ns = deliv_ns;
    if (out_q_ns)
        *out_q_ns = q_ns;
    return NETLINK_PASS;
}
