#ifndef SSCP_SIM_NETLINK_H
#define SSCP_SIM_NETLINK_H

#include "trace.h"
#include <stddef.h>
#include <stdint.h>

#define NETLINK_DEFAULT_SEED 0x9E3779B97F4A7C15ULL

enum netlink_bn_mode {
    NETLINK_BN_NONE     = 0,
    NETLINK_BN_FIFO     = 1,
    NETLINK_BN_POLICER  = 2,
    NETLINK_BN_MAHIMAHI = 3,
};

enum netlink_jitter_mode {
    NETLINK_JITTER_NONE    = 0,
    NETLINK_JITTER_UNIFORM = 1,
    NETLINK_JITTER_EXP     = 2,
};

enum netlink_drop_reason {
    NETLINK_PASS        = 0,
    NETLINK_DROP_BLK    = 1,
    NETLINK_DROP_PRE    = 2,
    NETLINK_DROP_QUEUE  = 3,
    NETLINK_DROP_POLICE = 4,
    NETLINK_DROP_POST   = 5,
};

struct netlink_bw_seg {
    uint64_t start_ns;
    uint64_t rate_bps;
};

struct netlink_ge {
    int enabled;
    int inited;
    int state;
    double tau_b_ns;
    double p_b;
    double p_g;
    double next_trans_ns;
    uint64_t rng;
};

struct netlink_ch {
    int dir;
    uint64_t pre_rng;
    uint64_t post_rng;
    uint64_t jitter_rng;
    struct netlink_ge ge;

    const struct sim_trace *trace;
    int hard_slot_legacy;
    size_t trace_cursor;

    uint64_t base_prop_ns;
    uint64_t blackout_start_ns;
    uint64_t blackout_end_ns;
    double pre_loss_p;
    double post_loss_p;
    double reorder_p;
    uint64_t reorder_extra_ns;
    enum netlink_jitter_mode jitter_mode;
    uint64_t jitter_ns;
    uint32_t wire_overhead;

    enum netlink_bn_mode bn_mode;
    uint64_t rate_bps;
    uint64_t next_tx_free_ns;
    uint64_t max_q_ns;
    uint64_t max_q_bytes;
    uint32_t max_q_pkts;
    uint64_t *pkt_fin_ring;
    uint32_t ring_head;
    uint32_t ring_count;

    struct netlink_bw_seg *bw_segs;
    size_t bw_n;
    uint64_t bw_period_ns;

    double tb_burst_bytes;
    double tb_tokens_bytes;
    uint64_t tb_last_ns;

    uint64_t *mm_opps_ns;
    size_t mm_n;
    size_t mm_idx;
    uint64_t mm_period_ns;
    uint64_t mm_wraps;

    int enforce_flow_fifo;
    uint64_t *flow_last_deliv_ns;
    uint32_t flow_cap;

    uint64_t tx_pkts;
    uint64_t tx_bytes;
    uint64_t blk_drops;
    uint64_t pre_drops;
    uint64_t q_drops;
    uint64_t police_drops;
    uint64_t post_drops;
    uint64_t fifo_clamped;
};

void netlink_ch_init(struct netlink_ch *c, int dir, uint64_t base_prop_ns, uint64_t seed);
void netlink_ch_free(struct netlink_ch *c);
void netlink_ch_reseed(struct netlink_ch *c, uint64_t seed);
void netlink_ch_set_trace(struct netlink_ch *c, const struct sim_trace *tr);
void netlink_ch_set_ge(struct netlink_ch *c, double tau_b_ms, double p_b, double p_g);
void netlink_ch_set_jitter(struct netlink_ch *c, enum netlink_jitter_mode mode, uint64_t param_ns);
void netlink_ch_set_fifo(struct netlink_ch *c, double cap_mbps, uint64_t max_q_ns);
int netlink_ch_set_pkt_limit(struct netlink_ch *c, uint32_t max_pkts);
void netlink_ch_set_policer(struct netlink_ch *c, double cap_mbps, double burst_bytes);
int netlink_ch_set_bw_schedule(struct netlink_ch *c, const struct netlink_bw_seg *segs,
                               size_t n, uint64_t period_ns);
int netlink_ch_set_sine(struct netlink_ch *c, double base_mbps, double alpha,
                        uint64_t period_ns);
int netlink_ch_set_mahimahi(struct netlink_ch *c, const uint64_t *opps_ns,
                            size_t n, uint64_t period_ns, uint64_t max_q_ns);

int netlink_step(struct netlink_ch *c, uint64_t now_ns, uint32_t fid,
                 size_t payload_len, uint64_t extra_ns,
                 uint64_t *out_deliver_ns, uint64_t *out_q_ns);

#endif
