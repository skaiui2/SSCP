#ifndef SSCP_SIM_VNET_H
#define SSCP_SIM_VNET_H

#include "netlink.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct transfer;

typedef void (*vnet_observer)(unsigned direction, int event,
                              const void *buf, size_t len, uint64_t now);
typedef void (*vnet_qdelay_fn)(unsigned direction, uint64_t q_ns, uint64_t now);
typedef int64_t (*vnet_filter_fn)(unsigned direction, const void *buf,
                                  size_t len, uint64_t now_us);
typedef int (*vnet_transfer_fn)(struct transfer *t, void *buf, size_t len);

enum {
    VNET_SEND           = 0,
    VNET_ARRIVAL        = 1,
    VNET_INPUT_RETURNED = 2,
};

enum {
    VNET_REC_TX   = 1,
    VNET_REC_DROP = 2,
    VNET_REC_RX   = 3,
};

struct vnet_rec_hdr {
    uint64_t time_ns;
    uint32_t fid;
    uint16_t len;
    uint8_t dir;
    uint8_t kind;
    uint8_t reason;
    uint8_t pad[3];
};

struct vnet_endpoint {
    unsigned direction;
    uint32_t fid;
};

void vnet_init(uint32_t delay_ms, uint32_t mbps, uint32_t loss_ppm, uint32_t seed);
void vnet_free(void);
struct netlink_ch *vnet_channel(unsigned direction);

void vnet_observe(vnet_observer callback);
void vnet_on_qdelay(vnet_qdelay_fn callback);
void vnet_filter(vnet_filter_fn callback);
void vnet_record(FILE *fp);
int vnet_replay_open(FILE *fp);

void vnet_attach_with(struct transfer *a, struct transfer *b, vnet_transfer_fn fn);
void vnet_attach_flow_with(int fd, struct transfer *t, vnet_transfer_fn fn);
#define vnet_attach(a, b)          vnet_attach_with((a), (b), transfer_input)
#define vnet_attach_flow(fd, t)    vnet_attach_flow_with((fd), (t), transfer_input)

void vnet_queue_limit(uint32_t packets);
void vnet_queue_bytes(uint64_t bytes);
void vnet_queue_ms(uint32_t ms);
void vnet_reorder(uint32_t reorder_ppm, uint32_t extra_delay_ms);
void vnet_jitter(enum netlink_jitter_mode mode, uint32_t param_ms);
void vnet_preserve_order(int enable);
void vnet_policer(uint32_t mbps, uint32_t burst_bytes);
void vnet_bw_schedule(const struct netlink_bw_seg *segs, size_t n, uint64_t period_ns);
void vnet_blackout(uint32_t start_ms, uint32_t duration_ms);

int vnet_send(void *user, const void *buf, size_t len);
int vnet_step(void);
int vnet_step_to(uint64_t target_tick);

extern uint64_t vnet_packets;
extern uint64_t vnet_dropped;
extern uint64_t vnet_queue_dropped;
extern uint64_t vnet_fwd_queue_dropped_bytes;
extern uint64_t vnet_pending;

#endif
