#ifndef SSCP_H
#define SSCP_H

#include <stdint.h>
#include <stddef.h>
#include <limits.h>
#include "link_list.h"
#include "hashmap.h"
#include "queue.h"
#include "in_cksum.h"
#include "rbtree.h"
#include "bitmap.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_MSC_VER)
#define SSCP_PACKED_BEGIN __pragma(pack(push, 1))
#define SSCP_PACKED_END   __pragma(pack(pop))
#define SSCP_PACKED
#else
#define SSCP_PACKED_BEGIN
#define SSCP_PACKED_END
#define SSCP_PACKED __attribute__((packed))
#endif

typedef void (*sscp_timer_cb_t)(void *arg);
typedef void *sscp_timer_handle_t;

struct sscp_timer {
    struct rb_node node;
    uint64_t expire;
    uint32_t timeout;
    sscp_timer_cb_t cb;
    void *arg;
    uint8_t active; //If node in tree, set it.
};

//Set by yourself.
#define SSCP_DEBUG 0
#ifndef SSCP_TICK_SCALE
#define SSCP_TICK_SCALE 1000U
#endif
#ifndef SSCP_DUMP_SS
#define SSCP_DUMP_SS 0
#endif
#ifndef SSCP_DUMP_INTERVAL_MS
#define SSCP_DUMP_INTERVAL_MS (100U * (SSCP_TICK_SCALE))
#endif
#define SSCP_RUN_DEBUG 0
#define SSCP_DUMP_HDR  0

#ifndef SSCP_RETRANS_COUNT_MAX
#define SSCP_RETRANS_COUNT_MAX 15
#endif
#ifndef SSCP_CTRL_RETRANS_COUNT_MAX
#define SSCP_CTRL_RETRANS_COUNT_MAX 5
#endif
#ifndef SSCP_RTO_INIT
#define SSCP_RTO_INIT (500U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RTO_MIN
#define SSCP_RTO_MIN (200U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RTO_MAX
#define SSCP_RTO_MAX (120000U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RTT_BASE_EXPIRE_MS
#define SSCP_RTT_BASE_EXPIRE_MS (10000U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RTT_SAMPLE_MAX
#define SSCP_RTT_SAMPLE_MAX (30000U * (SSCP_TICK_SCALE))
#endif
#define SSCP_SACK_MAX_WORDS 64U
#ifndef SSCP_IW_SEGS
#define SSCP_IW_SEGS     10U
#endif
#ifndef SSCP_ACK_BATCH_MAX
#define SSCP_ACK_BATCH_MAX  2U
#endif
#ifndef SSCP_ACK_DELAY_MS
#define SSCP_ACK_DELAY_MS   (4U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RECV_LIMIT
#define SSCP_RECV_LIMIT (1 << 24)
#endif
#ifndef SSCP_SEND_WIN_INIT
#define SSCP_SEND_WIN_INIT (1 << 24)
#endif
#ifndef SSCP_RECV_WIN_INIT
#define SSCP_RECV_WIN_INIT (1 << 24)
#endif
#ifndef SSCP_CWND_WIN_MAX
#define SSCP_CWND_WIN_MAX  (1 << 20)
#endif
#ifndef SSCP_MTU
#define SSCP_MTU 1460
#endif
#define SSCP_PERSIST_INTERVAL (200U * (SSCP_TICK_SCALE))
#define SSCP_PACING_SHIFT 32U
#define SSCP_GAIN_ONE_Q16 (1U << 16)
#define SSCP_CLOSE_TIMEOUT 100U
#define SSCP_KEEPALIVE_TIME 7200U
#define SSCP_KEEPALIVE_INTVL 75U
#define SSCP_KEEPALIVE_PROBES 9U
#define SSCP_MSS (SSCP_MTU - sizeof(struct sscp_hdr))
#define SSCP_SEND_MEM_MAX  (1 << 30)
#define SSCP_RECV_MEM_MAX  (1 << 30)

struct sscp_transport_class {
    int (*send)(void *user, const void *buf, size_t len);
    int (*recv)(void *user, void *buf, size_t maxlen);
    int (*close)(void *user);
    void *user;
};

struct sscp_buf {
    union {
        struct list_node list;
        struct rb_node rb;
    };
    size_t len;
    uint32_t seq; // save it from hdr.
    uint32_t pkt_id;
    uint64_t pacing_work_q32; // predicted next-RTT pacing work, Q32.32
    uint32_t tx_inflight; // bytes in flight on most recent send
    uint64_t last_tx_time; // timestamp of most recent transmission
    uint8_t dir:1;
    uint8_t in_flight:1;
    uint8_t sent_once:1;
    uint8_t retransmitted:1;
    uint8_t *data;
    uint32_t payload_off;
};

SSCP_PACKED_BEGIN
struct sscp_hdr {
    uint32_t seq;
    uint32_t ack;
    uint32_t pkt_id;
    uint32_t fd;
    uint32_t wnd;
    uint16_t len;
    uint16_t cksum;
    uint16_t flags;
    uint32_t time_val;
} SSCP_PACKED;

struct sscp_sack_ext {
    uint32_t base_id;
    uint16_t map_words;
} SSCP_PACKED;
SSCP_PACKED_END

#define SSCP_FLAG_DATA  0x01
#define SSCP_FLAG_ACK   0x02
#define SSCP_FLAG_RST   0x04
#define SSCP_FLAG_CONNECT  0x08
#define SSCP_FLAG_PING  0x10
#define SSCP_FLAG_RESEND 0x20
#define SSCP_FLAG_CONNECT_ACK 0x40
#define SSCP_FLAG_FIN         0x80
#define SSCP_FLAG_SACK        0x100

#define SSCP_DIR_INPUT 1
#define SSCP_DIR_SEND 0

#define SSCP_ERR_GENERIC   -1
#define SSCP_ERR_NOBUF     -2
#define SSCP_ERR_NOMEM     -3

enum {
    SSCP_CLOSED,
    SSCP_SYN_SENT,
    SSCP_SYN_RECV,
    SSCP_ESTABLISHED,
    SSCP_FIN_WAIT,
    SSCP_LAST_ACK,
};

enum sscp_cc_id {
    SSCP_CC_PROB  = 0,
    SSCP_CC_AIMD  = 1,
    SSCP_CC_CUBIC = 2
};

struct sscp_stream;
struct sscp_buf;

/*
 * Congestion control callback table.
 * Each stream keeps only one read-only ops pointer and its own cc_ctx,
 * so the transport core stays free of algorithm-specific fields and branches.
 */
struct sscp_cc_ops {
    size_t ctx_size;
    void (*init)(struct sscp_stream *ss);
    void (*on_ack)(struct sscp_stream *ss, uint32_t acked);
    void (*on_rtt)(struct sscp_stream *ss);
    void (*on_sample)(struct sscp_stream *ss, uint32_t tx_inflight);
    void (*on_loss)(struct sscp_stream *ss);
    void (*on_timeout)(struct sscp_stream *ss);
    void (*on_tx_start)(struct sscp_stream *ss);
    uint64_t (*pacing_time)(struct sscp_stream *ss, struct sscp_buf *sb, uint32_t frag_len);
    void (*on_pkt_free)(struct sscp_stream *ss, struct sscp_buf *sb);
};

struct sscp_stream {
    struct list_node node;              // linked into global stream list
    struct sscp_transport_class *st_class; // transport callbacks (send/recv)

    struct sscp_timer t_retrans;         // retransmission timer
    struct sscp_timer t_persist;         // persist / keepalive timer
    struct sscp_timer t_pacing;          // pacing timer
    struct sscp_timer t_ack;             // delayed/batched ACK timer
    struct sscp_timer t_rack;            // RACK reorder loss-detection timer
    uint16_t ack_pending;
    uint32_t ack_echo_time;
    uint32_t ack_echo_pkt_id;
    uint64_t ack_recv_time;

    uint32_t dst_fd;                    // remote endpoint id
    uint32_t src_fd;                    // local endpoint id

    uint32_t snd_una;                   // first unacknowledged seq
    uint32_t snd_seq_q;                 // next seq to enqueue
    uint32_t snd_nxt;                   // highest seq ever sent
    uint32_t snd_wnd;                   // peer's advertised window
    uint32_t snd_pkt_seq;               // last assigned DATA packet id

    uint32_t rcv_nxt;                   // next seq we expect
    uint32_t rcv_wnd;                   // our advertised window

    uint32_t snd_wmem;                  // send buffer watermark
    uint32_t rcv_wmem;                  // recv buffer watermark

    uint32_t packet_bytes;              //output bytes
    uint32_t packet_count;

    uint32_t rtt_sample;
    uint32_t srtt;                      // smoothed RTT
    uint32_t rtt_base;
    uint64_t rtt_base_ts;
    uint64_t rtt_sample_ts;             // handshake send ts, then last RTT sample ts
    uint32_t rttvar;                    // RTT variation (RFC 6298, for RTO)
    uint32_t rtt_jitter;                // smoothed |rtt_sample - srtt| for pacing
    uint32_t rto;                       // retransmission timeout

    uint16_t timeout_count;             // consecutive timeout counter

    struct list_node snd_q;             // unconfirmed segments (in-order)
    uint32_t snd_q_count;
    struct sscp_buf *tx_next;           // earliest ready (!in_flight) segment
    uint32_t flight;                    // total bytes of in_flight segments
    uint64_t pacing_next_time;       // next allowed transmit tick
    uint32_t pacing_frac_q32;           // sub-tick fractional accumulator, Q0.32
    uint64_t pacing_debt_q32;           // uncompensated scheduler lateness, Q32

    struct rb_root rcv_buf_q;           // out-of-order receive tree
    struct list_node rcv_data_q;        // in-order delivered data
    uint32_t sb_hiwat;                  // receive buffer limit
    uint32_t sb_cc;                     // current receive buffer usage

    uint32_t idle_failures;             // idle timeout counter
    uint64_t last_active;            // last activity timestamp

    int state;                          // connection state
    uint32_t iss;                       // initial send seq
    uint32_t irs;                       // initial recv seq
    uint8_t retry;                      // handshake/FIN retry count
    uint8_t close_pending;              // FIN_WAIT or LAST_ACK after snd_q drains

    uint32_t cookie;
    uint32_t peer;

    uint32_t cwnd;                      // congestion window
    uint8_t dup_acks;                   // duplicate ACK counter

    uint8_t fr_active;
    uint32_t recover_seq;
    uint32_t rtx_cnt;                   // monotonic retransmitted segment counter
    uint32_t delivered_cnt;             // monotonic confirmed segment counter
    uint32_t lost_cnt;                  // monotonic loss-marked segment counter
    uint8_t rack_active;                // RACK has a valid latest-acked packet
    uint8_t rack_reord;                 // packet reordering observed on path
    uint8_t rack_reo_wnd_mult;          // RFC 8985 Sec 6.2 reo_wnd multiplier (1..4)
    uint8_t rack_reo_wnd_persist;       // recovery rounds before resetting mult
    uint8_t rack_dsack_seen;            // spurious rtx seen in current round
    uint8_t tlp_sent;                   // tail loss probe sent for current tail
    uint8_t tlp_pending;                // pending tail loss probe for sscp_output
    uint64_t rack_xmit_ts;           // RACK.xmit_ts (RFC 8985)
    uint32_t rack_end_seq;              // RACK.end_seq tie-breaker
    uint32_t rack_fack;                 // highest end_seq ACKed or SACKed

    uint8_t cc_id;
    const struct sscp_cc_ops *cc_ops;
    void *cc_ctx;
};

/*
 * Greater than:
 */
#define SSCP_SEQ_GT_32(a,b)  ((int32_t)((a) - (b)) > 0)
#define SSCP_SEQ_GEQ_32(a,b) ((int32_t)((a) - (b)) >= 0)
#define SSCP_SEQ_LT_32(a,b)  ((int32_t)((a) - (b)) < 0)
#define SSCP_SEQ_LEQ_32(a,b) ((int32_t)((a) - (b)) <= 0)

#define SSCP_SEQ_GT_64(a,b)  ((int64_t)((a) - (b)) > 0)
#define SSCP_SEQ_GEQ_64(a,b) ((int64_t)((a) - (b)) >= 0)
#define SSCP_SEQ_LT_64(a,b)  ((int64_t)((a) - (b)) < 0)
#define SSCP_SEQ_LEQ_64(a,b) ((int64_t)((a) - (b)) <= 0)

#define SSCP_SEQ_EQ(a,b) ((a) == (b))

/* Derived wire lengths and buffer payload helpers. */
#define SSCP_HDR_LEN            sizeof(struct sscp_hdr)
#define SSCP_SACK_LEN(words)    (sizeof(struct sscp_sack_ext) + (words) * sizeof(uint32_t))
#define SSCP_SACK_MAX_BITS      (SSCP_SACK_MAX_WORDS * BITMAP_WORD_BITS)
#define SSCP_ACK_PKT_MAX        (SSCP_HDR_LEN + SSCP_SACK_LEN(SSCP_SACK_MAX_WORDS))
#define SSCP_BUF_PAYLOAD(sb)    ((sb)->data + SSCP_HDR_LEN)
#define SSCP_BUF_PLEN(sb)       ((uint32_t)((sb)->len - SSCP_HDR_LEN))

extern uint64_t sscp_now_time(void);

int sscp_init(size_t max_streams);
void sscp_deinit(void);
struct sscp_stream *sscp_stream_alloc(struct sscp_transport_class *st_class, int src_fd, int dst_fd);
int sscp_stream_free(struct sscp_stream *ss);

int sscp_connect(int fd, uint32_t cookie, const void *data, size_t len);
int sscp_set_peer(int fd, uint32_t peer);
uint32_t sscp_get_cookie(int fd);
int sscp_input(void *ctx, const void *buf, size_t len);
int sscp_send(int fd, const void *buf, size_t len);
int sscp_recv(int fd, void *buf, size_t len);
void sscp_close(int fd);
int sscp_state(int fd);
int sscp_is_closed(int fd);
int sscp_set_cc(int fd, enum sscp_cc_id cc_id);

uint64_t sscp_timer_next(void);
void sscp_timer_process(void);

#ifdef __cplusplus
}
#endif

#endif
