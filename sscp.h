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

typedef void (*sscp_timer_cb_t)(void *arg);
typedef void *sscp_timer_handle_t;

struct sscp_timer {
    struct rb_node node;
    uint32_t expire;
    uint32_t timeout;
    sscp_timer_cb_t cb;
    void *arg;
    uint8_t active; //If node in tree, set it.
};

//Set by yourself.
#define SSCP_DEBUG 0
#ifndef SSCP_TICK_SCALE
#define SSCP_TICK_SCALE 1U
#endif
#ifndef SSCP_DUMP_SS
#define SSCP_DUMP_SS 0
#endif
#ifndef SSCP_DUMP_INTERVAL_MS
#define SSCP_DUMP_INTERVAL_MS (100U * (SSCP_TICK_SCALE))
#endif
#define SSCP_RUN_DEBUG 0
#define SSCP_DUMP_HDR  0

#define RETRANS_COUNT_MAX 1000
#define CTRL_RETRANS_COUNT_MAX 5
#ifndef SSCP_RTO_INIT
#define SSCP_RTO_INIT (500U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RTO_MIN
#define SSCP_RTO_MIN (200U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RTO_MAX
#define SSCP_RTO_MAX (2000U * (SSCP_TICK_SCALE))
#endif
#ifndef SSCP_RTO_FAST_BACKOFF
#define SSCP_RTO_FAST_BACKOFF 0
#endif
#ifndef SSCP_RTT_BASE_EXPIRE_MS
#define SSCP_RTT_BASE_EXPIRE_MS 0U
#endif
#ifndef SSCP_CWND_MIN_SEGS
#define SSCP_CWND_MIN_SEGS 1U
#endif
#ifndef RETRANS_RECO_MAX
#define RETRANS_RECO_MAX 1
#endif
#ifndef RETRANS_GAP_MAX
#define RETRANS_GAP_MAX  4
#endif
#ifndef SSCP_SACK_RTX_COOL_ENABLE
#define SSCP_SACK_RTX_COOL_ENABLE 0
#endif
#ifndef SSCP_RTO_LOSS_RECOVER_ENABLE
#define SSCP_RTO_LOSS_RECOVER_ENABLE 0
#endif
#ifndef SSCP_PROB_ADAPT_SPAN
#define SSCP_PROB_ADAPT_SPAN 1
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
#ifndef SEND_WIN_INIT
#define SEND_WIN_INIT (1 << 24)
#endif
#ifndef RECV_WIN_INIT
#define RECV_WIN_INIT (1 << 24)
#endif
#ifndef CWND_WIN_MAX
#define CWND_WIN_MAX  (1 << 20)
#endif
#ifndef MTU
#define MTU 1460
#endif
#define PERSIST_INTERVAL (200U * (SSCP_TICK_SCALE))
#define SSCP_PACING_SHIFT 32U
#define SSCP_GAIN_ONE_Q16 (1U << 16)
#define MAX_IDLE_FAIL  3
#define IDLE_TIMEOUT (100000U * (SSCP_TICK_SCALE))
#define MSS (MTU - sizeof(struct sscp_hdr))
#define P_WND  32
#define SEND_MEM_MAX  (1 << 30)
#define RECV_MEM_MAX  (1 << 30)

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
    uint32_t last_tx_time;
    uint32_t tx_inflight; // inflight bytes at first transmission (sender-local)
    uint64_t sent_time; // planned pacing send time, Q32.32 ticks
    uint64_t pacing_work_q32; // predicted next-RTT pacing work, Q32.32
    uint8_t dir:1;
    uint8_t retransmitted:1;
    uint8_t sacked:1;
    uint8_t tx_ambiguous:1;
    uint8_t *data;
    uint32_t payload_off;
};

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
} __attribute__((packed));

struct sscp_sack_ext {
    uint32_t base_id;
    uint16_t map_words;
} __attribute__((packed));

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

enum sscp_cc_phase {
    SSCP_CC_PHASE_INC = 0,
    SSCP_CC_PHASE_DEC = 1
};

enum sscp_cc_id {
    SSCP_CC_PROB  = 0,
    SSCP_CC_AIMD  = 1,
    SSCP_CC_CUBIC = 2
};

struct sscp_stream {
    struct list_node node;              // linked into global stream list
    struct sscp_transport_class *st_class; // transport callbacks (send/recv)

    struct sscp_timer t_retrans;         // retransmission timer
    struct sscp_timer t_persist;         // persist / keepalive timer
    struct sscp_timer t_pacing;          // pacing timer
    struct sscp_timer t_ack;             // delayed/batched ACK timer
    uint16_t ack_pending;
    uint32_t ack_echo_time;
    uint32_t ack_echo_pkt_id;
    uint32_t ack_recv_time;

    uint32_t dst_fd;                    // remote endpoint id
    uint32_t src_fd;                    // local endpoint id

    uint32_t snd_una;                   // first unacknowledged seq
    uint32_t snd_seq_q;                 // next seq to enqueue
    uint32_t snd_nxt;                   // highest seq ever sent
    uint32_t snd_wnd;                   // peer's advertised window
    uint32_t snd_pkt_seq;               // last assigned DATA packet id

    uint32_t rcv_nxt;                   // next seq we expect
    uint32_t rcv_wnd;                   // our advertised window
    uint32_t rcv_pkt_nxt;               // next in-order DATA packet id expected

    uint32_t snd_wmem;                  // send buffer watermark
    uint32_t rcv_wmem;                  // recv buffer watermark

    uint32_t packet_bytes;              //output bytes
    uint32_t packet_count;

    uint8_t  rtt_updated;
    uint32_t rtt_echo_pkt_id;
    uint32_t rtt_sample;
    uint32_t srtt;                      // smoothed RTT
    uint32_t rtt_base;
    uint32_t rtt_base_ts;
    uint32_t rttvar;                    // RTT variation (RFC 6298, for RTO)
    uint32_t rtt_jitter;                // smoothed |rtt_sample - srtt| for pacing
    uint32_t rto;                       // retransmission timeout
    uint32_t rto_recovery;

    uint16_t timeout_count;             // consecutive timeout counter

    struct list_node snd_q;             // send queue (in-order)
    uint32_t snd_q_count;
    struct sscp_buf *pacing_next;        // next scheduled packet to send
    struct sscp_buf *schedule_next;      // next packet not handed to pacing
    uint64_t pacing_next_time;

    struct rb_root rcv_buf_q;           // out-of-order receive tree
    struct list_node rcv_data_q;        // in-order delivered data
    uint32_t sb_hiwat;                  // receive buffer limit
    uint32_t sb_cc;                     // current receive buffer usage

    uint32_t idle_failures;             // idle timeout counter
    uint32_t last_active;               // last activity timestamp

    uint32_t hs_tx_time;                // initial handshake send timestamp
    int state;                          // connection state
    uint32_t iss;                       // initial send seq
    uint32_t irs;                       // initial recv seq
    uint8_t retry;                      // handshake/FIN retry count
    uint8_t close_pending;              // FIN_WAIT or LAST_ACK after snd_q drains

    uint32_t cookie;
    uint32_t peer;

    uint32_t cwnd;                      // congestion window
    uint32_t cwnd_cnt;                  // CA byte-counting remainder (< cwnd)
    uint8_t dup_acks;                   // duplicate ACK counter

    uint8_t fr_active;
    uint8_t rto_active;
    uint32_t sacked_bytes;

    uint32_t sent_cnt;
    uint32_t loss_cnt;
    uint32_t rtx_cnt;                   // monotonic retransmitted segment counter
    uint32_t p_ema;
    uint32_t p;

    int32_t  d;
    int32_t  z;
    uint16_t cong_q;
    uint16_t cong_q_ema;
    uint16_t cong_q_delay;

    uint8_t cc_phase;
    uint8_t cc_id;
    uint32_t prob_dec_until;
    uint32_t rtt_env_win_ts;
    uint32_t rtt_env_prev;
    uint32_t rtt_env_curr;

    uint32_t ssthresh;
    uint32_t recover_seq;
    uint32_t rto_recover_seq;

    uint32_t cubic_epoch_start; // CA epoch start timestamp (0 = inactive)
    uint32_t cubic_w_max;       // W_max before last loss reduction (bytes)
    uint32_t cubic_origin;      // W_origin at epoch start (bytes)
    uint32_t cubic_k;           // K in SSCP ticks
    uint32_t cubic_tcp_cwnd;    // Reno-friendly W_est (bytes)
    uint32_t cubic_ack_cnt;     // remainder for cubic_tcp_cwnd (< cwnd)

    int32_t prob_gamma_q16;
    int32_t prob_beta_q16;
    float   prob_span_ms;
    float   prob_last_pk;
    uint32_t prob_adapt_next_ts;
    uint32_t prob_a_n;
    double  prob_a_mf;
    double  prob_a_mr;
    double  prob_a_m2f;
    double  prob_a_m2r;
    double  prob_a_cfr;
    double  prob_a_mr0;

    uint64_t pacing_work_sum_q32; // sum of in-flight next-RTT pacing work, Q32.32
    uint32_t pacing_gain_q16; // fixed pacing gain for current RTT round, Q16
    uint32_t pacing_next_tick; // next timestamp to refresh pacing_gain_q16

    void (*cc_init)(struct sscp_stream *ss);
    void (*cc_on_ack)(struct sscp_stream *ss, uint32_t acked);
    uint32_t (*cc_on_rtt)(struct sscp_stream *ss);
    void (*cc_on_loss)(struct sscp_stream *ss);
    void (*cc_on_timeout)(struct sscp_stream *ss);
    uint64_t (*cc_pacing_work)(struct sscp_stream *ss, uint32_t frag_len);
};

/*
 * Greater than:
 */
#define SEQ_GT(a,b)  ((int32_t)((a) - (b)) > 0)
#define SEQ_GEQ(a,b) ((int32_t)((a) - (b)) >= 0)

#define SEQ_EQ(a,b) ((int32_t)((a) == (b)))
/*
 * less than:
*/
#define SEQ_LT(a,b)  ((int32_t)((a) - (b)) < 0)
#define SEQ_LEQ(a,b) ((int32_t)((a) - (b)) <= 0)

#define min(a, b) ((a) < (b) ? (a) : (b))
#define imin(a, b) ((int)(a) < (int)(b) ? (int)(a) : (int)(b))

int sscp_init(size_t max_streams);
struct sscp_stream *sscp_stream_alloc(struct sscp_transport_class *st_class, int src_fd, int dst_fd);
int sscp_stream_free(struct sscp_stream *ss);

int sscp_connect(int fd, uint32_t cookie, const void *data, size_t len);
int sscp_set_peer(int fd, uint32_t peer);
uint32_t sscp_get_cookie(int fd);
int sscp_input(void *ctx, void *buf, size_t len);
int sscp_send(int fd, void *buf, size_t len);
int sscp_recv(int fd, void *buf, size_t len);
void sscp_close(int fd);
int sscp_is_closed(int fd);
int sscp_set_cc(int fd, enum sscp_cc_id cc_id);
int sscp_prob_configure(struct sscp_stream *ss,
                              uint32_t rtt_span_ms,
                              uint32_t loss_q16);

void sscp_timer_process(void);

#endif
