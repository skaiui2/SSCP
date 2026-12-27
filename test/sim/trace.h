#ifndef SSCP_SIM_TRACE_H
#define SSCP_SIM_TRACE_H

#include <stddef.h>
#include <stdint.h>

struct sim_trace_slot {
    uint64_t t_ns;
    uint64_t dn_ns;
    uint64_t up_ns;
    double p_dn;
    double p_up;
    uint8_t blk_dn;
    uint8_t blk_up;
    uint8_t legacy_lost;
};

struct sim_trace {
    struct sim_trace_slot *slots;
    size_t n_slots;
    uint64_t span_ns;
    uint64_t seed;
    double tau_b_ms;
    double p_b;
    double p_g;
    int is_v2;
};

int sim_trace_load(struct sim_trace *tr, const char *path);
void sim_trace_free(struct sim_trace *tr);
const struct sim_trace_slot *sim_trace_lookup(const struct sim_trace *tr,
                                              size_t *cursor,
                                              uint64_t now_ns);

#endif
