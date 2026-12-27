#ifndef VNET_H
#define VNET_H
#include <stdint.h>
#include <stddef.h>
struct transfer;
typedef void (*vnet_observer)(unsigned direction, int event, const void *buf, size_t len, uint32_t now);
/* Return < 0 to drop packet, 0 for normal delivery, > 0 to add extra delay in us. */
typedef int64_t (*vnet_filter_fn)(unsigned direction, const void *buf, size_t len, uint64_t now_us);
enum { VNET_SEND, VNET_ARRIVAL, VNET_INPUT_RETURNED };
void vnet_observe(vnet_observer callback);
void vnet_filter(vnet_filter_fn callback);
void vnet_attach(struct transfer *a, struct transfer *b);
void vnet_attach_flow(int fd, struct transfer *t);
struct vnet_endpoint { unsigned direction; };
void vnet_init(uint32_t delay_ms, uint32_t mbps, uint32_t loss_ppm, uint32_t seed);
void vnet_queue_limit(uint32_t packets);
void vnet_reorder(uint32_t reorder_ppm, uint32_t extra_delay_ms);
void vnet_policer(uint32_t mbps, uint32_t burst_bytes);
void vnet_blackout(uint32_t start_ms, uint32_t duration_ms);
int vnet_send(void *user, const void *buf, size_t len);
int vnet_step(void);
int vnet_step_to(uint64_t target_tick);
void vnet_free(void);
extern uint64_t vnet_packets, vnet_dropped;
extern uint64_t vnet_queue_dropped, vnet_pending;
#endif
