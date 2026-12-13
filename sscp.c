#include "sscp.h"
#include <stdlib.h>
#include <arpa/inet.h>
#include <string.h>
#include <stdio.h>

static void sscp_send_window_probe(struct sscp_stream *ss);
static int sscp_retransmit(struct sscp_stream *ss);
static void sscp_output_ctrl(struct sscp_stream *ss);
static int sscp_output(struct sscp_stream *ss);
static int sscp_enqueue(struct sscp_stream *ss, const void *buf, size_t len, uint32_t first_mss);
static void sscp_pacing_timer_cb(void *arg);
static void sscp_pacing_send_due(struct sscp_stream *ss);
static int sscp_install_cc(struct sscp_stream *ss,enum sscp_cc_id cc_id);
static void sscp_output_data(struct sscp_stream *ss, struct sscp_buf *sb);
static void sscp_output_ack(struct sscp_stream *ss, struct sscp_hdr *data_sh);

extern uint32_t sscp_now_time(void);

static struct rb_root sscp_timer_tree;
static struct hashmap sscp_stream_map;
static struct list_node sscp_stream_queue;
static uint32_t sscp_cookie_key;

static int sscp_receive_compare(struct rb_node *a, struct rb_node *b)
{
    struct sscp_buf *pa = container_of(a, struct sscp_buf, rb);
    struct sscp_buf *pb = container_of(b, struct sscp_buf, rb);
    if (SEQ_LT(pa->seq, pb->seq))
        return -1;
    if (SEQ_GT(pa->seq, pb->seq))
        return 1;
    return 0;
}

static int sscp_timer_compare(struct rb_node *a, struct rb_node *b)
{
    struct sscp_timer *ta = container_of(a, struct sscp_timer, node);
    struct sscp_timer *tb = container_of(b, struct sscp_timer, node);
    if (SEQ_LT(ta->expire, tb->expire))
        return -1;
    if (SEQ_GT(ta->expire, tb->expire))
        return 1;
    return 0;
}

#if SSCP_DUMP_SS
static uint32_t sscp_dump_time;
#endif

#if SSCP_RUN_DEBUG
    #define SSCP_PRINT(...) printf(__VA_ARGS__)
#else
    #define SSCP_PRINT(...) ((void)0)
#endif

static void sscp_debug_hex(const char *tag, const void *buf, size_t len)
{
#if SSCP_DEBUG
    const uint8_t *p = buf;

    printf("---- %s (%zu bytes) ----\n", tag, len);

    for (size_t i = 0; i < len; i++) {
        printf("%02X ", p[i]);
        if ((i + 1) % 16 == 0)
            printf("\n");
    }
    if (len % 16 != 0)
        printf("\n");

    printf("-----------------------------\n");
#endif
}

static int a = 0;
static void sscp_debug_dump_tx(const char *reason,
                              const void *buf, size_t len)
{
#if SSCP_DEBUG
    printf("\n[SSCP TX] %s, a:%d\n", reason, a++);
    sscp_debug_hex("TX Packet", buf, len);
#endif
}

static int b = 0;
static void sscp_debug_dump_rx(const void *buf, size_t len)
{
#if SSCP_DEBUG
    printf("\n[SSCP RX] %d\n", b++);
    sscp_debug_hex("RX Packet", buf, len);
#endif
}

static void sscp_dump_ss_fields(struct sscp_stream *ss)
{
    uint32_t flight = ss->snd_nxt - ss->snd_una;
    uint32_t end = ss->schedule_next ? ss->schedule_next->seq : ss->snd_seq_q;
    uint32_t reserved = SEQ_GT(ss->snd_una, end) ? 0 : end - ss->snd_una;

    printf("\"iss\":%u,\"irs\":%u,\"state\":%u,\"reserved\":%u,\"stream_fd\":%u,"
           "\"snd_una\":%u,"
           "\"snd_seq_q\":%u,"
           "\"snd_nxt\":%u,"
           "\"rcv_nxt\":%u,"

           "\"snd_wnd\":%u,"
           "\"rcv_wnd\":%u,"

           "\"snd_wmem\":%u,"
           "\"rcv_wmem\":%u,"

           "\"snd_q\":%d,"
           "\"rcv_q\":%d,"

           "\"cwnd\":%u,"
           "\"flight\":%u,"
           "\"srtt\":%u,"
           "\"rto\":%u,"
           "\"dup_acks\":%u,"
           "\"sb_cc\":%u,"
           "\"packet_bytes\":%u,"
           "\"packet_count\":%u,"
           "\"cong_q\":%u,"
           "\"cong_q_ema\":%u,"
           "\"loss_cnt\":%u,"
           "\"sent_cnt\":%u,"
           "\"p\":%u,"
           "\"p_ema\":%u,"
           "\"d\":%d,"
           "\"z\":%d,"
           "\"cc_phase\":%d,"
           "\"cc_id\":%u,"
           "\"ssthresh\":%u,"
           "\"prob_gamma_q16\":%d,"
           "\"prob_beta_q16\":%d",
           
           ss->iss, ss->irs,
           (unsigned)ss->state,
           reserved,
           ss->src_fd,
           ss->snd_una,
           ss->snd_seq_q,
           ss->snd_nxt,
           ss->rcv_nxt,

           ss->snd_wnd,
           ss->rcv_wnd,

           ss->snd_wmem,
           ss->rcv_wmem,

           ss->snd_q_count,
           ss->rcv_buf_q.count,

           ss->cwnd,
           flight,

           ss->srtt,
           ss->rto,
           ss->dup_acks,
           ss->sb_cc,
           ss->packet_bytes,
           ss->packet_count,
           ss->cong_q,
           ss->cong_q_ema,
           ss->loss_cnt,
           ss->sent_cnt,
           ss->p,
           ss->p_ema,
           ss->d,
           ss->z,
           ss->cc_phase,
           (unsigned)ss->cc_id,
           ss->ssthresh,
           ss->prob_gamma_q16,
           ss->prob_beta_q16
    );
}

static void sscp_dump_ss_state(struct sscp_stream *ss)
{
#if SSCP_DUMP_SS
    printf("{\"t\":%u,\"type\":\"ss\",", sscp_now_time());
    sscp_dump_ss_fields(ss);
    printf("}\n");
#endif
}

static void sscp_dump_hdr(struct sscp_stream *ss,
                         const char *dir,
                         const struct sscp_hdr *h)
{
#if SSCP_DUMP_HDR
    uint32_t seq    = ntohl(h->seq);
    uint32_t ack    = ntohl(h->ack);
    uint32_t pkt_id = ntohl(h->pkt_id);
    uint32_t wnd    = ntohl(h->wnd);
    uint32_t len    = ntohs(h->len);

    printf("{\"t\":%u,"
           "\"type\":\"hdr\","
           "\"dir\":\"%s\","
           "\"seq\":%u,"
           "\"ack\":%u,"
           "\"pkt_id\":%u,"
           "\"len\":%u,"
           "\"wnd\":%u,"
           "\"flags\":%u,",
           sscp_now_time(),
           dir,
           seq,
           ack,
           pkt_id,
           len,
           wnd,
           h->flags
    );

    sscp_dump_ss_fields(ss);

    printf("}\n");
#endif
}

//write by yourself
void *sscp_malloc(size_t want_size)
{
    return malloc(want_size);
}

void sscp_free(void *ptr)
{
    free(ptr);
}

void sscp_timer_node_init(struct sscp_timer *t)
{
    if (!t) return;

    rb_node_init(&t->node);   
    t->expire = 0;           
    t->timeout = 0;        
    t->cb = NULL;           
    t->arg = NULL;         
    t->active = 0;        
}

static inline void sscp_timer_add(struct sscp_timer *t)
{
    t->expire = sscp_now_time() + t->timeout;
    rb_insert_node(&sscp_timer_tree, &t->node);
    t->active = 1;
}

/*
 * We must make sure the node in tree.
 * So we use t->active flags.
 */
static inline void sscp_timer_remove(struct sscp_timer *t)
{
    if (!t->active) return;

    rb_remove_node(&sscp_timer_tree, &t->node);
    t->active = 0;
}

sscp_timer_handle_t sscp_timer_create(struct sscp_timer *t,
                                    sscp_timer_cb_t cb,
                                    void *arg,
                                    uint32_t timeout)
{
    if (!t) return NULL;

    if (t->active) sscp_timer_remove(t); 

    rb_node_init(&t->node);
    t->timeout = timeout;
    t->cb = cb;
    t->arg = arg;
    t->active = 0;

    sscp_timer_add(t);
    return t;
}

/*
 *malloc or free is not good,We just init it in struct stream.
*/
void sscp_timer_delete(sscp_timer_handle_t h)
{
    if (!h) return;
    sscp_timer_remove(h);
}

/*
 * We use uint32_t, if clock update, that is bad.
 * So we use SEG_GT.
 */
void sscp_timer_process(void)
{
    struct rb_node *n;

    for (;;) {
        n = sscp_timer_tree.first_node;
        if (!n) break;
    
        struct sscp_timer *t =
            container_of(n, struct sscp_timer, node);

        if (SEQ_GT(t->expire, sscp_now_time())) break;

        rb_remove_node(&sscp_timer_tree, &t->node);
        t->active = 0;

        t->cb(t->arg);
    }
#if SSCP_DUMP_SS
    uint32_t now = sscp_now_time();
    if (now - sscp_dump_time >= SSCP_DUMP_INTERVAL_MS) {
        struct list_node *node;
        sscp_dump_time = now;
        for (node = sscp_stream_queue.next; node != &sscp_stream_queue; node = node->next)
            sscp_dump_ss_state(container_of(node, struct sscp_stream, node));
    }
#endif
}

static void sscp_rto_reset_snd_q(struct sscp_stream *ss, int clear_sack)
{
    struct list_node *n;
    struct sscp_buf *sb;

    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        sb = container_of(n, struct sscp_buf, list);
        if (clear_sack)
            sb->sacked = 0;
        if (!sb->sacked) {
            if (sb->retransmitted) {
                sb->tx_ambiguous = 1;
                sb->tx_inflight = 0;
            }
            sb->retransmitted = 0;
        }
    }
    if (clear_sack)
        ss->sacked_bytes = 0;
}

/*
 *Update cwnd
 *If retrans too many, we close.
 *The timer is period.
*/
static void sscp_timer_retrans_cb(void *arg)
{
    struct sscp_stream *ss = arg;

    if (ss->cc_on_timeout)
        ss->cc_on_timeout(ss);

    ss->dup_acks = 0;
    ss->fr_active = 0;
    ss->recover_seq = 0;
    ss->pacing_gain_q16 = SSCP_GAIN_ONE_Q16;
    ss->pacing_next_tick = sscp_now_time();

    /* First RTO keeps SACKed state; second consecutive RTO clears it (RFC 2018). */
    sscp_rto_reset_snd_q(ss, ss->timeout_count >= 1);
    sscp_retransmit(ss);
#if SSCP_RTO_LOSS_RECOVER_ENABLE
    ss->rto_active = 1;
    ss->rto_recover_seq = ss->snd_nxt;
#endif

    ss->timeout_count++;

    if (ss->timeout_count > RETRANS_COUNT_MAX) {
        SSCP_PRINT("RETRANS FAIL!\r\n");

        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        return;
    }

#if SSCP_RTO_FAST_BACKOFF
    uint32_t next_rto = ss->rto + (ss->rto >> 1);
#else
    uint32_t next_rto = ss->rto * 2; 
#endif
    if (next_rto > SSCP_RTO_MAX) 
        next_rto = SSCP_RTO_MAX; 
    ss->rto = next_rto;

    sscp_timer_create(&ss->t_retrans,
                sscp_timer_retrans_cb,
                ss,                      
                ss->rto 
                );

}

static void sscp_timer_ack_cb(void *arg)
{
    struct sscp_stream *ss = arg;
    struct sscp_hdr delayed_sh;
    uint32_t hold;

    if (!ss || ss->state == SSCP_CLOSED || ss->ack_pending == 0)
        return;

    if (ss->ack_echo_time) {
        hold = sscp_now_time() - ss->ack_recv_time;
        if (hold > SSCP_ACK_DELAY_MS)
            hold = SSCP_ACK_DELAY_MS;
        memset(&delayed_sh, 0, sizeof(delayed_sh));
        delayed_sh.time_val = htonl(ntohl(ss->ack_echo_time) + hold);
        delayed_sh.pkt_id = ss->ack_echo_pkt_id;
        sscp_output_ack(ss, &delayed_sh);
        return;
    }

    sscp_output_ack(ss, NULL);
}

static uint32_t sscp_ack_delay(const struct sscp_stream *ss)
{
    uint32_t delay;
    uint32_t q_rtt;

    delay = SSCP_ACK_DELAY_MS;
    if (ss->srtt > 0) {
        q_rtt = ss->srtt >> 2;
        if (q_rtt < delay)
            delay = q_rtt;
    }
    if (delay < SSCP_TICK_SCALE)
        delay = SSCP_TICK_SCALE;
    return delay;
}

static void sscp_schedule_ack(struct sscp_stream *ss,
                              struct sscp_hdr *data_sh,
                              int immediate)
{
    if (data_sh && data_sh->time_val) {
        ss->ack_echo_time = data_sh->time_val;
        ss->ack_echo_pkt_id = data_sh->pkt_id;
        ss->ack_recv_time = sscp_now_time();
    }
    if (ss->ack_pending < UINT16_MAX)
        ss->ack_pending++;
    if (immediate || ss->fr_active ||
        ss->ack_pending >= SSCP_ACK_BATCH_MAX) {
        sscp_output_ack(ss, data_sh);
        return;
    }
    if (!ss->t_ack.active) {
        sscp_timer_create(&ss->t_ack,
                          sscp_timer_ack_cb,
                          ss,
                          sscp_ack_delay(ss));
    }
}

/*
 *In zero windows, we perisit remote.
 *If don't connect in a time, it is keeplive timer.
*/
static void sscp_timer_persist_cb(void *arg)
{
    struct sscp_stream *ss = arg;
    uint32_t now = sscp_now_time();
    int need_probe = 0;

    uint32_t idle = now - ss->last_active;

    if ((ss->close_pending || (ss->state == SSCP_FIN_WAIT && !ss->t_retrans.active)) &&
        idle >= IDLE_TIMEOUT) {
        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        return;
    }

    if (idle >= IDLE_TIMEOUT * (ss->idle_failures + 1)) {
        need_probe = 1;
        ss->idle_failures++;

        if (ss->idle_failures > MAX_IDLE_FAIL) {
            ss->state = SSCP_CLOSED;
            SSCP_PRINT("IDLE FAIL!\r\n");
            sscp_stream_free(ss);
            return;
        }
    }

    if (!list_empty(&ss->snd_q) && 
        (ss->snd_wnd <= 2*MTU || ss->cwnd <= 2*MTU)) {
        need_probe = 1;
    }

    if (need_probe) {
        sscp_send_window_probe(ss);
    }

    sscp_timer_create(&ss->t_persist,
        sscp_timer_persist_cb,
        ss,
        PERSIST_INTERVAL
    );
}

/*
 *For safe, iss must random.
*/
static uint32_t random32(void)
{
    uint32_t r = ((uint32_t)rand() << 16) ^ (uint32_t)rand();
    return r ? r : 1;  
}

static inline uint32_t sscp_cookie_gen(uint32_t peer)
{
    uint32_t c = (peer ^ sscp_cookie_key) * 2654435761U;
    if (!c)
        c = 1U;
    return c;
}

int sscp_set_peer(int fd, uint32_t peer)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    if (!ss) return -1;
    ss->peer = peer;
    return 0;
}

uint32_t sscp_get_cookie(int fd)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    if (!ss) return 0;
    return ss->cookie;
}

/*
 * Just alloc, you can replace memory alloc.
*/
static struct sscp_buf *sscp_buf_alloc(uint32_t len)
{
    struct sscp_buf *sb = sscp_malloc(len);
    if (!sb) return NULL;

    memset(sb, 0, len);
    sb->data = (uint8_t *)sb + sizeof(struct sscp_buf);

    return sb;
}

static void sscp_buf_free(struct sscp_stream *ss, struct sscp_buf *b)
{
    uint16_t total;

    if (!b) return;
    total = sizeof(struct sscp_buf) + b->len;
    if (b->dir == SSCP_DIR_INPUT) {
        ss->rcv_wmem -= total;
    } else if (b->dir == SSCP_DIR_SEND) {
        ss->snd_wmem -= total;
    }
    sscp_free(b);
}

/*
* Init it, if have many stream, we link it.
*/
struct sscp_stream *sscp_stream_alloc(struct sscp_transport_class *st_class, int src_fd, int dst_fd)
{
    if (hashmap_get(&sscp_stream_map, (void *)(uintptr_t)src_fd))
        return NULL;

    struct sscp_stream *ss = sscp_malloc(sizeof(struct sscp_stream));
    if (!ss) return NULL;

    *ss = (struct sscp_stream) {
            .src_fd   = src_fd,
            .dst_fd   = dst_fd,
            .srtt = 0,
            .rttvar = 0,
            .rto = SSCP_RTO_INIT,
            .rto_recovery = 0,
            .sb_hiwat = SSCP_RECV_LIMIT,
            .rcv_wnd  = RECV_WIN_INIT,
            .snd_wnd  = SEND_WIN_INIT,
            .st_class = st_class,
            .pacing_next_time = (uint64_t)sscp_now_time() << SSCP_PACING_SHIFT,
            .state = SSCP_CLOSED,
            .iss = 0,
            .rcv_nxt = 0,
            .rcv_pkt_nxt = 1U,
            .snd_seq_q = 0,
            .snd_nxt = 0,
            .snd_una = 0,
            .snd_pkt_seq = 0,
            .cwnd = MTU, 
            .dup_acks = 0,
            .fr_active = 0,
            .sacked_bytes = 0,
            .packet_bytes = 0,
            .packet_count = 0,
            .sent_cnt = 0,
            .loss_cnt = 0,
            .p_ema = 0,
            .cong_q = 0,
            .cc_phase = SSCP_CC_PHASE_INC
    };

    sscp_timer_node_init(&ss->t_retrans);
    sscp_timer_node_init(&ss->t_persist);
    sscp_timer_node_init(&ss->t_pacing);
    sscp_timer_node_init(&ss->t_ack);

    list_node_init(&ss->node);
    list_node_init(&ss->snd_q);
    rb_root_init(&ss->rcv_buf_q, sscp_receive_compare);
    list_node_init(&ss->rcv_data_q);

    if (sscp_install_cc(ss, SSCP_CC_PROB) != 0) {
        sscp_free(ss);
        return NULL;
    }

    queue_enqueue(&sscp_stream_queue, &ss->node);
    hashmap_put(&sscp_stream_map, (void *)(uintptr_t)(ss->src_fd), ss);
    sscp_dump_ss_state(ss);

    return ss;
}

int sscp_stream_free(struct sscp_stream *ss)
{
    if (!ss) return -1;
    sscp_dump_ss_state(ss);

    sscp_timer_remove(&ss->t_retrans);
    sscp_timer_remove(&ss->t_persist);
    sscp_timer_remove(&ss->t_pacing);
    sscp_timer_remove(&ss->t_ack);

    while (!list_empty(&ss->snd_q)) {
        struct sscp_buf *sb = container_of(ss->snd_q.next, struct sscp_buf, list);
        list_remove(&sb->list);
        sscp_buf_free(ss, sb);
    }
    while (!list_empty(&ss->rcv_data_q)) {
        struct sscp_buf *sb = container_of(ss->rcv_data_q.next, struct sscp_buf, list);
        list_remove(&sb->list);
        sscp_buf_free(ss, sb);
    }
    while (ss->rcv_buf_q.rb_node) {
        struct rb_node *node = rb_first(&ss->rcv_buf_q);
        struct sscp_buf *sb = container_of(node, struct sscp_buf, rb);
        rb_remove_node(&ss->rcv_buf_q, node);
        sscp_buf_free(ss, sb);
    }

    list_remove(&ss->node);
    hashmap_remove(&sscp_stream_map, (void *)(uintptr_t)(ss->src_fd));

    sscp_free(ss);
    return 0;
}

/*
 * A fd is a stream, we need to record them.
 * list init and hashmap, list link stream.
 * hashmap put fd.
*/
int sscp_init(size_t max_streams)
{
#if SSCP_DUMP_SS
    sscp_dump_time = 0;
#endif
    rb_root_init(&sscp_timer_tree, sscp_timer_compare);
    list_node_init(&sscp_stream_queue);
    hashmap_init(&sscp_stream_map, max_streams, HASHMAP_KEY_INT);
    sscp_cookie_key = random32();
    return 0;
}

/*
* sb_hiwat is limit, and can't overout.
*/
static inline void sscp_update_rcv_wnd(struct sscp_stream *s)
{
    if (s->sb_cc >= s->sb_hiwat)
        s->rcv_wnd = 0;
    else
        s->rcv_wnd = s->sb_hiwat - s->sb_cc;
}

/*
 * When no respond, we need to get information from remote.
 * So ping it, get wnd or other.
 */
static void sscp_send_window_probe(struct sscp_stream *ss)
{
    struct sscp_hdr hdr = {
            .seq   = htonl(ss->snd_nxt),
            .ack   = htonl(ss->rcv_nxt),
            .wnd   = htonl(ss->rcv_wnd),
            .len   = 0,
            .cksum = 0,
            .flags = SSCP_FLAG_PING,
            .fd    = ss->dst_fd,
    };

    hdr.cksum = in_checksum(&hdr, sizeof(hdr));
    sscp_dump_hdr(ss, "WINDOWS_PING", &hdr);
    ss->st_class->send(ss->st_class->user, &hdr, sizeof(hdr));
}

/*
 * RTO-based retransmit (safe version).
 * Only retransmit the first un-SACKed unacked segment (snd_una).
 * This avoids queue explosion and RTO storms.
 */
static int sscp_retransmit(struct sscp_stream *ss)
{
    uint32_t max_frags;
    uint32_t sent;
    struct list_node *n;
    struct sscp_buf *sb;
    uint32_t total;
    uint32_t seg_end;

    max_frags = 1U << ss->rto_recovery;
    if (max_frags > RETRANS_RECO_MAX)
        max_frags = RETRANS_RECO_MAX;

    sent = 0;
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        sb = container_of(n, struct sscp_buf, list);
        total = (uint32_t)(sb->len - sizeof(struct sscp_hdr));
        seg_end = sb->seq + total;

        if (SEQ_LEQ(seg_end, ss->snd_una))
            continue;
        if (sb->sacked)
            continue;

        sb->retransmitted = 1;
        ss->loss_cnt++;
        ss->rtx_cnt++;
        sscp_output_data(ss, sb);
        sent++;

        if (sent >= max_frags)
            return (int)sent;
    }

    return (int)sent;
}

static void sscp_timer_ctrl_cb(void *arg)
{
    struct sscp_stream *ss = arg;

    if (++ss->retry > CTRL_RETRANS_COUNT_MAX) {
        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        return;
    }
    sscp_output_ctrl(ss);
}

static void sscp_output_hs(struct sscp_stream *ss, uint16_t flags,
                           uint32_t pkt_id, const void *data, size_t len)
{
    size_t total = sizeof(struct sscp_hdr) + sizeof(uint32_t) + len;
    struct sscp_hdr *hdr;
    uint32_t cookie;

    hdr = sscp_malloc(total);
    if (!hdr) return;

    cookie = htonl(ss->cookie);

    *hdr = (struct sscp_hdr) {
        .seq = htonl(ss->iss),
        .pkt_id = htonl(pkt_id),
        .wnd = htonl(ss->rcv_wnd),
        .len = htons((uint16_t)(sizeof(cookie) + len)),
        .flags = flags,
        .fd = ss->dst_fd,
    };
    if (flags != SSCP_FLAG_CONNECT)
        hdr->ack = htonl(ss->rcv_nxt);

    memcpy(hdr + 1, &cookie, sizeof(cookie));
    if (len)
        memcpy((uint8_t *)(hdr + 1) + sizeof(cookie), data, len);

    hdr->cksum = in_checksum(hdr, total);
    sscp_debug_dump_tx("CTRL", hdr, total);
    sscp_dump_hdr(ss, "CTRL", hdr);
    ss->st_class->send(ss->st_class->user, hdr, total);
    sscp_free(hdr);
}

static void sscp_output_ctrl(struct sscp_stream *ss)
{
    uint32_t timeout;
    struct sscp_hdr hdr = {
        .seq = htonl(ss->snd_seq_q),
        .ack = htonl(ss->rcv_nxt),
        .wnd = htonl(ss->rcv_wnd),
        .flags = SSCP_FLAG_FIN | SSCP_FLAG_ACK,
        .fd = ss->dst_fd,
    };

    timeout = ss->rto << ss->retry;
    if (timeout > SSCP_RTO_MAX)
        timeout = SSCP_RTO_MAX;
    sscp_timer_create(&ss->t_retrans, sscp_timer_ctrl_cb, ss, timeout);

    if (ss->state == SSCP_SYN_SENT) {
        if(ss->cookie && !ss->retry && !list_empty(&ss->snd_q)) {
            struct sscp_buf *sb = container_of(ss->snd_q.next, struct sscp_buf, list);
            sscp_output_hs(ss, SSCP_FLAG_CONNECT, sb->pkt_id,
                       sb->data + sizeof(struct sscp_hdr),
                       sb->len - sizeof(struct sscp_hdr));
        } else {
            sscp_output_hs(ss, SSCP_FLAG_CONNECT, 0, NULL, 0);
        }
    } else if (ss->state == SSCP_SYN_RECV) {
        sscp_output_hs(ss, SSCP_FLAG_CONNECT_ACK, 0, NULL, 0);
    } else {
        hdr.cksum = in_checksum(&hdr, sizeof(hdr));
        sscp_debug_dump_tx("CTRL", &hdr, sizeof(hdr));
        sscp_dump_hdr(ss, "CTRL", &hdr);
        ss->st_class->send(ss->st_class->user, &hdr, sizeof(hdr));
    }
}

static int sscp_ctrl_ack(struct sscp_stream *ss, uint32_t ack)
{
    if (!SEQ_EQ(ack, ss->snd_nxt))
        return 0;

    sscp_timer_delete(&ss->t_retrans);
    ss->retry = 0;
    ss->snd_una = ack;
    return 1;
}

static void sscp_send_fin(struct sscp_stream *ss)
{
    ss->state = ss->close_pending;
    ss->close_pending = 0;
    ss->snd_nxt++;
    sscp_output_ctrl(ss);
}

static void sscp_start_close(struct sscp_stream *ss, int state)
{
    ss->close_pending = state;
    if (list_empty(&ss->snd_q))
        sscp_send_fin(ss);
}

/*
* Now we are segment, don't need to trim or others.
*/
static void sscp_process_data(struct sscp_stream *s, struct sscp_buf *sb)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    uint32_t seq         = ntohl(sh->seq);
    uint32_t payload_len = ntohs(sh->len);

    // zero-length segment, nothing to deliver
    if (payload_len == 0) {
        sscp_buf_free(s, sb);
        return;
    }

    sb->seq = seq;
    sb->pkt_id = ntohl(sh->pkt_id);
    uint32_t end = seq + payload_len;

    // remove obsolete out-of-order segments already covered by rcv_nxt
    {
        struct rb_node *n = rb_first(&s->rcv_buf_q);
        while (n) {
            struct sscp_buf *b = container_of(n, struct sscp_buf, rb);
            struct rb_node *next = rb_next(n);

            uint32_t b_end = b->seq + (b->len - sizeof(struct sscp_hdr));
            if (SEQ_LEQ(b_end, s->rcv_nxt)) {
                rb_remove_node(&s->rcv_buf_q, &b->rb);
                sscp_buf_free(s, b);
                n = next;
                continue;
            }
            break;
        }
    }

    // fully duplicate segment (already consumed)
    if (SEQ_LEQ(end, s->rcv_nxt)) {
        sscp_output_ack(s, sh);
        sscp_buf_free(s, sb);
        return;
    }

    // in-order segment
    if (SEQ_EQ(seq, s->rcv_nxt)) {
        s->rcv_nxt += payload_len;
        if (SEQ_GEQ(sb->pkt_id, s->rcv_pkt_nxt))
            s->rcv_pkt_nxt = sb->pkt_id + 1U;
        queue_enqueue(&s->rcv_data_q, &sb->list);
        s->sb_cc += payload_len;
        sscp_update_rcv_wnd(s);

        // consume any buffered contiguous out-of-order segments
        int filled_hole = 0;
        for (;;) {
            struct rb_node *n = rb_first(&s->rcv_buf_q);
            if (!n)
                break;

            struct sscp_buf *b = container_of(n, struct sscp_buf, rb);
            uint32_t b_seq  = b->seq;
            uint32_t b_plen = b->len - sizeof(struct sscp_hdr);

            if (!SEQ_EQ(b_seq, s->rcv_nxt))
                break;

            rb_remove_node(&s->rcv_buf_q, &b->rb);
            queue_enqueue(&s->rcv_data_q, &b->list);
            s->rcv_nxt += b_plen;
            if (SEQ_GEQ(b->pkt_id, s->rcv_pkt_nxt))
                s->rcv_pkt_nxt = b->pkt_id + 1U;
            s->sb_cc += b_plen;
            sscp_update_rcv_wnd(s);
            filled_hole = 1;
        }

        sscp_schedule_ack(s, sh, filled_hole || payload_len < MSS);
        return;
    }

    // out-of-order segment: check duplicate before inserting
    {
        struct rb_node *pos = rb_first_greater(&s->rcv_buf_q, &sb->rb);
        struct rb_node *prev = NULL;
        int new_hole = 1;

        if (pos)
            prev = rb_prev(pos);
        else
            prev = rb_last(&s->rcv_buf_q);

        // duplicate out-of-order segment
        if (prev) {
            struct sscp_buf *pb = container_of(prev, struct sscp_buf, rb);
            uint32_t p_seq = pb->seq;
            uint32_t p_end = p_seq + (pb->len - sizeof(struct sscp_hdr));

            // full coverage: drop
            if (SEQ_GT(p_end, seq) && SEQ_GEQ(p_end, end)) {
                sscp_output_ack(s, sh);
                sscp_buf_free(s, sb);
                return;
            }
            if (SEQ_EQ(seq, p_end))
                new_hole = 0;
        }

        // new out-of-order segment: immediate SACK on new hole, batch contiguous OOO
        rb_node_init(&sb->rb);
        rb_insert_node(&s->rcv_buf_q, &sb->rb);
        sscp_schedule_ack(s, sh, new_hole || payload_len < MSS);
    }
}

/*
*When get ack, remote has acked, must free buf.
*/
#if SSCP_PROB_ADAPT_SPAN
static void sscp_prob_adapt_sample(struct sscp_stream *ss, uint32_t tx_inflight);
#endif

void sscp_snd_buf_free(struct sscp_stream *ss, uint32_t ack)
{
    struct list_node *cur = ss->snd_q.next;
    uint32_t matched_flight = 0;
    uint32_t last_clean_flight = 0;

    while (cur != &ss->snd_q) {
        struct sscp_buf *sb = container_of(cur, struct sscp_buf, list);
        struct list_node *next = cur->next;

        uint32_t payload_len = sb->len - sizeof(struct sscp_hdr);
        uint32_t end_seq     = sb->seq + payload_len;

        if (SEQ_LEQ(end_seq, ack)) {
#if SSCP_PROB_ADAPT_SPAN
            if (ss->rtt_echo_pkt_id != 0U && sb->pkt_id == ss->rtt_echo_pkt_id) {
                if (!sb->retransmitted && !sb->tx_ambiguous && sb->tx_inflight > 0)
                    matched_flight = sb->tx_inflight;
                ss->rtt_echo_pkt_id = 0;
            }
#endif
            if (!sb->sacked && !sb->retransmitted && !sb->tx_ambiguous && sb->tx_inflight > 0)
                last_clean_flight = sb->tx_inflight;
            else
                last_clean_flight = 0;
            if (sb->sacked) {
                if (ss->sacked_bytes >= payload_len)
                    ss->sacked_bytes -= payload_len;
                else
                    ss->sacked_bytes = 0;
                sb->sacked = 0;
            }
            ss->pacing_work_sum_q32 -= sb->pacing_work_q32;
            list_remove(cur);
            sscp_buf_free(ss, sb);
            ss->snd_q_count--;
            cur = next;
            continue;
        }

        break;
    }
#if SSCP_PROB_ADAPT_SPAN
    if (ss->cc_id == SSCP_CC_PROB) {
        if (matched_flight > 0U)
            sscp_prob_adapt_sample(ss, matched_flight);
        else if (ss->rtt_updated == 2 && last_clean_flight > 0U)
            sscp_prob_adapt_sample(ss, last_clean_flight);
    }
#endif
}

static inline void sscp_update_loss(struct sscp_stream *ss)
{
    uint32_t cwnd_segs = ss->cwnd / (uint32_t)MSS;
    /* Scale-invariant ~1/4 RTT loss sampling window (4 updates per RTT) */
    uint32_t wnd = cwnd_segs >> 2;
    if (wnd < 8U)
        wnd = 8U;
    if (wnd > 512U)
        wnd = 512U;
    if (ss->sent_cnt < wnd)
        return;

    uint32_t p_sample =
        (uint32_t)(((uint64_t)ss->loss_cnt << 16) / ss->sent_cnt);
    if (p_sample > 65535U)
        p_sample = 65535U;

    /* Fast ~1 RTT EMA (3/4 + 1/4) for prompt DEC release */
    if (ss->p == 0)
        ss->p = p_sample;
    else
        ss->p = (ss->p * 3U + p_sample) >> 2;

    /* Slow ~4 RTT EMA (15/16 + 1/16) to resist wireless micro-blackouts */
    if (ss->p_ema == 0)
        ss->p_ema = p_sample;
    else
        ss->p_ema = (ss->p_ema * 15U + p_sample) >> 4;

    ss->sent_cnt = 0;
    ss->loss_cnt = 0;
}


/*
 * RTT Estimation (RFC 6298 style, Karn’s Algorithm)
 *
 * We need to konw the time from send to acked,
 * and estimate average time and tolrent timeout.
 *
 * All intermediate calculations use signed 32‑bit integers to avoid
 * wrap‑around when (abs_delta - rttvar) becomes negative.
 */
static void sscp_update_rtt(struct sscp_stream *s)
{
    uint32_t rtt_sample = s->cc_on_rtt(s); 
    if (s->srtt == 0) {
        s->srtt       = rtt_sample;
#if SSCP_RTO_FAST_BACKOFF
        s->rttvar     = rtt_sample >> 3;
#else
        s->rttvar     = rtt_sample >> 1;
#endif
        s->rtt_jitter = 0;
        s->rto        = s->srtt + (s->rttvar << 2);
        if (s->rto < SSCP_RTO_MIN) s->rto = SSCP_RTO_MIN;
        if (s->rto > SSCP_RTO_MAX) s->rto = SSCP_RTO_MAX;
        return;
    }

    int32_t delta = (int32_t)rtt_sample - (int32_t)s->srtt;

    s->srtt = s->srtt + (delta >> 3);  

    int32_t abs_delta = delta >= 0 ? delta : -delta;
    int32_t rttvar_i  = (int32_t)s->rttvar;
    int32_t diff      = abs_delta - rttvar_i;
    int32_t jitter_i  = (int32_t)s->rtt_jitter;

    rttvar_i = rttvar_i + (diff >> 2); 
    if (rttvar_i < 1) rttvar_i = 1;   

    s->rttvar     = (uint32_t)rttvar_i;
    s->rtt_jitter = (uint32_t)(jitter_i + ((abs_delta - jitter_i) >> 2));

    uint32_t rto = s->srtt + (s->rttvar << 2);
    if (rto < SSCP_RTO_MIN) rto = SSCP_RTO_MIN;
    if (rto > SSCP_RTO_MAX) rto = SSCP_RTO_MAX;
    s->rto = rto;
}

static inline void sscp_update_rtt_base(struct sscp_stream *ss)
{
    uint32_t rtt = ss->rtt_sample;
    if (rtt == 0)
        return;

    if (ss->rtt_base == 0) {
        ss->rtt_base = rtt;
#if SSCP_RTT_BASE_EXPIRE_MS > 0
        ss->rtt_base_ts = sscp_now_time();
#endif
        return;
    }

#if SSCP_RTT_BASE_EXPIRE_MS > 0
    {
        uint32_t now = sscp_now_time();
        if (rtt <= ss->rtt_base ||
            (uint32_t)(now - ss->rtt_base_ts) >=
                (uint32_t)(SSCP_RTT_BASE_EXPIRE_MS * (SSCP_TICK_SCALE))) {
            ss->rtt_base = rtt;
            ss->rtt_base_ts = now;
        }
    }
#else
    if (rtt < ss->rtt_base) {
        ss->rtt_base = rtt;
    }
#endif
}

static inline void sscp_enter_recovery(struct sscp_stream *ss)
{
    if (ss->fr_active)
        return;

    ss->fr_active = 1;
    ss->recover_seq = ss->snd_nxt;
    ss->pacing_gain_q16 = SSCP_GAIN_ONE_Q16;
    ss->pacing_next_tick = sscp_now_time();

    if (ss->cc_on_loss)
        ss->cc_on_loss(ss);
}

static uint16_t sscp_sack_build(struct sscp_stream *ss, uint8_t *out)
{
    uint32_t map[SSCP_SACK_MAX_WORDS];
    struct sscp_sack_ext ext;
    struct rb_node *n;
    struct sscp_buf *b;
    uint32_t base_id;
    uint32_t idx;
    uint32_t word;
    uint16_t map_words;
    uint16_t i;

    if (ss->rcv_buf_q.rb_node == NULL)
        return 0;

    memset(map, 0, sizeof(map));
    base_id = ss->rcv_pkt_nxt;
    map_words = 0;

    for (n = rb_first(&ss->rcv_buf_q); n != NULL; n = rb_next(n)) {
        b = container_of(n, struct sscp_buf, rb);
        if (SEQ_LT(b->pkt_id, base_id))
            continue;
        idx = b->pkt_id - base_id;
        if (idx >= SSCP_SACK_MAX_WORDS * 32U)
            break;
        word = idx >> 5;
        map[word] |= (1U << (idx & 31U));
        if ((uint16_t)(word + 1U) > map_words)
            map_words = (uint16_t)(word + 1U);
    }

    if (map_words == 0)
        return 0;

    ext.base_id = htonl(base_id);
    ext.map_words = htons(map_words);
    memcpy(out, &ext, sizeof(ext));
    for (i = 0; i < map_words; ++i) {
        word = htonl(map[i]);
        memcpy(out + sizeof(ext) + (size_t)i * sizeof(uint32_t),
               &word, sizeof(word));
    }

    return (uint16_t)(sizeof(ext) + (size_t)map_words * sizeof(uint32_t));
}

static int sscp_sack_decode(const struct sscp_buf *sb_ack,
                            uint32_t *base_id,
                            uint16_t *map_words,
                            uint32_t *map)
{
    const struct sscp_hdr *sh;
    struct sscp_sack_ext ext;
    const uint8_t *p;
    uint16_t ext_len;
    uint16_t words;
    uint16_t i;
    uint32_t word;

    if (!sb_ack || sb_ack->len < sizeof(*sh))
        return 0;

    sh = (const struct sscp_hdr *)sb_ack->data;
    if (!(sh->flags & SSCP_FLAG_SACK))
        return 0;

    ext_len = ntohs(sh->len);
    if (ext_len < sizeof(ext) ||
        sb_ack->len < sizeof(*sh) + (size_t)ext_len)
        return 0;

    p = sb_ack->data + sizeof(*sh);
    memcpy(&ext, p, sizeof(ext));
    words = ntohs(ext.map_words);
    if (words == 0 || words > SSCP_SACK_MAX_WORDS)
        return 0;
    if (ext_len != sizeof(ext) + (size_t)words * sizeof(uint32_t))
        return 0;

    p += sizeof(ext);
    for (i = 0; i < words; ++i) {
        memcpy(&word, p + (size_t)i * sizeof(uint32_t), sizeof(word));
        map[i] = ntohl(word);
    }

    *base_id = ntohl(ext.base_id);
    *map_words = words;
    return 1;
}

static int sscp_sack_highest_id(uint32_t base_id,
                                uint16_t map_words,
                                const uint32_t *map,
                                uint32_t max_id,
                                uint32_t *out_highest)
{
    uint32_t w;
    uint32_t word;
    uint32_t id;
    int bit;

    for (w = map_words; w > 0; --w) {
        word = map[w - 1U];
        if (word == 0)
            continue;
        for (bit = 31; bit >= 0; --bit) {
            if (!(word & (1U << (unsigned)bit)))
                continue;
            id = base_id + ((w - 1U) << 5) + (uint32_t)bit;
            if (SEQ_LEQ(id, max_id)) {
                *out_highest = id;
                return 1;
            }
        }
    }
    return 0;
}

static int sscp_sack_bit(uint32_t base_id,
                         uint16_t map_words,
                         const uint32_t *map,
                         uint32_t id)
{
    uint32_t idx;

    if (SEQ_LT(id, base_id))
        return 0;
    idx = id - base_id;
    if (idx >= (uint32_t)map_words * 32U)
        return 0;
    return (map[idx >> 5] & (1U << (idx & 31U))) != 0;
}

static int sscp_sack_can_retransmit(const struct sscp_stream *ss,
                                    const struct sscp_buf *sb,
                                    uint32_t now)
{
#if SSCP_SACK_RTX_COOL_ENABLE
    uint32_t cool;
    uint32_t lo;
    uint32_t hi;

    if (!sb->retransmitted)
        return 1;
    hi = ss->rto + SSCP_ACK_DELAY_MS;
    if (ss->srtt == 0) {
        cool = hi;
    } else {
        lo = ss->srtt + SSCP_ACK_DELAY_MS;
        cool = ss->srtt + (ss->rttvar << 1) + SSCP_ACK_DELAY_MS;
        if (cool < lo)
            cool = lo;
        if (cool > hi)
            cool = hi;
    }
    return SEQ_GEQ(now, sb->last_tx_time) &&
           (uint32_t)(now - sb->last_tx_time) >= cool;
#else
    (void)ss;
    (void)now;
    return !sb->retransmitted;
#endif
}

static int sscp_sack_mark_and_retransmit(struct sscp_stream *ss,
                                         uint32_t base_id,
                                         uint16_t map_words,
                                         const uint32_t *map,
                                         uint32_t highest_id)
{
    struct list_node *n;
    struct sscp_buf *sb;
    uint32_t payload_len;
    uint32_t now;
    int sent_frags;

    now = sscp_now_time();
    sent_frags = 0;
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        sb = container_of(n, struct sscp_buf, list);
        if (SEQ_GEQ(sb->seq, ss->snd_nxt))
            break;
        if (SEQ_GT(sb->pkt_id, highest_id))
            break;

#if SSCP_PROB_ADAPT_SPAN
        if (ss->rtt_echo_pkt_id != 0U && sb->pkt_id == ss->rtt_echo_pkt_id) {
            if (ss->cc_id == SSCP_CC_PROB &&
                !sb->retransmitted && !sb->tx_ambiguous && sb->tx_inflight > 0)
                sscp_prob_adapt_sample(ss, sb->tx_inflight);
            ss->rtt_echo_pkt_id = 0;
        }
#endif

        payload_len = (uint32_t)(sb->len - sizeof(struct sscp_hdr));
        if (sscp_sack_bit(base_id, map_words, map, sb->pkt_id)) {
            if (!sb->sacked) {
                sb->sacked = 1;
                ss->sacked_bytes += payload_len;
            }
            continue;
        }

        if (sb->sacked || sent_frags >= RETRANS_GAP_MAX)
            continue;
        if (!sscp_sack_can_retransmit(ss, sb, now))
            continue;
        if (sb->pkt_id != base_id && SEQ_LT(highest_id, sb->pkt_id + 3U))
            continue;

        sb->retransmitted = 1;
        ss->loss_cnt++;
        ss->rtx_cnt++;
        sscp_output_data(ss, sb);
        sent_frags++;
    }

    return sent_frags;
}

#if SSCP_RTO_LOSS_RECOVER_ENABLE
static int sscp_rto_continue(struct sscp_stream *ss)
{
    struct list_node *n;
    struct sscp_buf *sb;
    uint32_t limit;
    uint32_t sent;

    if (!ss->rto_active)
        return 0;
    if (SEQ_GEQ(ss->snd_una, ss->rto_recover_seq)) {
        ss->rto_active = 0;
        ss->rto_recover_seq = 0;
        return 0;
    }

    limit = ss->cwnd / (uint32_t)MSS;
    if (limit < 2U)
        limit = 2U;
    if (limit > 8U)
        limit = 8U;

    sent = 0;
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        sb = container_of(n, struct sscp_buf, list);
        if (SEQ_GEQ(sb->seq, ss->rto_recover_seq))
            break;
        if (sb->sacked || sb->retransmitted)
            continue;

        sb->retransmitted = 1;
        ss->loss_cnt++;
        ss->rtx_cnt++;
        sscp_output_data(ss, sb);
        sent++;
        if (sent >= limit)
            break;
    }

    return (int)sent;
}
#endif

static int sscp_handle_sack(struct sscp_stream *ss,
                            const struct sscp_buf *sb_ack)
{
    uint32_t map[SSCP_SACK_MAX_WORDS];
    uint32_t base_id;
    uint32_t highest_id;
    uint16_t map_words;
    struct sscp_buf *head;

    if (list_empty(&ss->snd_q))
        return 0;
    if (!sscp_sack_decode(sb_ack, &base_id, &map_words, map))
        return 0;
    if (!sscp_sack_highest_id(base_id, map_words, map,
                              ss->snd_pkt_seq, &highest_id))
        return 0;

    head = container_of(ss->snd_q.next, struct sscp_buf, list);
    if (SEQ_LT(highest_id, head->pkt_id))
        return 0;

    sscp_enter_recovery(ss);
    return sscp_sack_mark_and_retransmit(ss, base_id, map_words,
                                         map, highest_id);
}

/* 
 * An ACK tells us the peer has received data.
 * We update RTT from this sample and free sent buffers.
 * The ACK also reflects the peer’s congestion state.
 * Handle ACK: update RTT, free bufferr, run SB.
 */
static void sscp_process_ack(struct sscp_stream *ss,
                            struct sscp_buf *sb_ack,
                            uint32_t ack,
                            uint32_t wnd)
{
    uint32_t old_una;
    int rexmit_sent;

    if (SEQ_LT(ack, ss->snd_una) || SEQ_GT(ack, ss->snd_nxt))
        goto out;

    old_una = ss->snd_una;

    if (SEQ_GT(ack, old_una)) {
        uint32_t acked;
        uint32_t now;

        acked = ack - old_una;
        now = sscp_now_time();

        if (!ss->fr_active && !ss->timeout_count &&
            SEQ_GEQ(now, ss->pacing_next_tick)) {
            uint64_t g;

            g = (ss->pacing_work_sum_q32 + (1ULL << 15)) >> 16;
            if (ss->cc_id == SSCP_CC_PROB &&
                ss->cc_phase == SSCP_CC_PHASE_DEC) {
                if (g < (SSCP_GAIN_ONE_Q16 >> 1))
                    g = (SSCP_GAIN_ONE_Q16 >> 1);
                if (g > SSCP_GAIN_ONE_Q16)
                    g = SSCP_GAIN_ONE_Q16;
            } else {
                uint64_t g_max = (ss->cc_id == SSCP_CC_PROB &&
                                  ss->cwnd >= ss->ssthresh)
                    ? ((uint64_t)SSCP_GAIN_ONE_Q16 * 5U / 4U)
                    : ((uint64_t)SSCP_GAIN_ONE_Q16 << 1);
                if (g < SSCP_GAIN_ONE_Q16)
                    g = SSCP_GAIN_ONE_Q16;
                if (ss->cc_id == SSCP_CC_PROB && g > g_max)
                    g = g_max;
            }
            ss->pacing_gain_q16 = (uint32_t)g;
            ss->pacing_next_tick = now + ss->srtt;
        }

        sscp_update_loss(ss);

        if (ss->fr_active &&
            SEQ_GEQ(ack, ss->recover_seq)) {
            ss->fr_active = 0;
            ss->recover_seq = 0;
        }

        /*
         * RFC 5681 Sec 3.2 / RFC 6675 Sec 5: partial ACKs within a recovery
         * episode (ack < recover_seq) must not trigger normal cwnd growth
         * for loss-based CCAs; PROB adapts continuously from delay/loss.
         */
        if ((!ss->fr_active || ss->cc_id == SSCP_CC_PROB) && ss->cc_on_ack)
            ss->cc_on_ack(ss, acked);

        ss->rto_recovery = 0;
    }

    ss->snd_una = ack;
    ss->snd_wnd = wnd;

    if (ss->rto == SSCP_RTO_MAX) {
        ss->rto_recovery++;
    }

    sscp_snd_buf_free(ss, ack);

    rexmit_sent = sscp_handle_sack(ss, sb_ack);

    // New data ACKed
    if (SEQ_GT(ss->snd_una, old_una)) {
#if SSCP_RTO_LOSS_RECOVER_ENABLE
        rexmit_sent += sscp_rto_continue(ss);
#endif
        ss->timeout_count = 0;
        ss->dup_acks = 0;

        sscp_timer_delete(&ss->t_retrans);
        if (ss->snd_una != ss->snd_nxt) {
            sscp_timer_create(&ss->t_retrans,
                             sscp_timer_retrans_cb,
                             ss,
                             ss->rto);
        }

        goto out;
    }

    // No new ACK: dupACK path
    if (SEQ_LT(ss->snd_una, ss->snd_nxt)) {
        if (ss->dup_acks < UINT8_MAX)
            ss->dup_acks++;

        if (ss->dup_acks >= 3 && !ss->fr_active) {
            sscp_enter_recovery(ss);
            rexmit_sent += sscp_retransmit(ss);
            ss->dup_acks = 0;
        }
    }

    if (rexmit_sent > 0) {
        sscp_timer_delete(&ss->t_retrans);

        if (ss->snd_una != ss->snd_nxt) {
            sscp_timer_create(&ss->t_retrans,
                             sscp_timer_retrans_cb,
                             ss,
                             ss->rto);
        }
    }

out:
    if (!list_empty(&ss->snd_q))
        sscp_output(ss);
    else if (ss->close_pending)
        sscp_send_fin(ss);
}

/*
 *If we send data or ping, return ack.
 */
static void sscp_output_ack(struct sscp_stream *ss, struct sscp_hdr *data_sh)
{
    uint8_t pkt[sizeof(struct sscp_hdr) + sizeof(struct sscp_sack_ext) +
                SSCP_SACK_MAX_WORDS * sizeof(uint32_t)];
    struct sscp_hdr *sh;
    uint16_t ext_len;
    size_t total_len;

    sh = (struct sscp_hdr *)pkt;
    memset(sh, 0, sizeof(*sh));

    sh->seq = htonl(ss->snd_nxt);
    sh->ack = htonl(ss->rcv_nxt);
    sh->wnd = htonl(ss->rcv_wnd);
    sh->flags = SSCP_FLAG_ACK;
    sh->fd = ss->dst_fd;
    if (data_sh && data_sh->time_val) {
        sh->time_val = data_sh->time_val;
        sh->pkt_id = data_sh->pkt_id;
    }
    ss->ack_pending = 0;
    ss->ack_echo_time = 0;
    ss->ack_echo_pkt_id = 0;
    ss->ack_recv_time = 0;
    sscp_timer_delete(&ss->t_ack);

    ext_len = sscp_sack_build(ss, pkt + sizeof(*sh));
    if (ext_len > 0) {
        sh->flags |= SSCP_FLAG_SACK;
        sh->len = htons(ext_len);
    }

    total_len = sizeof(*sh) + ext_len;
    sh->cksum = in_checksum(pkt, total_len);

    sscp_debug_dump_tx("ACK", pkt, total_len);
    sscp_dump_hdr(ss, "ACK", sh);
    ss->st_class->send(ss->st_class->user, pkt, total_len);
}

/* Build a transmit-ready packet for this fragment.
 * sb->data holds only payload; every send needs a fresh header.
 * Fragments may start at any offset, so we must assemble [hdr][payload].
 * sb->data is persistent state and must not be modified in-place.
 */
static void sscp_output_data(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_hdr *hdr;
    uint32_t now;

    hdr = (struct sscp_hdr *)sb->data;
    now = sscp_now_time();

    hdr->seq    = htonl(sb->seq);
    hdr->ack    = htonl(ss->rcv_nxt);
    hdr->pkt_id = htonl(sb->pkt_id);
    hdr->wnd    = htonl(ss->rcv_wnd);
    hdr->len    = htons((uint16_t)(sb->len - sizeof(struct sscp_hdr)));
    hdr->flags  = SSCP_FLAG_DATA;
    hdr->fd     = ss->dst_fd;
    hdr->time_val = htonl(now);
    sb->last_tx_time = now;
    if (sb->retransmitted || sb->tx_inflight > 0) {
        sb->tx_ambiguous = 1;
        sb->tx_inflight = 0;
    } else if (!sb->tx_ambiguous) {
        uint32_t fl = SEQ_GT(ss->snd_nxt, ss->snd_una) ? (ss->snd_nxt - ss->snd_una) : 0U;
        sb->tx_inflight = fl + (uint32_t)(sb->len - sizeof(struct sscp_hdr));
    }

    hdr->cksum = 0;
    hdr->cksum = in_checksum(sb->data, sb->len);

    sscp_debug_dump_tx("DATA", sb->data, sb->len);
    sscp_dump_hdr(ss, "DATA", hdr);
    ss->st_class->send(ss->st_class->user, sb->data, sb->len);

    ss->packet_count++;
    ss->packet_bytes += sb->len - sizeof(struct sscp_hdr);
    ss->sent_cnt++;
}

static uint64_t sscp_pacing_time(struct sscp_stream *ss, uint32_t frag_len)
{
    uint32_t rtt;
    uint32_t gain_q16;
    uint64_t pacing_time;
    uint64_t reciprocal_q32;

    if (!ss->srtt)
        return (uint64_t)SSCP_TICK_SCALE << SSCP_PACING_SHIFT;

    rtt = ss->srtt + min(ss->rtt_jitter >> 1, ss->srtt >> 2);
    gain_q16 = ss->pacing_gain_q16;
    reciprocal_q32 = (uint64_t)SSCP_GAIN_ONE_Q16 << SSCP_PACING_SHIFT;
    reciprocal_q32 /= gain_q16;

    pacing_time = ((uint64_t)frag_len * rtt * reciprocal_q32) / ss->cwnd;

    return pacing_time;
}

/*
 * The packet preceding `schedule_next` is the last pacing scheduling packet, 
 * while `pacing_next` is the first pacing scheduling packet to be sent.
 */
static void sscp_output_to_pacing(struct sscp_stream *ss, uint32_t available)
{
    uint32_t now;

    now = sscp_now_time();
    if (SEQ_LT((uint32_t)(ss->pacing_next_time >> SSCP_PACING_SHIFT), now)) {
        ss->pacing_next_time = (uint64_t)now << SSCP_PACING_SHIFT;
        /* RFC 9438 Sec 4.8 / Linux CA_EVENT_TX_START: reset epoch after idle. */
        if (ss->snd_una == ss->snd_nxt)
            ss->cubic_epoch_start = 0;
    }
    while (ss->schedule_next) {
        struct sscp_buf *sb;
        struct list_node *next;
        uint32_t frag_len;

        sb = ss->schedule_next;
        next = sb->list.next;
        frag_len = sb->len - sizeof(struct sscp_hdr);

        if (frag_len > available)
            break;

        //Maybe data sent all, so we need to check it.
        if (!ss->pacing_next) {
            ss->pacing_next = sb;
        }

        sb->pacing_work_q32 = ss->cc_pacing_work(ss, frag_len);
        ss->pacing_work_sum_q32 += sb->pacing_work_q32;

        sb->sent_time = ss->pacing_next_time;
        ss->pacing_next_time += sscp_pacing_time(ss, frag_len);

        if (next == &ss->snd_q) {
            ss->schedule_next = NULL;
        } else {
            ss->schedule_next = container_of(next, struct sscp_buf, list);
        }

        available -= frag_len;
    }
}

static void sscp_pacing_arm_timer(struct sscp_stream *ss)
{
    uint32_t now, due, timeout;

    if (!ss->pacing_next) {
        sscp_timer_delete(&ss->t_pacing);
        return;
    }

    now = sscp_now_time();
    due = (uint32_t)(ss->pacing_next->sent_time >> SSCP_PACING_SHIFT);
    timeout = SEQ_GT(due, now) ? (due - now) : 1U;

    if (ss->t_pacing.active && ss->t_pacing.expire == now + timeout)
        return;

    sscp_timer_create(&ss->t_pacing,
                     sscp_pacing_timer_cb,
                     ss,
                     timeout);
}

static int sscp_output(struct sscp_stream *ss)
{
    uint32_t raw_flight;
    uint32_t pipe;
    uint32_t avail;

    if (!ss->schedule_next)
        return 0;

    raw_flight = ss->schedule_next->seq - ss->snd_una;
    pipe = raw_flight > ss->sacked_bytes ? (raw_flight - ss->sacked_bytes) : 0;

    if (ss->snd_wnd <= raw_flight || ss->cwnd <= pipe)
        return 0;

    avail = min(ss->snd_wnd - raw_flight, ss->cwnd - pipe);
    sscp_output_to_pacing(ss, avail);
    sscp_pacing_send_due(ss);

    sscp_pacing_arm_timer(ss);

    return 0;
}

static void sscp_pacing_send_due(struct sscp_stream *ss)
{
    uint32_t now;
    uint8_t sent_any = 0;

    now = sscp_now_time();

    while (ss->pacing_next &&
           SEQ_LEQ((uint32_t)(ss->pacing_next->sent_time >> SSCP_PACING_SHIFT), now)) {
        struct sscp_buf *sb = ss->pacing_next;
        struct list_node *next = sb->list.next;
        uint32_t frag_len =
            sb->len - sizeof(struct sscp_hdr);
        uint32_t end_seq = sb->seq + frag_len;

        sscp_output_data(ss, sb);

        if (SEQ_GT(end_seq, ss->snd_nxt))
            ss->snd_nxt = end_seq;

        if (next == &ss->snd_q) {
            ss->pacing_next = NULL;
        } else {
            struct sscp_buf *next_buf =
                container_of(next,
                             struct sscp_buf,
                             list);

            if (next_buf == ss->schedule_next)
                ss->pacing_next = NULL;
            else
                ss->pacing_next = next_buf;
        }

        sent_any = 1;
    }

    if (sent_any &&
        !ss->t_retrans.active &&
        ss->snd_una != ss->snd_nxt) {
        sscp_timer_create(&ss->t_retrans,
                         sscp_timer_retrans_cb,
                         ss,
                         ss->rto);
    }
}

static void sscp_pacing_timer_cb(void *arg)
{
    struct sscp_stream *ss = arg;

    sscp_pacing_send_due(ss);

    if (ss->pacing_next) {
        sscp_pacing_arm_timer(ss);
    } else {
        sscp_output(ss);
    }
}

static void sscp_start_handshake(struct sscp_stream *ss, int state)
{
    ss->state = state;
    ss->iss = random32();
    ss->snd_seq_q = ss->iss;
    ss->snd_una = ss->iss;
    ss->snd_nxt = ss->iss;
    ss->hs_tx_time = sscp_now_time();
    sscp_output_ctrl(ss);
}

int sscp_connect(int fd, uint32_t cookie, const void *data, size_t len)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    uint32_t first_mss;
    int rc;

    if (!ss || ss->state != SSCP_CLOSED || (len && !data))
        return -1;

    ss->cookie = cookie;
    if (!len) {
        sscp_start_handshake(ss, SSCP_SYN_SENT);
        return 0;
    }

    ss->iss = random32();
    ss->snd_seq_q = ss->iss;
    ss->snd_una = ss->iss;
    ss->snd_nxt = ss->iss;
    first_mss = MSS;
    if (cookie)
        first_mss = MSS - sizeof(cookie);
    rc = sscp_enqueue(ss, data, len, first_mss);
    if (rc != 0)
        return rc;

    ss->state = SSCP_SYN_SENT;
    ss->hs_tx_time = sscp_now_time();
    sscp_output_ctrl(ss);
    return 0;
}

/*Copy or not copy, this is a question.
* Just enqueue.
*/
int sscp_send(int fd, void *buf, size_t len)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    if (!ss) return -1;
    if (ss->state != SSCP_ESTABLISHED || ss->close_pending) return -1;
    if (!len) return 0;
    if (!buf) return -1;

    uint32_t flight = ss->snd_nxt - ss->snd_una;
    uint32_t win = ss->snd_wnd;
    if (flight >= win) return SSCP_ERR_NOBUF;

    int rc = sscp_enqueue(ss, buf, len, (uint32_t)MSS);
    if (rc != 0)
        return rc;

    sscp_output(ss);
    return 0;
}

static int sscp_enqueue(struct sscp_stream *ss, const void *buf, size_t len,
                        uint32_t first_mss)
{
    struct list_node pending;
    size_t off = 0;
    size_t required = 0;
    int err = 0;

    if (len > SEND_MEM_MAX - ss->snd_wmem)
        return SSCP_ERR_NOBUF;

    list_node_init(&pending);
    while (off < len) {
        uint32_t seg_max = MSS;
        uint32_t frag;
        uint32_t total;
        struct sscp_buf *sb;

        if (off == 0)
            seg_max = first_mss;
        frag = (uint32_t)min(len - off, (size_t)seg_max);
        total = sizeof(struct sscp_buf) + sizeof(struct sscp_hdr) + frag;
        if (total > SEND_MEM_MAX - ss->snd_wmem - required) {
            err = SSCP_ERR_NOBUF;
            goto free;
        }

        sb = sscp_buf_alloc(total);
        if (!sb) {
            err = SSCP_ERR_NOMEM;
            goto free;
        }

        sb->len = sizeof(struct sscp_hdr) + frag;
        sb->seq = ss->snd_seq_q + (uint32_t)off;
        sb->pacing_work_q32 = 0;
        sb->dir = SSCP_DIR_SEND;
        sb->retransmitted = 0;
        sb->tx_ambiguous = 0;
        sb->tx_inflight = 0;

        memcpy(sb->data + sizeof(struct sscp_hdr), (const uint8_t *)buf + off, frag);
        queue_enqueue(&pending, &sb->list);
        required += total;
        off += frag;
    }

    while (!list_empty(&pending)) {
        struct sscp_buf *sb = container_of(pending.next, struct sscp_buf, list);
        list_remove(&sb->list);
        sb->pkt_id = ++ss->snd_pkt_seq;
        queue_enqueue(&ss->snd_q, &sb->list);
        ss->snd_q_count++;
        if (!ss->schedule_next)
            ss->schedule_next = sb;
    }

    ss->snd_seq_q += (uint32_t)len;
    ss->snd_wmem += (uint32_t)required;
    return 0;

free:
    while (!list_empty(&pending)) {
        struct sscp_buf *p = container_of(pending.next, struct sscp_buf, list);
        list_remove(&p->list);
        sscp_free(p);
    }
    return err;
}

static void sscp_process_fin(struct sscp_stream *ss, struct sscp_hdr *sh)
{
    if (!SEQ_EQ(ntohl(sh->seq), ss->rcv_nxt)) {
        sscp_output_ack(ss, NULL);
        return;
    }

    ss->rcv_nxt++;
    sscp_output_ack(ss, NULL);
    if (ss->state == SSCP_ESTABLISHED)
        sscp_start_close(ss, SSCP_LAST_ACK);
    else
        ss->state = SSCP_LAST_ACK;
}

static void sscp_hs_rtt_sample(struct sscp_stream *ss)
{
    uint32_t now;

    if (ss->retry || ss->srtt)
        return;
    now = sscp_now_time();
    ss->rtt_sample = 1U;
    if (SEQ_GT(now, ss->hs_tx_time))
        ss->rtt_sample = now - ss->hs_tx_time;
    sscp_update_rtt_base(ss);
    sscp_update_rtt(ss);
}

static void sscp_syn_sent_process(struct sscp_stream *ss, struct sscp_buf *sb, uint32_t ack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    struct sscp_buf *sb0;
    uint32_t early_end = ss->snd_una;
    uint32_t cookie;

    if (ss->cookie && !list_empty(&ss->snd_q)) {
        sb0 = container_of(ss->snd_q.next, struct sscp_buf, list);
        early_end = sb0->seq + (uint32_t)(sb0->len - sizeof(struct sscp_hdr));
    }

    switch (sh->flags) {
    case SSCP_FLAG_CONNECT_ACK:
        if (sb->len != sizeof(*sh) + sizeof(uint32_t))
            goto free;
        if (!SEQ_EQ(ack, ss->snd_una) && !SEQ_EQ(ack, early_end))
            goto free;
        memcpy(&cookie, sb->data + sizeof(*sh), sizeof(cookie));
        ss->cookie = ntohl(cookie);
        break;

    case SSCP_FLAG_DATA:
        if (SEQ_EQ(early_end, ss->snd_una))
            goto free;
        if (!SEQ_EQ(ack, early_end) || ntohl(sh->pkt_id) != 1U)
            goto free;
        break;

    default:
        goto free;
    }

    sscp_hs_rtt_sample(ss);
    sscp_timer_delete(&ss->t_retrans);
    ss->retry = 0;
    ss->irs = ntohl(sh->seq);
    ss->rcv_nxt = ss->irs;
    ss->snd_wnd = ntohl(sh->wnd);
    ss->state = SSCP_ESTABLISHED;
    sscp_timer_create(&ss->t_persist, sscp_timer_persist_cb, ss, PERSIST_INTERVAL);

    if (SEQ_GT(ack, ss->snd_una)) {
        sscp_snd_buf_free(ss, ack);
        ss->snd_una = ack;
        ss->snd_nxt = ack;
    }

    ss->schedule_next = NULL;
    if (!list_empty(&ss->snd_q)) {
        ss->schedule_next = container_of(ss->snd_q.next, struct sscp_buf, list);
        sscp_output(ss);
    }

    if (sh->flags == SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }
    if (list_empty(&ss->snd_q))
        sscp_output_ack(ss, NULL);
free:
    sscp_buf_free(ss, sb);
}

static void sscp_syn_process(struct sscp_stream *ss, struct sscp_buf *sb, uint32_t ack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    uint16_t expected = SSCP_FLAG_ACK | SSCP_FLAG_DATA;

    if (ss->state == SSCP_SYN_SENT) {
        sscp_syn_sent_process(ss, sb, ack);
        return;
    }

    if (ss->state == SSCP_SYN_RECV && sh->flags == SSCP_FLAG_CONNECT &&
        SEQ_EQ(ntohl(sh->seq), ss->irs)) {
        if (!ss->retry) ss->retry = 1;
        sscp_output_ctrl(ss);
        goto free;
    }

    if (!(sh->flags & expected) || !SEQ_EQ(ack, ss->snd_nxt))
        goto free;

    sscp_hs_rtt_sample(ss);
    sscp_ctrl_ack(ss, ack);
    ss->snd_wnd = ntohl(sh->wnd);
    ss->state = SSCP_ESTABLISHED;
    sscp_timer_create(&ss->t_persist, sscp_timer_persist_cb, ss, PERSIST_INTERVAL);

    if (sh->flags & SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }
    if (sh->flags & SSCP_FLAG_FIN)
        sscp_process_fin(ss, sh);
free:
    sscp_buf_free(ss, sb);
}

/* Process ACK/PING first to update send state immediately.
 * FIN consumes one sequence number and must be acknowledged reliably.
 * DATA is delivered or buffered according to rcv_nxt.
 * Any unhandled packet is freed after state‑specific processing.
 */
static void sscp_est_process(struct sscp_stream *ss,
                            struct sscp_buf *sb,
                            uint32_t ack,
                            uint32_t wnd)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    if (sh->flags == SSCP_FLAG_CONNECT) {
        if (SEQ_EQ(ntohl(sh->seq), ss->irs))
            sscp_output_hs(ss, SSCP_FLAG_CONNECT_ACK, 0, NULL, 0);
        sscp_buf_free(ss, sb);
        return;
    }

    if (sh->flags == SSCP_FLAG_CONNECT_ACK) {
        if (ntohl(sh->seq) == ss->irs)
            sscp_output_ack(ss, NULL);

        sscp_buf_free(ss, sb);
        return;
    }

    if (ss->state == SSCP_FIN_WAIT || ss->state == SSCP_LAST_ACK) {
        if ((sh->flags & SSCP_FLAG_ACK) && ss->t_retrans.active)
            sscp_ctrl_ack(ss, ack);
    } else if (sh->flags & SSCP_FLAG_ACK) {
        /*
         * Only a pure ACK (with or without optional SACK) carries an echoed
         * DATA timestamp.
         *
         * FIN|ACK and other control packets do not carry an RTT echo.
         * Reading their time_val would interpret an unrelated or
         * uninitialized value as a send timestamp and could make the
         * unsigned subtraction wrap to a value near UINT32_MAX.
         */
        ss->rtt_updated = 0;
        ss->rtt_echo_pkt_id = 0;
        if ((sh->flags & ~SSCP_FLAG_SACK) == SSCP_FLAG_ACK) {
            uint32_t time_val = ntohl(sh->time_val);

            if (time_val) {
                uint32_t now = sscp_now_time();
                uint32_t sample = SEQ_GT(now, time_val) ? (now - time_val) : 1U;

                /* Discard absurd samples (e.g., OS sleep/suspend clock jumps > 30 s) */
                if (sample <= (30000U * SSCP_TICK_SCALE)) {
                    ss->rtt_sample = sample;
                    sscp_update_rtt_base(ss);
                    sscp_update_rtt(ss);
#if SSCP_PROB_ADAPT_SPAN
                    if (ss->cc_id == SSCP_CC_PROB) {
                        uint32_t echo_id = ntohl(sh->pkt_id);
                        if (echo_id != 0U) {
                            ss->rtt_updated = 1;
                            ss->rtt_echo_pkt_id = echo_id;
                        } else {
                            ss->rtt_updated = 2;
                        }
                    }
#endif
                }
            }
        }

        sscp_process_ack(ss, sb, ack, wnd);
    }

    if (sh->flags & SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }

    if (sh->flags & SSCP_FLAG_PING) {
        sscp_output_ack(ss, NULL);
    }

    if (sh->flags & SSCP_FLAG_FIN)
        sscp_process_fin(ss, sh);

    sscp_buf_free(ss, sb);
    if (ss->state == SSCP_LAST_ACK && !ss->t_retrans.active) {
        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
    }
}

static int sscp_accept_early(struct sscp_stream *ss, struct sscp_hdr *sh,
                             const uint8_t *data, size_t len)
{
    uint32_t total = (uint32_t)(sizeof(struct sscp_buf) + sizeof(*sh) + len);
    struct sscp_buf *sb;

    if (len > ss->rcv_wnd || ss->rcv_wmem + total > RECV_MEM_MAX)
        return -1;
    sb = sscp_buf_alloc(total);
    if (!sb) return -1;

    ss->rcv_wmem += total;
    sb->len = sizeof(*sh) + len;
    sb->seq = ss->irs;
    sb->pkt_id = ntohl(sh->pkt_id);
    sb->dir = SSCP_DIR_INPUT;
    memcpy(sb->data + sizeof(*sh), data, len);

    queue_enqueue(&ss->rcv_data_q, &sb->list);
    ss->rcv_nxt += (uint32_t)len;
    if (SEQ_GEQ(sb->pkt_id, ss->rcv_pkt_nxt))
        ss->rcv_pkt_nxt = sb->pkt_id + 1U;
    ss->sb_cc += (uint32_t)len;
    sscp_update_rcv_wnd(ss);
    return 0;
}

static void sscp_accept_connect(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    size_t hs_len = sizeof(*sh) + sizeof(uint32_t);
    size_t early_len;
    uint32_t cookie;

    if (sb->len < hs_len || sh->flags != SSCP_FLAG_CONNECT)
        goto free;

    ss->irs = ntohl(sh->seq);
    ss->rcv_nxt = ss->irs;
    ss->snd_wnd = ntohl(sh->wnd);
    ss->cookie = sscp_cookie_gen(ss->peer);
    memcpy(&cookie, sb->data + sizeof(*sh), sizeof(cookie));
    early_len = sb->len - hs_len;

    if (ntohl(cookie) != ss->cookie ||
        (early_len && sscp_accept_early(ss, sh, sb->data + hs_len, early_len))) {
        sscp_start_handshake(ss, SSCP_SYN_RECV);
        goto free;
    }

    ss->state = SSCP_ESTABLISHED;
    ss->iss = random32();
    ss->snd_seq_q = ss->iss;
    ss->snd_una = ss->iss;
    ss->snd_nxt = ss->iss;
    sscp_output_hs(ss, SSCP_FLAG_CONNECT_ACK, 0, NULL, 0);
    sscp_timer_create(&ss->t_persist, sscp_timer_persist_cb, ss, PERSIST_INTERVAL);
free:
    sscp_buf_free(ss, sb);
}

/*
*Copy or not copy, this is a question.
*We need record all data, then update keeplive
*/
int sscp_input(void *ctx, void *buf, size_t len)
{
    struct sscp_buf *sb;
    struct sscp_hdr *sh;
    struct sscp_stream *ss;
    uint32_t total;

    if (!buf || len < sizeof(struct sscp_hdr) || len > MTU)
        return SSCP_ERR_GENERIC;

    sscp_debug_dump_rx(buf, len);

    sh = (struct sscp_hdr *)buf;
    if (ntohs(sh->len) != len - sizeof(struct sscp_hdr))
        return SSCP_ERR_GENERIC;

    uint16_t calc = in_checksum(buf, len);
    if (calc != 0) return -1;

    uint32_t ack = ntohl(sh->ack);
    uint32_t wnd = ntohl(sh->wnd);

    ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)sh->fd);
    if (!ss) return -1;

    total = sizeof(struct sscp_buf) + len;
    if (ss->rcv_wmem + total > RECV_MEM_MAX)
        return SSCP_ERR_NOBUF;

    sb = sscp_buf_alloc(total);
    if (!sb) return SSCP_ERR_NOMEM;

    ss->rcv_wmem += total;
    ss->last_active = sscp_now_time();
    ss->idle_failures = 0;

    memcpy(sb->data, buf, len);
    sb->len = len;
    sb->dir = SSCP_DIR_INPUT;

    switch (ss->state) {
    case SSCP_CLOSED:
        sscp_accept_connect(ss, sb);
        break;
    case SSCP_SYN_SENT:
    case SSCP_SYN_RECV:
        sscp_syn_process(ss, sb, ack);
        break;
    case SSCP_ESTABLISHED:
    case SSCP_FIN_WAIT:
    case SSCP_LAST_ACK:
        sscp_est_process(ss, sb, ack, wnd);
        break;
    default:
        sscp_buf_free(ss, sb);
        break;
    }

    return 0;
}

/*
* We need to close all in all state.
*/
void sscp_close(int fd)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    if (!ss) return;

    switch (ss->state) {
    case SSCP_ESTABLISHED:
        if (!ss->close_pending)
            sscp_start_close(ss, SSCP_FIN_WAIT);
        break;
    case SSCP_CLOSED:
    case SSCP_SYN_SENT:
    case SSCP_SYN_RECV:
        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        break;
    }
}

/*
*Get data from rcv_data_q, update sb_cc and wnd.
*If we are zeor wnd, must update.
*/
int sscp_recv(int fd, void *buf, size_t len)
{
    struct sscp_stream *s = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    if (!s) return -1;

    uint8_t *dst = buf;
    size_t copied = 0;

    while (copied < len && !list_empty(&s->rcv_data_q)) {

        struct list_node *n = s->rcv_data_q.next;
        struct sscp_buf *sb = container_of(n, struct sscp_buf, list);

        uint32_t total_payload = sb->len - sizeof(struct sscp_hdr);
        uint32_t payload_len   = total_payload - sb->payload_off;

        uint32_t take = (uint32_t)min(len - copied, payload_len);
        uint8_t *payload = sb->data + sizeof(struct sscp_hdr) + sb->payload_off;

        memcpy(dst + copied, payload, take);
        copied += take;

        if (take == payload_len) {
            list_remove(n);
            sscp_buf_free(s, sb);
        } else {
            sb->payload_off += take;
        }
    }

    if (copied > s->sb_cc) {
        s->sb_cc = 0;
    } else {
        s->sb_cc -= copied;
    }

    uint32_t old_wnd = s->rcv_wnd;
    sscp_update_rcv_wnd(s);

    if (old_wnd == 0 && s->rcv_wnd > 0) {
        sscp_output_ack(s, NULL);
    }

    return copied;
}

int sscp_is_closed(int fd)
{
    struct sscp_stream *ss =
        hashmap_get(&sscp_stream_map,
                    (void *)(uintptr_t)fd);

    return ss == NULL || ss->state == SSCP_CLOSED;
}


#include <math.h>
//if you want to know why, please see docs.

/*
 * Hysteresis boundaries:
 *
 * q_low  = 2/5 = 0.4
 * q_high = 3/5 = 0.6
 *
 * 65535 is exactly divisible by 5.
 */
#define SSCP_Q_LOW_U16   ((uint16_t)26214U)
#define SSCP_Q_HIGH_U16  ((uint16_t)39321U)
#define SSCP_Q_HIGH_F    (0.6f)

#define SSCP_PROB_C_INC      (1.0f)
#define SSCP_PROB_BETA_DEC   (0.30f)
#define SSCP_PROB_BETA_P     (10.14f)
#define SSCP_PROB_JITTER_K   (1.5f)

/*
 * logit(0.4) = -ln(1.5) ~= -0.405465108  -> Q16.16: -26573
 * logit(0.6) - logit(0.4) = 2*ln(1.5) ~= 0.810930216 -> Q16.16: 53145
 * Default calibration (span = 24 ms): d_L = 6 ms (q=0.4), d_H = 30 ms (q=0.6):
 *   beta_d = 0.033789 / ms -> Q16.16: 2214
 *   gamma  = -0.608198     -> Q16.16: -39859
 */
#define SSCP_LOGIT_04_Q16             ((int32_t)-26573)
#define SSCP_LOGIT_46_SPAN_Q16        ((uint32_t)53145U)
#define SSCP_PROB_BETA_DEFAULT_Q16    ((int32_t)2214)
#define SSCP_PROB_GAMMA_DEFAULT_Q16   ((int32_t)-39859)

#define Q16_ONE   (1 << 16)
#define Q16_INT(x) ((int32_t)((x) << 16))
#define Q16_FLOAT(x) ((int32_t)((x) * 65536.0f))
#define Q16(x) ((int32_t)((x) << 16))

#define NEG20       Q16(-20)
#define POS20       Q16(20)

static inline uint16_t logistic(int32_t z)
{
    float zf = (float)z / 65536.0f;

    if (zf > 20.0f) zf = 20.0f;
    if (zf < -20.0f) zf = -20.0f;

    float qf = 1.0f / (1.0f + expf(-zf));

    uint16_t q = (uint16_t)(qf * 65535.0f);

    return q;
}

#define SSCP_PROB_Q16_ONE       ((uint32_t)65536U)

/*
 * Configure Schmitt-trigger delay band [d_L, d_H] mapped to [q_L=0.4, q_H=0.6]:
 *   d_L = max(1, rtt_span_ms / 4), d_H = d_L + rtt_span_ms.
 * Passing rtt_span_ms = 16 yields the canonical (d_L = 4 ms, d_H = 20 ms),
 * gamma = -0.6082, beta_d = 0.050683 / ms.
 * loss_q16 is retained in the signature for API compatibility.
 */
int sscp_prob_configure(struct sscp_stream *ss,
                        uint32_t rtt_span_ms,
                        uint32_t loss_q16)
{
    uint64_t d_low_ms;
    uint64_t beta_q16;
    int64_t gamma_q16;

    if (!ss)
        return SSCP_ERR_GENERIC;

    if (rtt_span_ms == 0)
        return SSCP_ERR_GENERIC;

    if (loss_q16 > SSCP_PROB_Q16_ONE)
        return SSCP_ERR_GENERIC;

    (void)loss_q16;
    d_low_ms = (uint64_t)(rtt_span_ms >> 2);
    if (d_low_ms == 0)
        d_low_ms = 1;

    if (d_low_ms + (uint64_t)rtt_span_ms > (uint64_t)(INT32_MAX >> 16))
        return SSCP_ERR_GENERIC;

    beta_q16 =
        ((uint64_t)SSCP_LOGIT_46_SPAN_Q16 +
         (uint64_t)rtt_span_ms / 2U) /
        (uint64_t)rtt_span_ms;

    if (beta_q16 == 0)
        beta_q16 = 1;

    if (beta_q16 > (uint64_t)INT32_MAX)
        return SSCP_ERR_GENERIC;

    gamma_q16 =
        (int64_t)SSCP_LOGIT_04_Q16 -
        (int64_t)beta_q16 *
        (int64_t)d_low_ms;

    if (gamma_q16 < INT32_MIN ||
        gamma_q16 > INT32_MAX) {
        return SSCP_ERR_GENERIC;
    }

    ss->prob_beta_q16 = (int32_t)beta_q16;
    ss->prob_gamma_q16 = (int32_t)gamma_q16;
    ss->prob_span_ms = (float)rtt_span_ms;
    ss->prob_last_pk = 0.0f;
    ss->prob_adapt_next_ts = 0;
    ss->prob_a_n = 0;
    ss->prob_a_mf = ss->prob_a_mr = ss->prob_a_m2f = ss->prob_a_m2r = 0.0;
    ss->prob_a_cfr = ss->prob_a_mr0 = 0.0;

    ss->cong_q = logistic(ss->prob_gamma_q16);
    ss->cong_q_ema = ss->cong_q;
    ss->cong_q_delay = ss->cong_q;
    ss->z = ss->prob_gamma_q16;
    ss->cc_phase = SSCP_CC_PHASE_INC;
    ss->prob_dec_until = 0;

    return 0;
}

#if SSCP_PROB_ADAPT_SPAN
#define SSCP_PROB_ALPHA0        (0.125)
#define SSCP_PROB_UPD_RTTS      (25U)
#define SSCP_PROB_MIN_SAMPLES   (10U)

static void sscp_prob_adapt_sample(struct sscp_stream *ss, uint32_t tx_inflight)
{
    uint32_t now;
    double scale = (double)SSCP_TICK_SCALE;
    double f_mss, r_ms, r0_ms, inv_n, df, dr;

    if (ss->rtt_sample == 0 || ss->rtt_base == 0 || ss->state != SSCP_ESTABLISHED)
        return;

    now = sscp_now_time();
    if (ss->prob_adapt_next_ts == 0) {
        uint32_t r0_ticks = ss->rtt_base;
        uint32_t win_ticks = r0_ticks * SSCP_PROB_UPD_RTTS;
        uint32_t off_ticks = r0_ticks * 15U + (win_ticks > 0 ? (random32() % win_ticks) : 0U);
        ss->prob_adapt_next_ts = now + off_ticks;
    }

    f_mss = (double)tx_inflight / (double)MSS;
    r_ms  = (double)ss->rtt_sample / scale;
    r0_ms = (double)ss->rtt_base / scale;

    ss->prob_a_n++;
    inv_n = 1.0 / (double)ss->prob_a_n;
    df = f_mss - ss->prob_a_mf;
    dr = r_ms  - ss->prob_a_mr;
    ss->prob_a_mf  += df * inv_n;
    ss->prob_a_mr  += dr * inv_n;
    ss->prob_a_m2f += df * (f_mss - ss->prob_a_mf);
    ss->prob_a_m2r += dr * (r_ms  - ss->prob_a_mr);
    ss->prob_a_cfr += df * (r_ms  - ss->prob_a_mr);
    ss->prob_a_mr0 += (r0_ms - ss->prob_a_mr0) * inv_n;

    if (SEQ_GEQ(now, ss->prob_adapt_next_ts)) {
        uint32_t win_ticks = ss->rtt_base * SSCP_PROB_UPD_RTTS;
        if (win_ticks < SSCP_TICK_SCALE)
            win_ticks = SSCP_TICK_SCALE;
        ss->prob_adapt_next_ts = now + win_ticks;

        if (ss->prob_a_n >= SSCP_PROB_MIN_SAMPLES && ss->prob_a_mr0 > 0.0) {
            double p_k = 0.0;
            double excess, s_star, s_max, s_new;
            int32_t beta_q16;

            if (ss->prob_a_m2f > 1e-12 && ss->prob_a_m2r > 1e-12 && ss->prob_a_cfr > 0.0) {
                p_k = (ss->prob_a_cfr * ss->prob_a_cfr) / (ss->prob_a_m2f * ss->prob_a_m2r);
                if (p_k > 1.0)
                    p_k = 1.0;
            }
            ss->prob_last_pk = (float)p_k;

            excess = (ss->prob_a_mr > ss->prob_a_mr0) ? (ss->prob_a_mr - ss->prob_a_mr0) : 0.0;
            s_star = SSCP_PROB_ALPHA0 * ss->prob_a_mr0 + 0.8 * (1.0 - p_k) * excess;
            s_max = 2.0 * ss->prob_a_mr0;
            if (s_star < 0.1)
                s_star = 0.1;
            if (s_star > s_max)
                s_star = s_max;

            if (ss->prob_span_ms <= 0.0f)
                ss->prob_span_ms = (float)(SSCP_PROB_ALPHA0 * ss->prob_a_mr0);
            s_new = 0.5 * ((double)ss->prob_span_ms + s_star);
            ss->prob_span_ms = (float)s_new;

            beta_q16 = (int32_t)((double)SSCP_LOGIT_46_SPAN_Q16 / s_new + 0.5);
            if (beta_q16 < 1)
                beta_q16 = 1;
            ss->prob_beta_q16 = beta_q16;
            ss->prob_gamma_q16 = SSCP_PROB_GAMMA_DEFAULT_Q16;
        }
        ss->prob_a_n = 0;
        ss->prob_a_mf = ss->prob_a_mr = ss->prob_a_m2f = ss->prob_a_m2r = 0.0;
        ss->prob_a_cfr = ss->prob_a_mr0 = 0.0;
    }
}
#endif

static inline void sscp_md_prob(struct sscp_stream *ss)
{
    float d_q_ms = 0.0f;
    float jitter_ms = 0.0f;
    uint32_t rtt_filt;
    uint32_t p_eff;
    float gamma;
    float beta_d;
    float p;
    float l_loss;
    float z_delay;
    float z_loss;
    float z_total;
    float d_eff_ms;

    if (ss->prob_beta_q16 <= 0) {
        ss->prob_beta_q16 = SSCP_PROB_BETA_DEFAULT_Q16;
        ss->prob_gamma_q16 = SSCP_PROB_GAMMA_DEFAULT_Q16;
    }

    if (ss->rtt_env_curr > 0) {
        rtt_filt = (ss->rtt_env_prev > 0 && ss->rtt_env_prev < ss->rtt_env_curr)
            ? ss->rtt_env_prev : ss->rtt_env_curr;
    } else {
        rtt_filt = ss->srtt;
    }

    if (ss->rtt_base > 0 && rtt_filt > ss->rtt_base) {
        d_q_ms = (float)(rtt_filt - ss->rtt_base) / (float)SSCP_TICK_SCALE;
        jitter_ms = (float)ss->rtt_jitter / (float)SSCP_TICK_SCALE;
        d_q_ms -= SSCP_PROB_JITTER_K * jitter_ms;
        if (d_q_ms < 0.0f)
            d_q_ms = 0.0f;
    }

    gamma = (float)ss->prob_gamma_q16 / 65536.0f;
    beta_d = (float)ss->prob_beta_q16 / 65536.0f;

    /*
     * Decoupled asymmetric extreme-loss backstop:
     *   p_eff = min(p_fast, p_ema)  (slow ~4-RTT trigger resists wireless bursts;
     *                                fast ~1-RTT release exits DEC promptly)
     *   z     = max(gamma + beta_d * d_q, gamma + beta_p * p_eff^2 / (1 - p_eff))
     */
    p_eff = (ss->p < ss->p_ema) ? ss->p : ss->p_ema;
    p = (float)p_eff / 65536.0f;
    if (p > 0.98f)
        p = 0.98f;
    l_loss = SSCP_PROB_BETA_P * ((p * p) / (1.0f - p));

    z_delay = gamma + beta_d * d_q_ms;
    z_loss = gamma + l_loss;
    z_total = (z_delay >= z_loss) ? z_delay : z_loss;

    if (z_delay > 20.0f) z_delay = 20.0f;
    if (z_delay < -20.0f) z_delay = -20.0f;
    if (z_total > 20.0f) z_total = 20.0f;
    if (z_total < -20.0f) z_total = -20.0f;

    d_eff_ms = (beta_d > 0.0f) ? ((z_total - gamma) / beta_d) : d_q_ms;
    if (d_eff_ms < 0.0f)
        d_eff_ms = 0.0f;
    if (d_eff_ms > 30000.0f)
        d_eff_ms = 30000.0f;

    ss->d = (int32_t)(d_eff_ms * 65536.0f);
    ss->z = (int32_t)(z_total * 65536.0f);

    ss->cong_q_delay = logistic((int32_t)(z_delay * 65536.0f));
    ss->cong_q = logistic(ss->z);

    if (ss->cong_q_ema == 0) {
        ss->cong_q_ema = ss->cong_q;
    } else {
        ss->cong_q_ema =
            (uint16_t)(
                ((uint32_t)ss->cong_q_ema * 7U +
                 (uint32_t)ss->cong_q) >> 3
            );
    }
}

static void sscp_update_cwnd_fast(struct sscp_stream *ss,
                                  uint32_t acked)
{
    uint32_t now = sscp_now_time();
    uint32_t rtt = ss->srtt ? ss->srtt :
                   (ss->rtt_base ? ss->rtt_base : SSCP_RTO_MIN);
    float q = (float)ss->cong_q / 65535.0f;
    float q0 = (float)logistic(ss->prob_gamma_q16) / 65535.0f;
    float w = (float)ss->cwnd;
    float w_min = (float)(SSCP_CWND_MIN_SEGS * (uint32_t)MSS);
    uint8_t prev_phase = ss->cc_phase;

    /* Schmitt trigger phase transitions */
    if (ss->cc_phase == SSCP_CC_PHASE_INC) {
        if (ss->cong_q >= SSCP_Q_HIGH_U16) {
            ss->cc_phase = SSCP_CC_PHASE_DEC;
            /*
             * Enforce 1-RTT minimum DEC hold only when DEC is entered via loss
             * (q_delay < q_H, e.g., shallow/zero-buffer policer) to prevent
             * edge chattering without penalizing long-RTT flows in FIFO queues.
             */
            ss->prob_dec_until = (ss->cong_q_delay < SSCP_Q_HIGH_U16)
                ? (now + rtt) : now;
            /* Permanently exit initial slow start on first congestion event */
            ss->ssthresh = 0;
        }
    } else {
        if (ss->cong_q_delay <= SSCP_Q_LOW_U16 &&
            ss->cong_q < SSCP_Q_HIGH_U16 &&
            SEQ_GEQ(now, ss->prob_dec_until)) {
            ss->cc_phase = SSCP_CC_PHASE_INC;
        }
    }

    /* Immediately refresh Budget Pacing gain on phase transition */
    if (ss->cc_phase != prev_phase) {
        ss->pacing_next_tick = now;
        if (ss->cc_phase == SSCP_CC_PHASE_DEC) {
            float dec_rate = SSCP_PROB_BETA_DEC * (q / SSCP_Q_HIGH_F);
            float dec_gain = 1.0f - dec_rate;
            if (dec_gain < 0.5f)
                dec_gain = 0.5f;
            if (dec_gain > 1.0f)
                dec_gain = 1.0f;
            ss->pacing_gain_q16 =
                (uint32_t)(dec_gain * (float)SSCP_GAIN_ONE_Q16);
        } else {
            ss->pacing_gain_q16 = SSCP_GAIN_ONE_Q16;
        }
    }

    /* Probability-modulated sublinear AIMD window update */
    if (ss->cc_phase == SSCP_CC_PHASE_INC) {
        float denom = 1.0f - q0;
        float mod = (denom > 0.01f) ? ((1.0f - q) / denom) : 1.0f;
        if (mod < 0.0f)
            mod = 0.0f;
        if (mod > 1.0f)
            mod = 1.0f;

        if (ss->cwnd < ss->ssthresh) {
            w += mod * (float)acked;
        } else {
            float dw = SSCP_PROB_C_INC *
                       sqrtf((float)MSS / (w > 1.0f ? w : 1.0f)) *
                       mod * (float)acked;
            w += dw;
        }
    } else {
        /* Exact multiplicative decay: dtheta = acked / max(w, inflight) */
        uint32_t inflight = SEQ_GT(ss->snd_nxt, ss->snd_una)
            ? (ss->snd_nxt - ss->snd_una) : 0U;
        float pipe = (float)inflight + (float)acked;
        float denom_bytes = (pipe > w) ? pipe : w;
        float rate = SSCP_PROB_BETA_DEC * (q / SSCP_Q_HIGH_F);
        float dw = (denom_bytes > 1.0f)
            ? (rate * w * ((float)acked / denom_bytes))
            : 0.0f;
        w -= dw;
    }

    if (w < w_min)
        w = w_min;
    if (w > (float)CWND_WIN_MAX)
        w = (float)CWND_WIN_MAX;

    ss->cwnd = (uint32_t)(w + 0.5f);
}

static void sscp_prob_init(struct sscp_stream *ss)
{
    ss->cwnd = SSCP_IW_SEGS * MSS;

    ss->sent_cnt = 0;
    ss->loss_cnt = 0;

    ss->p = 0;
    ss->p_ema = 0;

    ss->prob_beta_q16 = SSCP_PROB_BETA_DEFAULT_Q16;
    ss->prob_gamma_q16 = SSCP_PROB_GAMMA_DEFAULT_Q16;
    ss->prob_span_ms = 24.0f;
    ss->prob_adapt_next_ts = 0;
    ss->prob_a_n = 0;
    ss->prob_a_mf = ss->prob_a_mr = ss->prob_a_m2f = ss->prob_a_m2r = 0.0;
    ss->prob_a_cfr = ss->prob_a_mr0 = 0.0;

    ss->d = 0;
    ss->z = ss->prob_gamma_q16;

    ss->cong_q = logistic(ss->prob_gamma_q16);
    ss->cong_q_ema = ss->cong_q;
    ss->cong_q_delay = ss->cong_q;

    ss->cc_phase = SSCP_CC_PHASE_INC;
    ss->prob_dec_until = 0;
    ss->rtt_env_win_ts = 0;
    ss->rtt_env_prev = 0;
    ss->rtt_env_curr = 0;

    ss->ssthresh = CWND_WIN_MAX;
    ss->recover_seq = 0;
    ss->fr_active = 0;
}

static void sscp_prob_on_ack(struct sscp_stream *ss,
                            uint32_t acked)
{
    if (acked == 0)
        return;
    sscp_md_prob(ss);
    sscp_update_cwnd_fast(ss, acked);
}

static void sscp_prob_on_loss(struct sscp_stream *ss)
{
    (void)ss;
}

static void sscp_prob_on_timeout(struct sscp_stream *ss)
{
    /* Sustained 100%-loss / blackout pushes fast loss estimate upward */
    ss->p = (ss->p * 7U + 65535U) >> 3;
}

static uint32_t sscp_prob_on_rtt(struct sscp_stream *ss)
{
    uint32_t rtt = ss->rtt_sample;
    uint32_t now = sscp_now_time();

    if (rtt > 0) {
        uint32_t win = ss->rtt_base ? (ss->rtt_base >> 2)
                                    : (20U * SSCP_TICK_SCALE);
        if (win < 20U * SSCP_TICK_SCALE)
            win = 20U * SSCP_TICK_SCALE;
        if (win > 50U * SSCP_TICK_SCALE)
            win = 50U * SSCP_TICK_SCALE;

        if (ss->rtt_env_curr == 0) {
            ss->rtt_env_prev = rtt;
            ss->rtt_env_curr = rtt;
            ss->rtt_env_win_ts = now;
        } else if ((uint32_t)(now - ss->rtt_env_win_ts) >= win) {
            ss->rtt_env_prev = ss->rtt_env_curr;
            ss->rtt_env_curr = rtt;
            ss->rtt_env_win_ts = now;
        } else if (rtt < ss->rtt_env_curr) {
            ss->rtt_env_curr = rtt;
        }
    }

    /* Keep srtt / rttvar / rto purely physical */
    return rtt;
}

static uint64_t sscp_prob_pacing_work(struct sscp_stream *ss,
                                      uint32_t frag_len)
{
    uint32_t flight;
    float w;
    float w_min;
    float q;
    float q0;

    flight = ss->schedule_next->seq - ss->snd_una;
    w = (float)ss->cwnd;
    w_min = (float)(SSCP_CWND_MIN_SEGS * (uint32_t)MSS);
    if (w < w_min)
        w = w_min;

    q0 = (float)logistic(ss->prob_gamma_q16) / 65535.0f;
    q = ss->cong_q ? ((float)ss->cong_q / 65535.0f) : q0;

    if (ss->cc_phase == SSCP_CC_PHASE_DEC) {
        float rate = SSCP_PROB_BETA_DEC * (q / SSCP_Q_HIGH_F);
        float w_pred = w - rate * (float)flight;
        float dec = rate * (float)frag_len;
        float next_w;
        uint32_t shrink;
        uint32_t release;

        if (w_pred < w_min)
            w_pred = w_min;
        next_w = w_pred - dec;
        if (next_w < w_min)
            next_w = w_min;

        shrink = (w_pred > next_w) ? (uint32_t)(w_pred - next_w + 0.5f) : 0U;
        release = (frag_len > shrink) ? (frag_len - shrink) : 0U;

        return ((uint64_t)release << 32) / (uint64_t)(next_w + 0.5f);
    }

    {
        float denom = 1.0f - q0;
        float mod = (denom > 0.01f) ? ((1.0f - q) / denom) : 1.0f;
        float w_pred;
        float dw_f;
        uint64_t w_u;
        uint64_t next_w;
        uint32_t dw;

        if (mod < 0.0f)
            mod = 0.0f;
        if (mod > 1.0f)
            mod = 1.0f;

        if (ss->cwnd < ss->ssthresh) {
            float ss_room = (float)(ss->ssthresh - ss->cwnd);
            float ss_add = mod * (float)flight;

            if (ss_add < ss_room) {
                w_pred = w + ss_add;
                dw_f = mod * (float)frag_len;
            } else {
                float rem = (mod > 0.01f)
                    ? ((float)flight - ss_room / mod)
                    : 0.0f;
                if (rem < 0.0f)
                    rem = 0.0f;
                w_pred = (float)ss->ssthresh +
                         SSCP_PROB_C_INC *
                         sqrtf((float)MSS / (float)ss->ssthresh) *
                         mod * rem;
                dw_f = SSCP_PROB_C_INC *
                       sqrtf((float)MSS / (w_pred > 1.0f ? w_pred : 1.0f)) *
                       mod * (float)frag_len;
            }
        } else {
            w_pred = w + SSCP_PROB_C_INC *
                         sqrtf((float)MSS / w) * mod * (float)flight;
            dw_f = SSCP_PROB_C_INC *
                   sqrtf((float)MSS / (w_pred > 1.0f ? w_pred : 1.0f)) *
                   mod * (float)frag_len;
        }

        w_u = (uint64_t)(w_pred + 0.5f);
        if (w_u > (uint64_t)CWND_WIN_MAX)
            w_u = (uint64_t)CWND_WIN_MAX;
        next_w = (uint64_t)(w_pred + dw_f + 0.5f);
        if (next_w > (uint64_t)CWND_WIN_MAX)
            next_w = (uint64_t)CWND_WIN_MAX;
        if (next_w < 1ULL)
            next_w = 1ULL;

        dw = min(ss->snd_wnd, (uint32_t)next_w) -
             min(ss->snd_wnd, (uint32_t)w_u);

        return (((uint64_t)frag_len + (uint64_t)dw) << 32) / next_w;
    }
}

static void sscp_aimd_init(struct sscp_stream *ss)
{
    ss->cwnd = SSCP_IW_SEGS * MSS;
    ss->cwnd_cnt = 0;
    ss->ssthresh = CWND_WIN_MAX;

    ss->dup_acks = 0;
    ss->fr_active = 0;
    ss->recover_seq = 0;
    ss->cong_q = 0;
    ss->cong_q_ema = 0;
    ss->cc_phase = SSCP_CC_PHASE_INC;
}

static void sscp_aimd_on_ack(struct sscp_stream *ss,
                            uint32_t acked)
{
    if (acked == 0)
        return;

    uint64_t next_cwnd;

    if (ss->cwnd < ss->ssthresh) {
        next_cwnd =
            (uint64_t)ss->cwnd +
            (uint64_t)acked;
    } else {
        uint64_t numerator =
            (uint64_t)MSS *
            (uint64_t)acked +
            ss->cwnd_cnt;

        uint32_t inc =
            (uint32_t)(
                numerator /
                (ss->cwnd ? ss->cwnd : 1U)
            );

        ss->cwnd_cnt =
            (uint32_t)(numerator -
                       (uint64_t)inc * ss->cwnd);

        next_cwnd =
            (uint64_t)ss->cwnd +
            inc;
    }

    if (next_cwnd > CWND_WIN_MAX)
        next_cwnd = CWND_WIN_MAX;

    if (next_cwnd < MSS)
        next_cwnd = MSS;

    ss->cwnd = (uint32_t)next_cwnd;
}

static void sscp_aimd_on_loss(struct sscp_stream *ss)
{
    uint32_t half = ss->cwnd / 2U;
    uint32_t minimum = 2U * MSS;

    ss->ssthresh = half > minimum ? half : minimum;

    ss->cwnd = ss->ssthresh;
    ss->cwnd_cnt = 0;
}

static void sscp_aimd_on_timeout(struct sscp_stream *ss)
{
    uint32_t half = ss->cwnd / 2U;
    uint32_t minimum = 2U * MSS;

    ss->ssthresh =
        half > minimum ? half : minimum;

    ss->cwnd = MSS;
    ss->cwnd_cnt = 0;
}

static uint32_t sscp_aimd_on_rtt(struct sscp_stream *ss)
{
    return ss->rtt_sample;
}

static uint64_t sscp_aimd_pacing_work(struct sscp_stream *ss,
                                      uint32_t frag_len)
{
    uint32_t flight;
    uint64_t w;
    uint64_t next_w;
    uint32_t dw;

    flight = ss->schedule_next->seq - ss->snd_una;
    w = ss->cwnd;
    if (w < ss->ssthresh) {
        uint32_t ss_room;

        ss_room = ss->ssthresh - (uint32_t)w;
        if (flight < ss_room) {
            w += flight;
            dw = frag_len;
        } else {
            w = ss->ssthresh +
                ((uint64_t)(flight - ss_room) * MSS) / ss->ssthresh;
            dw = (uint32_t)(((uint64_t)MSS * frag_len) / w);
        }
    } else {
        w += ((uint64_t)flight * MSS) / w;
        dw = (uint32_t)(((uint64_t)MSS * frag_len) / w);
    }

    w = min(w, (uint64_t)CWND_WIN_MAX);
    next_w = min(w + dw, (uint64_t)CWND_WIN_MAX);
    dw = min(ss->snd_wnd, (uint32_t)next_w) - min(ss->snd_wnd, (uint32_t)w);

    return (((uint64_t)frag_len + (uint64_t)dw) << 32) / next_w;
}

/*
 * RFC 9438 / Linux tcp_cubic 1-RTT target window growth (C = 0.4, beta = 0.7):
 *   K = cbrt((W_max - W) / (C * MSS)) = cbrt(2.5 * (W_max - W) / MSS)
 *   W_cubic(t + rtt_min) = W_origin + 0.4 * MSS * (t + rtt_min - K)^3
 *   W_est slope: alpha = 3*(1-beta)/(1+beta) = 9/17 MSS/RTT below W_max,
 *                switching to 1 MSS/RTT once W_est >= W_max (RFC 9438 Sec 4.2).
 *   Clamped to [W + MSS/100 (Linux 100*cwnd plateau creep), 1.5 * W].
 */
static uint32_t sscp_cubic_dw_rtt(struct sscp_stream *ss, uint32_t w)
{
    uint32_t rtt;
    uint32_t elapsed;
    uint32_t origin;
    uint32_t k;
    uint32_t tcp_base;
    uint32_t tcp_target;
    float dt_sec;
    int64_t target;

    rtt = ss->rtt_base ? ss->rtt_base :
          (ss->srtt ? ss->srtt : ss->rtt_sample);
    if (ss->cubic_epoch_start) {
        uint32_t now = sscp_now_time();
        elapsed = SEQ_GT(now, ss->cubic_epoch_start) ?
                  (now - ss->cubic_epoch_start) : 0;
        origin = ss->cubic_origin;
        k = ss->cubic_k;
        tcp_base = ss->cubic_tcp_cwnd;
    } else {
        elapsed = 0;
        if (ss->cubic_w_max <= w) {
            origin = w;
            k = 0;
        } else {
            origin = ss->cubic_w_max;
            k = (uint32_t)((float)(1000 * SSCP_TICK_SCALE) *
                cbrtf(2.5f * (float)(origin - w) / (float)MSS));
        }
        tcp_base = w;
    }

    tcp_target = tcp_base +
                 ((tcp_base < origin) ? ((9U * MSS) / 17U) : MSS);

    dt_sec = (float)((int64_t)(elapsed + rtt) - (int64_t)k) /
             (float)(1000 * SSCP_TICK_SCALE);
    target = (int64_t)origin +
             (int64_t)(0.4f * (float)MSS * dt_sec * dt_sec * dt_sec);
    if (target < (int64_t)tcp_target)
        target = (int64_t)tcp_target;
    if (target <= (int64_t)w)
        return MSS / 100U;
    if (target > (int64_t)w + (int64_t)(w >> 1))
        return w >> 1;

    return (uint32_t)(target - (int64_t)w);
}

static void sscp_cubic_init(struct sscp_stream *ss)
{
    sscp_aimd_init(ss);
    ss->cubic_epoch_start = 0;
    ss->cubic_w_max = 0;
    ss->cubic_origin = 0;
    ss->cubic_k = 0;
    ss->cubic_tcp_cwnd = 0;
    ss->cubic_ack_cnt = 0;
}

static void sscp_cubic_on_ack(struct sscp_stream *ss,
                              uint32_t acked)
{
    uint32_t dw_rtt;
    uint32_t tcp_slope;
    uint64_t tcp_num;
    uint32_t tcp_inc;
    uint64_t num;
    uint32_t inc;
    uint64_t next_cwnd;

    if (acked == 0)
        return;

    if (ss->cwnd < ss->ssthresh) {
        uint32_t thresh = ss->rtt_jitter << 2;
        uint32_t min_thresh = (ss->rtt_base >> 3) > (4U * SSCP_TICK_SCALE)
            ? (ss->rtt_base >> 3) : (4U * SSCP_TICK_SCALE);
        if (thresh < min_thresh)
            thresh = min_thresh;
        if (!ss->cubic_w_max && ss->cwnd >= 16U * MSS &&
            ss->srtt > ss->rtt_base + thresh) {
            ss->ssthresh = ss->cwnd;
        } else {
            next_cwnd = (uint64_t)ss->cwnd + (uint64_t)acked;
            if (next_cwnd > CWND_WIN_MAX)
                next_cwnd = CWND_WIN_MAX;
            ss->cwnd = (uint32_t)next_cwnd;
            return;
        }
    }

    if (!ss->cubic_epoch_start) {
        uint32_t now = sscp_now_time();
        ss->cubic_epoch_start = now ? now : 1U;
        ss->cwnd_cnt = 0;
        ss->cubic_tcp_cwnd = ss->cwnd;
        ss->cubic_ack_cnt = 0;
        if (ss->cubic_w_max <= ss->cwnd) {
            ss->cubic_w_max = ss->cwnd;
            ss->cubic_origin = ss->cwnd;
            ss->cubic_k = 0;
        } else {
            ss->cubic_origin = ss->cubic_w_max;
            ss->cubic_k = (uint32_t)((float)(1000 * SSCP_TICK_SCALE) *
                          cbrtf(2.5f * (float)(ss->cubic_w_max - ss->cwnd) /
                                (float)MSS));
        }
    }

    dw_rtt = sscp_cubic_dw_rtt(ss, ss->cwnd);

    /* RFC 9438 Sec 4.2: two-slope Reno-friendly estimate W_est (tcp_cwnd). */
    tcp_slope = (ss->cubic_tcp_cwnd < ss->cubic_w_max) ?
                ((9U * MSS) / 17U) : MSS;
    tcp_num = (uint64_t)tcp_slope * acked + ss->cubic_ack_cnt;
    tcp_inc = (uint32_t)(tcp_num / ss->cwnd);
    ss->cubic_ack_cnt = (uint32_t)(tcp_num - (uint64_t)tcp_inc * ss->cwnd);
    ss->cubic_tcp_cwnd = (uint32_t)min((uint64_t)ss->cubic_tcp_cwnd + tcp_inc,
                                       (uint64_t)CWND_WIN_MAX);

    num = (uint64_t)dw_rtt * acked + ss->cwnd_cnt;
    inc = (uint32_t)(num / ss->cwnd);
    ss->cwnd_cnt = (uint32_t)(num - (uint64_t)inc * ss->cwnd);

    next_cwnd = min((uint64_t)ss->cwnd + inc, (uint64_t)CWND_WIN_MAX);
    if (next_cwnd < ss->cubic_tcp_cwnd) {
        next_cwnd = ss->cubic_tcp_cwnd;
        ss->cwnd_cnt = 0;
    }
    ss->cwnd = (uint32_t)next_cwnd;
}

/*
 * RFC 9438 Sec 4.5 & 4.6: multiplicative decrease (beta = 0.7) with
 * fast convergence (W_max = W * (1 + beta) / 2 = 0.85 * W when W < W_max).
 */
static void sscp_cubic_on_loss(struct sscp_stream *ss)
{
    uint32_t reduced;
    uint32_t minimum;

    if (ss->cwnd < ss->cubic_w_max)
        ss->cubic_w_max = (uint32_t)(((uint64_t)ss->cwnd * 17U) / 20U);
    else
        ss->cubic_w_max = ss->cwnd;

    reduced = (uint32_t)(((uint64_t)ss->cwnd * 7U) / 10U);
    minimum = 2U * MSS;
    ss->ssthresh = reduced > minimum ? reduced : minimum;
    ss->cwnd = ss->ssthresh;
    ss->cwnd_cnt = 0;
    ss->cubic_epoch_start = 0;
}

static void sscp_cubic_on_timeout(struct sscp_stream *ss)
{
    uint32_t reduced;
    uint32_t minimum;

    reduced = (uint32_t)(((uint64_t)ss->cwnd * 7U) / 10U);
    minimum = 2U * MSS;
    ss->ssthresh = reduced > minimum ? reduced : minimum;
    ss->cwnd = MSS;
    ss->cwnd_cnt = 0;
    ss->cubic_w_max = 0;
    ss->cubic_epoch_start = 0;
}

static uint64_t sscp_cubic_pacing_work(struct sscp_stream *ss,
                                       uint32_t frag_len)
{
    uint32_t flight;
    uint64_t w;
    uint64_t next_w;
    uint32_t dw;
    uint32_t dw_rtt;

    flight = ss->schedule_next->seq - ss->snd_una;
    w = ss->cwnd;
    if (w < ss->ssthresh) {
        uint32_t ss_room;

        ss_room = ss->ssthresh - (uint32_t)w;
        if (flight < ss_room) {
            w += flight;
            dw = frag_len;
        } else {
            dw_rtt = sscp_cubic_dw_rtt(ss, ss->ssthresh);
            w = ss->ssthresh +
                ((uint64_t)(flight - ss_room) * dw_rtt) / ss->ssthresh;
            dw = (uint32_t)(((uint64_t)dw_rtt * frag_len) / w);
        }
    } else {
        dw_rtt = sscp_cubic_dw_rtt(ss, (uint32_t)w);
        w += ((uint64_t)flight * dw_rtt) / w;
        dw = (uint32_t)(((uint64_t)dw_rtt * frag_len) / w);
    }

    w = min(w, (uint64_t)CWND_WIN_MAX);
    next_w = min(w + dw, (uint64_t)CWND_WIN_MAX);
    dw = min(ss->snd_wnd, (uint32_t)next_w) - min(ss->snd_wnd, (uint32_t)w);

    return (((uint64_t)frag_len + (uint64_t)dw) << 32) / next_w;
}

static int sscp_install_cc(struct sscp_stream *ss,
                          enum sscp_cc_id cc_id)
{
    if (!ss)
        return SSCP_ERR_GENERIC;

    switch (cc_id) {
    case SSCP_CC_PROB:
        ss->cc_init        = sscp_prob_init;
        ss->cc_on_ack      = sscp_prob_on_ack;
        ss->cc_on_loss     = sscp_prob_on_loss;
        ss->cc_on_timeout  = sscp_prob_on_timeout;
        ss->cc_on_rtt      = sscp_prob_on_rtt;
        ss->cc_pacing_work = sscp_prob_pacing_work;
        break;

    case SSCP_CC_AIMD:
        ss->cc_init        = sscp_aimd_init;
        ss->cc_on_ack      = sscp_aimd_on_ack;
        ss->cc_on_loss     = sscp_aimd_on_loss;
        ss->cc_on_timeout  = sscp_aimd_on_timeout;
        ss->cc_on_rtt      = sscp_aimd_on_rtt;
        ss->cc_pacing_work = sscp_aimd_pacing_work;
        break;

    case SSCP_CC_CUBIC:
        ss->cc_init        = sscp_cubic_init;
        ss->cc_on_ack      = sscp_cubic_on_ack;
        ss->cc_on_loss     = sscp_cubic_on_loss;
        ss->cc_on_timeout  = sscp_cubic_on_timeout;
        ss->cc_on_rtt      = sscp_aimd_on_rtt;
        ss->cc_pacing_work = sscp_cubic_pacing_work;
        break;

    default:
        return SSCP_ERR_GENERIC;
    }

    ss->cc_id = (uint8_t)cc_id;
    ss->pacing_work_sum_q32 = 0;
    ss->pacing_gain_q16 = SSCP_GAIN_ONE_Q16;
    ss->pacing_next_tick = sscp_now_time();

    if (ss->cc_init)
        ss->cc_init(ss);

    return 0;
}


int sscp_set_cc(int fd, enum sscp_cc_id cc_id)
{
    struct sscp_stream *ss =
        hashmap_get(&sscp_stream_map,
                    (void *)(uintptr_t)fd);

    if (!ss)
        return SSCP_ERR_GENERIC;

    if (ss->state != SSCP_CLOSED)
        return SSCP_ERR_GENERIC;

    return sscp_install_cc(ss, cc_id);
}
