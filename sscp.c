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
static int sscp_output_data(struct sscp_stream *ss, struct sscp_buf *sb);
static void sscp_output_ack(struct sscp_stream *ss, struct sscp_hdr *data_sh);

extern uint32_t sscp_now_time(void);

static struct rb_root sscp_timer_tree;
static struct hashmap sscp_stream_map;
static struct list_node sscp_stream_queue;
static uint32_t sscp_cookie_key;
static uint32_t sscp_rng_state = 0x9e3779b9U;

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

#if SSCP_DEBUG
static int a = 0;
static int b = 0;

static void sscp_debug_hex(const char *tag, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t i;

    printf("---- %s (%zu bytes) ----\n", tag, len);

    for (i = 0; i < len; i++) {
        printf("%02X ", p[i]);
        if ((i + 1) % 16 == 0)
            printf("\n");
    }
    if (len % 16 != 0)
        printf("\n");

    printf("-----------------------------\n");
}

static void sscp_debug_dump_tx(const char *reason, const void *buf, size_t len)
{
    printf("\n[SSCP TX] %s, a:%d\n", reason, a++);
    sscp_debug_hex("TX Packet", buf, len);
}

static void sscp_debug_dump_rx(const void *buf, size_t len)
{
    printf("\n[SSCP RX] %d\n", b++);
    sscp_debug_hex("RX Packet", buf, len);
}
#else
#define sscp_debug_dump_tx(reason, buf, len) ((void)0)
#define sscp_debug_dump_rx(buf, len) ((void)0)
#endif

#if SSCP_DUMP_SS || SSCP_DUMP_HDR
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
           "\"rtx_cnt\":%u,"
           "\"cc_id\":%u",
           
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
           ss->rtx_cnt,
           (unsigned)ss->cc_id
    );
}
#endif

#if SSCP_DUMP_SS
static void sscp_dump_ss_state(struct sscp_stream *ss)
{
    printf("{\"t\":%u,\"type\":\"ss\",", sscp_now_time());
    sscp_dump_ss_fields(ss);
    printf("}\n");
}
#else
#define sscp_dump_ss_state(ss) ((void)0)
#endif

#if SSCP_DUMP_HDR
static void sscp_dump_hdr(struct sscp_stream *ss,
                          const char *dir,
                          const struct sscp_hdr *h)
{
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
           ntohs(h->flags)
    );

    sscp_dump_ss_fields(ss);

    printf("}\n");
}
#else
#define sscp_dump_hdr(ss, dir, h) ((void)0)
#endif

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
    struct sscp_timer *t;

    for (;;) {
        n = sscp_timer_tree.first_node;
        if (!n) break;

        t = container_of(n, struct sscp_timer, node);
        if (SEQ_GT(t->expire, sscp_now_time())) break;

        rb_remove_node(&sscp_timer_tree, &t->node);
        t->active = 0;

        t->cb(t->arg);
    }
#if SSCP_DUMP_SS
    {
        uint32_t now = sscp_now_time();
        struct list_node *node;

        if (now - sscp_dump_time >= SSCP_DUMP_INTERVAL_MS) {
            sscp_dump_time = now;
            for (node = sscp_stream_queue.next; node != &sscp_stream_queue; node = node->next)
                sscp_dump_ss_state(container_of(node, struct sscp_stream, node));
        }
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
        if (!sb->sacked)
            sb->retransmitted = 0;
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
    uint32_t next_rto;

    sscp_timer_delete(&ss->t_rack);
    ss->dup_acks = 0;
    ss->fr_active = 0;
    ss->tlp_sent = 0;
    ss->recover_seq = 0;

    if (ss->cc_ops->on_timeout)
        ss->cc_ops->on_timeout(ss);

    /* First RTO keeps SACKed state; second consecutive RTO clears it (RFC 2018). */
    sscp_rto_reset_snd_q(ss, ss->timeout_count >= 1);
    sscp_retransmit(ss);

    ss->timeout_count++;

    if (ss->timeout_count > RETRANS_COUNT_MAX) {
        SSCP_PRINT("RETRANS FAIL!\r\n");

        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        return;
    }

    next_rto = min(ss->rto * 2, SSCP_RTO_MAX);
    ss->rto = next_rto;

    sscp_timer_create(&ss->t_retrans, sscp_timer_retrans_cb, ss, ss->rto);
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
        hold = min(hold, SSCP_ACK_DELAY_MS);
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
    uint32_t delay = SSCP_ACK_DELAY_MS;

    if (ss->srtt > 0)
        delay = min(delay, ss->srtt >> 2);
    return max(delay, SSCP_TICK_SCALE);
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
    if (immediate || ss->fr_active || ss->ack_pending >= SSCP_ACK_BATCH_MAX) {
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

    uint32_t idle = (now - ss->last_active) / (1000U * SSCP_TICK_SCALE);

    if ((ss->close_pending || (ss->state == SSCP_FIN_WAIT && !ss->t_retrans.active)) &&
        idle >= CLOSE_TIMEOUT) {
        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        return;
    }

    if (list_empty(&ss->snd_q) &&
        idle >= KEEPALIVE_TIME + KEEPALIVE_INTVL * ss->idle_failures) {
        need_probe = 1;
        ss->idle_failures++;

        if (ss->idle_failures > KEEPALIVE_PROBES) {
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

/* Portable xorshift32 PRNG so behavior is identical across libcs and MCUs. */
static uint32_t random32(void)
{
    uint32_t x = sscp_rng_state;

    if (x == 0U)
        x = 0x9e3779b9U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    sscp_rng_state = x;
    return x;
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
    struct sscp_stream *ss;

    if (hashmap_get(&sscp_stream_map, (void *)(uintptr_t)src_fd))
        return NULL;

    ss = sscp_malloc(sizeof(struct sscp_stream));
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
            .snd_seq_q = 0,
            .snd_nxt = 0,
            .snd_una = 0,
            .snd_pkt_seq = 0,
            .cwnd = MTU, 
            .dup_acks = 0,
            .fr_active = 0,
            .sacked_bytes = 0,
            .packet_bytes = 0,
            .packet_count = 0
    };

    sscp_timer_node_init(&ss->t_retrans);
    sscp_timer_node_init(&ss->t_persist);
    sscp_timer_node_init(&ss->t_pacing);
    sscp_timer_node_init(&ss->t_ack);
    sscp_timer_node_init(&ss->t_rack);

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
    sscp_timer_remove(&ss->t_rack);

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

    sscp_free(ss->cc_ctx);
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
    sscp_rng_state = 0x9e3779b9U ^ sscp_now_time();
    if (sscp_rng_state == 0U)
        sscp_rng_state = 0x9e3779b9U;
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
            .flags = htons(SSCP_FLAG_PING),
            .fd    = htonl(ss->dst_fd),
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

    if (ss->rto_recovery >= 31U)
        max_frags = RETRANS_RECO_MAX;
    else
        max_frags = 1U << ss->rto_recovery;
    max_frags = min(max_frags, (uint32_t)RETRANS_RECO_MAX);

    sent = 0;
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        sb = container_of(n, struct sscp_buf, list);
        total = SSCP_BUF_PLEN(sb);
        seg_end = sb->seq + total;

        if (SEQ_LEQ(seg_end, ss->snd_una))
            continue;
        if (sb->sacked)
            continue;

        if (sscp_output_data(ss, sb) < 0)
            break;
        sb->retransmitted = 1;
        sb->tx_inflight = 0;
        ss->rtx_cnt++;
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
        .flags = htons(flags),
        .fd = htonl(ss->dst_fd),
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

static void sscp_output_fin(struct sscp_stream *ss)
{
    struct sscp_hdr hdr;
    struct sscp_hdr *sh = &hdr;

    memset(sh, 0, sizeof(*sh));
    sh->seq   = htonl(ss->snd_seq_q);
    sh->ack   = htonl(ss->rcv_nxt);
    sh->wnd   = htonl(ss->rcv_wnd);
    sh->flags = htons(SSCP_FLAG_FIN | SSCP_FLAG_ACK);
    sh->fd    = htonl(ss->dst_fd);
    sh->cksum = in_checksum(sh, sizeof(*sh));

    sscp_debug_dump_tx("CTRL", sh, sizeof(*sh));
    sscp_dump_hdr(ss, "CTRL", sh);
    ss->st_class->send(ss->st_class->user, sh, sizeof(*sh));
}

static void sscp_output_ctrl(struct sscp_stream *ss)
{
    uint32_t timeout;
    struct sscp_buf *sb;

    timeout = ss->rto << ss->retry;
    timeout = min(timeout, SSCP_RTO_MAX);
    sscp_timer_create(&ss->t_retrans, sscp_timer_ctrl_cb, ss, timeout);

    switch (ss->state) {
    case SSCP_SYN_SENT:
        if (ss->cookie && !ss->retry && !list_empty(&ss->snd_q)) {
            sb = container_of(ss->snd_q.next, struct sscp_buf, list);
            sscp_output_hs(ss, SSCP_FLAG_CONNECT, sb->pkt_id,
                           SSCP_BUF_PAYLOAD(sb), SSCP_BUF_PLEN(sb));
            break;
        }
        sscp_output_hs(ss, SSCP_FLAG_CONNECT, 0, NULL, 0);
        break;

    case SSCP_SYN_RECV:
        sscp_output_hs(ss, SSCP_FLAG_CONNECT_ACK, 0, NULL, 0);
        break;

    case SSCP_FIN_WAIT:
    case SSCP_LAST_ACK:
        sscp_output_fin(ss);
        break;

    default:
        break;
    }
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

static void sscp_rcv_deliver(struct sscp_stream *ss, struct sscp_buf *sb,
                             uint32_t payload_len)
{
    queue_enqueue(&ss->rcv_data_q, &sb->list);
    ss->rcv_nxt += payload_len;
    ss->sb_cc += payload_len;
    sscp_update_rcv_wnd(ss);
}

/* Remove obsolete out-of-order segments already covered by rcv_nxt. */
static void sscp_rcv_drop_obsolete(struct sscp_stream *ss)
{
    struct rb_node *node;
    struct rb_node *next;
    struct sscp_buf *buf;
    uint32_t buf_end;

    node = rb_first(&ss->rcv_buf_q);
    while (node != NULL) {
        buf = container_of(node, struct sscp_buf, rb);
        next = rb_next(node);
        buf_end = buf->seq + SSCP_BUF_PLEN(buf);
        if (!SEQ_LEQ(buf_end, ss->rcv_nxt))
            break;

        rb_remove_node(&ss->rcv_buf_q, &buf->rb);
        sscp_buf_free(ss, buf);
        node = next;
    }
}

/* Consume any buffered contiguous out-of-order segments. */
static int sscp_rcv_drain_ooo(struct sscp_stream *ss)
{
    struct rb_node *node;
    struct sscp_buf *buf;
    uint32_t payload_len;
    int filled_hole = 0;

    for (;;) {
        node = rb_first(&ss->rcv_buf_q);
        if (node == NULL)
            break;

        buf = container_of(node, struct sscp_buf, rb);
        if (!SEQ_EQ(buf->seq, ss->rcv_nxt))
            break;

        payload_len = SSCP_BUF_PLEN(buf);
        rb_remove_node(&ss->rcv_buf_q, &buf->rb);
        sscp_rcv_deliver(ss, buf, payload_len);
        filled_hole = 1;
    }
    return filled_hole;
}

/*
 * Out-of-order segment check against the preceding buffered segment:
 * returns 1 if fully covered (duplicate), and clears *new_hole when
 * this segment extends the previous buffered block contiguously.
 */
static int sscp_rcv_ooo_check(struct sscp_stream *ss, struct sscp_buf *sb,
                              uint32_t end, int *new_hole)
{
    struct rb_node *pos;
    struct rb_node *prev;
    struct sscp_buf *prev_buf;
    uint32_t prev_end;

    *new_hole = 1;
    pos = rb_first_greater(&ss->rcv_buf_q, &sb->rb);
    if (pos != NULL)
        prev = rb_prev(pos);
    else
        prev = rb_last(&ss->rcv_buf_q);

    if (prev == NULL)
        return 0;

    prev_buf = container_of(prev, struct sscp_buf, rb);
    prev_end = prev_buf->seq + SSCP_BUF_PLEN(prev_buf);
    if (SEQ_GT(prev_end, sb->seq) && SEQ_GEQ(prev_end, end))
        return 1;
    if (SEQ_EQ(sb->seq, prev_end))
        *new_hole = 0;
    return 0;
}

/*
 * Now we are segment, don't need to trim or others.
 */
static void sscp_process_data(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    uint32_t seq         = ntohl(sh->seq);
    uint32_t payload_len = ntohs(sh->len);
    uint32_t end         = seq + payload_len;
    int immediate;

    // zero-length segment, nothing to deliver
    if (payload_len == 0) {
        sscp_buf_free(ss, sb);
        return;
    }

    sb->seq = seq;
    sb->pkt_id = ntohl(sh->pkt_id);
    sscp_rcv_drop_obsolete(ss);

    // fully duplicate segment (already consumed)
    if (SEQ_LEQ(end, ss->rcv_nxt)) {
        sscp_output_ack(ss, sh);
        sscp_buf_free(ss, sb);
        return;
    }

    // in-order segment
    if (SEQ_EQ(seq, ss->rcv_nxt)) {
        sscp_rcv_deliver(ss, sb, payload_len);
        immediate = sscp_rcv_drain_ooo(ss);
        if (payload_len < MSS)
            immediate = 1;
        sscp_schedule_ack(ss, sh, immediate);
        return;
    }

    // duplicate out-of-order segment: full coverage, drop
    if (sscp_rcv_ooo_check(ss, sb, end, &immediate)) {
        sscp_output_ack(ss, sh);
        sscp_buf_free(ss, sb);
        return;
    }

    // new out-of-order segment: immediate SACK on new hole, batch contiguous OOO
    rb_node_init(&sb->rb);
    rb_insert_node(&ss->rcv_buf_q, &sb->rb);
    if (payload_len < MSS)
        immediate = 1;
    sscp_schedule_ack(ss, sh, immediate);
}

/*
 * When get ack, remote has acked, must free buf.
 */
static int sscp_rack_sent_after(uint32_t t1, uint32_t end1,
                                uint32_t t2, uint32_t end2)
{
    if (SEQ_GT(t1, t2))
        return 1;
    return t1 == t2 && SEQ_GT(end1, end2);
}

/* RFC 8985 Sec 6.1: update RACK state from a newly ACKed or SACKed segment. */
static void sscp_rack_update(struct sscp_stream *ss,
                             const struct sscp_buf *sb,
                             uint32_t now,
                             int check_reord)
{
    uint32_t end_seq = sb->seq + SSCP_BUF_PLEN(sb);
    uint32_t min_rtt;
    uint32_t rtt;

    if (check_reord && ss->rack_active && ss->timeout_count == 0 &&
        sb->tx_inflight > 0U && SEQ_LT(end_seq, ss->rack_fack))
        ss->rack_reord = 1;
    if (!ss->rack_active || SEQ_GT(end_seq, ss->rack_fack))
        ss->rack_fack = end_seq;

    if (!SEQ_GEQ(now, sb->last_tx_time))
        return;
    rtt = (uint32_t)(now - sb->last_tx_time);
    min_rtt = ss->rtt_base ? ss->rtt_base : ss->srtt;

    /* Skip ambiguous RTT if a retransmitted segment is ACKed too soon. */
    if (sb->retransmitted && min_rtt > 0U && rtt < min_rtt)
        return;
    if (rtt == 0U)
        rtt = 1U;

    if (!ss->rack_active ||
        sscp_rack_sent_after(sb->last_tx_time, end_seq,
                             ss->rack_xmit_ts, ss->rack_end_seq)) {
        ss->rack_xmit_ts = sb->last_tx_time;
        ss->rack_end_seq = end_seq;
        ss->rack_rtt = rtt;
        ss->rack_active = 1;
    }
}

void sscp_snd_buf_free(struct sscp_stream *ss, uint32_t ack)
{
    struct list_node *cur = ss->snd_q.next;
    struct list_node *next;
    struct sscp_buf *sb;
    uint32_t now = sscp_now_time();
    uint32_t payload_len;
    uint32_t end_seq;
    uint32_t echo_id = ss->rtt_echo_pkt_id;
    uint32_t matched_flight = 0;
    uint32_t last_clean_flight = 0;
    int first = 1;

    while (cur != &ss->snd_q) {
        sb = container_of(cur, struct sscp_buf, list);
        next = cur->next;
        payload_len = SSCP_BUF_PLEN(sb);
        end_seq = sb->seq + payload_len;

        if (!SEQ_LEQ(end_seq, ack))
            break;

        if (!sb->sacked)
            sscp_rack_update(ss, sb, now, first);
        first = 0;

        if (echo_id != 0U && sb->pkt_id == echo_id) {
            if (!sb->retransmitted && sb->tx_inflight > 0U)
                matched_flight = sb->tx_inflight;
            ss->rtt_echo_pkt_id = 0;
            ss->rtt_updated = 0;
        }
        if (!sb->sacked && !sb->retransmitted && sb->tx_inflight > 0U)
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
        if (ss->cc_ops->on_pkt_free)
            ss->cc_ops->on_pkt_free(ss, sb);
        list_remove(cur);
        sscp_buf_free(ss, sb);
        ss->snd_q_count--;
        cur = next;
    }

    if (list_empty(&ss->snd_q)) {
        sscp_timer_delete(&ss->t_rack);
        ss->rack_active = 0;
    }

    if (!ss->cc_ops->on_sample)
        return;

    if (matched_flight > 0U) {
        ss->cc_ops->on_sample(ss, matched_flight);
    } else if (echo_id == 0U && ss->rtt_updated && last_clean_flight > 0U) {
        ss->cc_ops->on_sample(ss, last_clean_flight);
        ss->rtt_updated = 0;
    }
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
    uint32_t rtt_sample = s->rtt_sample;
    uint32_t rto;
    int32_t delta;
    int32_t abs_delta;
    int32_t rttvar_i;
    int32_t diff;
    int32_t jitter_i;

    if (s->cc_ops->on_rtt)
        s->cc_ops->on_rtt(s);

    if (s->srtt == 0) {
        s->srtt       = rtt_sample;
        s->rttvar     = rtt_sample >> 1;
        s->rtt_jitter = 0;
        rto           = s->srtt + (s->rttvar << 2);
        rto           = max(rto, SSCP_RTO_MIN);
        s->rto        = min(rto, SSCP_RTO_MAX);
        return;
    }

    delta = (int32_t)rtt_sample - (int32_t)s->srtt;
    s->srtt = s->srtt + (delta >> 3);

    abs_delta = delta;
    if (abs_delta < 0)
        abs_delta = -abs_delta;

    rttvar_i = (int32_t)s->rttvar;
    diff     = abs_delta - rttvar_i;
    jitter_i = (int32_t)s->rtt_jitter;

    rttvar_i = max(rttvar_i + (diff >> 2), 1);

    s->rttvar     = (uint32_t)rttvar_i;
    s->rtt_jitter = (uint32_t)(jitter_i + ((abs_delta - jitter_i) >> 2));

    rto    = s->srtt + (s->rttvar << 2);
    rto    = max(rto, SSCP_RTO_MIN);
    s->rto = min(rto, SSCP_RTO_MAX);
}

static inline void sscp_update_rtt_base(struct sscp_stream *ss)
{
    uint32_t rtt = ss->rtt_sample;
    uint32_t now;

    if (rtt == 0)
        return;

    now = sscp_now_time();
    if (ss->rtt_base == 0 || rtt <= ss->rtt_base) {
        ss->rtt_base = rtt;
        ss->rtt_base_ts = now;
        return;
    }

#if SSCP_RTT_BASE_EXPIRE_MS > 0
    if ((uint32_t)(now - ss->rtt_base_ts) >= SSCP_RTT_BASE_EXPIRE_MS) {
        ss->rtt_base = rtt;
        ss->rtt_base_ts = now;
    }
#endif
}

static inline void sscp_enter_recovery(struct sscp_stream *ss)
{
    if (ss->fr_active)
        return;

    ss->fr_active = 1;
    ss->recover_seq = ss->snd_nxt;

    if (ss->cc_ops->on_loss)
        ss->cc_ops->on_loss(ss);
}

static uint16_t sscp_sack_build(struct sscp_stream *ss, uint8_t *out)
{
    uint32_t map[SSCP_SACK_MAX_WORDS];
    struct sscp_sack_ext *ext;
    struct rb_node *node;
    struct sscp_buf *buf;
    uint32_t base_id;
    uint32_t bit_offset;
    uint32_t net_word;
    uint16_t map_words = 0;
    uint16_t word_end;
    uint8_t *p;
    int word_idx;

    node = ss->rcv_buf_q.first_node;
    if (!node)
        return 0;

    memset(map, 0, sizeof(map));
    base_id = container_of(node, struct sscp_buf, rb)->pkt_id;

    for (; node != NULL; node = rb_next(node)) {
        buf = container_of(node, struct sscp_buf, rb);
        if (SEQ_LT(buf->pkt_id, base_id))
            continue;

        bit_offset = buf->pkt_id - base_id;
        if (bit_offset >= SSCP_SACK_MAX_BITS)
            break;

        bitmap_set(map, bit_offset);
        word_end = (uint16_t)((bit_offset >> 5) + 1U);
        map_words = max(map_words, word_end);
    }

    ext = (struct sscp_sack_ext *)out;
    ext->base_id   = htonl(base_id);
    ext->map_words = htons(map_words);

    p = out + sizeof(*ext);
    for (word_idx = 0; word_idx < map_words; word_idx++) {
        net_word = htonl(map[word_idx]);
        memcpy(p, &net_word, sizeof(net_word));
        p += sizeof(net_word);
    }

    return (uint16_t)SSCP_SACK_LEN(map_words);
}

static int sscp_sack_decode(const struct sscp_buf *sb_ack,
                            uint32_t *base_id,
                            uint16_t *map_words,
                            uint32_t *map)
{
    const struct sscp_hdr *sh;
    const struct sscp_sack_ext *ext;
    const uint8_t *p;
    uint16_t ext_len;
    uint16_t words;
    uint32_t net_word;
    int word_idx;

    if (!sb_ack || sb_ack->len < sizeof(*sh))
        return 0;

    sh = (const struct sscp_hdr *)sb_ack->data;
    if (!(ntohs(sh->flags) & SSCP_FLAG_SACK))
        return 0;

    ext_len = ntohs(sh->len);
    if (ext_len < sizeof(*ext) || sb_ack->len < sizeof(*sh) + ext_len)
        return 0;

    ext = (const struct sscp_sack_ext *)(sb_ack->data + sizeof(*sh));
    words = ntohs(ext->map_words);
    if (words == 0 || words > SSCP_SACK_MAX_WORDS)
        return 0;
    if (ext_len != SSCP_SACK_LEN(words))
        return 0;

    p = sb_ack->data + sizeof(*sh) + sizeof(*ext);
    for (word_idx = 0; word_idx < words; word_idx++) {
        memcpy(&net_word, p, sizeof(net_word));
        map[word_idx] = ntohl(net_word);
        p += sizeof(net_word);
    }

    *base_id = ntohl(ext->base_id);
    *map_words = words;
    return 1;
}

/* Find highest valid SACKed packet id <= ss->snd_pkt_seq. */
static int sscp_sack_highest_id(struct sscp_stream *ss, uint32_t base_id,
                                uint32_t map_bits, const uint32_t *map,
                                uint32_t *highest_id)
{
    uint32_t span;
    uint32_t nbits;
    int last_bit;

    if (SEQ_LT(ss->snd_pkt_seq, base_id))
        return 0;

    span = ss->snd_pkt_seq - base_id;
    nbits = min(span + 1U, map_bits);

    last_bit = bitmap_last_bit(map, nbits);
    if (last_bit < 0)
        return 0;

    *highest_id = base_id + (uint32_t)last_bit;
    return 1;
}

/* Mark SACKed packets, pair Form B sample, and feed RACK timestamps. */
static void sscp_sack_mark(struct sscp_stream *ss, uint32_t base_id,
                           uint32_t map_bits, const uint32_t *map,
                           uint32_t highest_id)
{
    struct list_node *node;
    struct sscp_buf *sb;
    uint32_t now = sscp_now_time();

    for (node = ss->snd_q.next; node != &ss->snd_q; node = node->next) {
        sb = container_of(node, struct sscp_buf, list);
        if (SEQ_GEQ(sb->seq, ss->snd_nxt) || SEQ_GT(sb->pkt_id, highest_id))
            break;
        if (!SEQ_GEQ(sb->pkt_id, base_id) ||
            !bitmap_test(map, map_bits, sb->pkt_id - base_id))
            continue;

        if (ss->rtt_updated && ss->rtt_echo_pkt_id != 0U &&
            sb->pkt_id == ss->rtt_echo_pkt_id) {
            if (!sb->retransmitted && sb->tx_inflight > 0U &&
                ss->cc_ops->on_sample) {
                ss->cc_ops->on_sample(ss, sb->tx_inflight);
            }
            ss->rtt_echo_pkt_id = 0;
            ss->rtt_updated = 0;
        }
        if (!sb->sacked) {
            sb->sacked = 1;
            ss->sacked_bytes += SSCP_BUF_PLEN(sb);
            sscp_rack_update(ss, sb, now, 1);
        }
    }
}

static int sscp_handle_sack(struct sscp_stream *ss,
                            const struct sscp_buf *sb_ack)
{
    uint32_t map[SSCP_SACK_MAX_WORDS];
    uint32_t base_id;
    uint32_t map_bits;
    uint32_t highest_id;
    uint16_t map_words;
    struct sscp_buf *head;

    if (list_empty(&ss->snd_q))
        return 0;
    if (!sscp_sack_decode(sb_ack, &base_id, &map_words, map))
        return 0;

    map_bits = map_words * BITMAP_WORD_BITS;
    if (!sscp_sack_highest_id(ss, base_id, map_bits, map, &highest_id))
        return 0;

    head = container_of(ss->snd_q.next, struct sscp_buf, list);
    if (SEQ_LT(highest_id, head->pkt_id))
        return 0;

    sscp_sack_mark(ss, base_id, map_bits, map, highest_id);
    return 1;
}

static void sscp_exit_recovery(struct sscp_stream *ss, uint32_t ack)
{
    if (!ss->fr_active || !SEQ_GEQ(ack, ss->recover_seq))
        return;

    ss->fr_active = 0;
    ss->recover_seq = 0;
}

static void sscp_retrans_timer_reset(struct sscp_stream *ss)
{
    sscp_timer_delete(&ss->t_retrans);
    if (ss->snd_una == ss->snd_nxt)
        return;

    sscp_timer_create(&ss->t_retrans, sscp_timer_retrans_cb, ss, ss->rto);
}

static void sscp_timer_rack_cb(void *arg);

/* RFC 8985 Sec 6.2: reordering window for a candidate unacked segment. */
static uint32_t sscp_rack_pkt_reo_wnd(const struct sscp_stream *ss,
                                      const struct sscp_buf *sb,
                                      uint32_t end_seq)
{
    uint32_t min_rtt;
    uint32_t wnd;

    /* Instant loss when >= 3 segments passed on an in-order path. */
    if (!sb->retransmitted && !ss->rack_reord &&
        SEQ_GEQ(ss->rack_fack, end_seq + 3U * (uint32_t)MSS))
        return 0U;

    min_rtt = ss->rtt_base ? ss->rtt_base : ss->srtt;
    wnd = min_rtt >> 2;
    if (sb->retransmitted) {
        uint32_t jit = (ss->rttvar << 1) + SSCP_ACK_DELAY_MS;

        wnd = max(wnd, jit);
        return min(wnd, ss->rto);
    }

    wnd = max(wnd, SSCP_TICK_SCALE);
    if (ss->srtt > 0U)
        wnd = min(wnd, ss->srtt);
    return wnd;
}

static void sscp_rack_arm_timer(struct sscp_stream *ss, uint32_t delay)
{
    sscp_timer_delete(&ss->t_rack);
    if (delay > 0U)
        sscp_timer_create(&ss->t_rack, sscp_timer_rack_cb, ss, delay);
}

/* RFC 8985 Sec 7.3: PTO margin at least min_rtt/4 to avoid spurious retries. */
static uint32_t sscp_rack_pto(const struct sscp_stream *ss)
{
    uint32_t min_rtt = ss->rtt_base ? ss->rtt_base : ss->srtt;
    uint32_t margin;
    uint32_t jit;
    uint32_t pto;
    uint32_t hi = ss->rto + SSCP_ACK_DELAY_MS;

    if (ss->srtt == 0U)
        return hi;
    jit = (ss->rttvar << 1) + SSCP_ACK_DELAY_MS;
    margin = max(min_rtt >> 2, jit);
    pto = ss->srtt + margin;
    return min(pto, hi);
}

/* RFC 8985 Sec 7.2-7.3: mark and retransmit time-expired gaps, arm timer. */
static int sscp_rack_detect_loss(struct sscp_stream *ss)
{
    struct list_node *node;
    struct sscp_buf *sb;
    uint32_t now = sscp_now_time();
    uint32_t min_rem = 0;
    int sent = 0;

    if (!ss->rack_active || list_empty(&ss->snd_q)) {
        sscp_timer_delete(&ss->t_rack);
        return 0;
    }

    for (node = ss->snd_q.next; node != &ss->snd_q; node = node->next) {
        uint32_t end_seq;
        uint32_t expire;
        uint32_t rem;

        sb = container_of(node, struct sscp_buf, list);
        if (SEQ_GEQ(sb->seq, ss->snd_nxt))
            break;
        if (sb->sacked)
            continue;

        end_seq = sb->seq + SSCP_BUF_PLEN(sb);
        if (SEQ_GT(end_seq, ss->rack_fack))
            break;

        if (sscp_rack_sent_after(ss->rack_xmit_ts, ss->rack_end_seq,
                                 sb->last_tx_time, end_seq)) {
            uint32_t reo_wnd = sscp_rack_pkt_reo_wnd(ss, sb, end_seq);

            expire = sb->last_tx_time + ss->rack_rtt + reo_wnd;
        } else if (sb->retransmitted) {
            /* TLP/PTO fallback when cwnd-stalled HOL retry blocks newer ACKs. */
            expire = sb->last_tx_time + sscp_rack_pto(ss);
        } else {
            continue;
        }

        if (SEQ_GEQ(now, expire)) {
            if (sent < RETRANS_GAP_MAX) {
                if (sscp_output_data(ss, sb) < 0) {
                    min_rem = SSCP_TICK_SCALE;
                    break;
                }
                sscp_enter_recovery(ss);
                sb->retransmitted = 1;
                sb->tx_inflight = 0;
                ss->rtx_cnt++;
                sent++;
            }
            continue;
        }

        rem = (uint32_t)(expire - now);
        if (min_rem == 0U || rem < min_rem)
            min_rem = rem;
    }

    sscp_rack_arm_timer(ss, min_rem);
    return sent;
}

/* Highest-sequence already-transmitted unsacked segment for TLP. */
static struct sscp_buf *sscp_tlp_tail(struct sscp_stream *ss)
{
    struct list_node *node;
    struct sscp_buf *sb;

    if (list_empty(&ss->snd_q))
        return NULL;

    node = ss->snd_q.prev;
    if (ss->schedule_next != NULL)
        node = ss->schedule_next->list.prev;

    while (node != &ss->snd_q) {
        sb = container_of(node, struct sscp_buf, list);
        if (SEQ_LT(sb->seq, ss->snd_nxt) && !sb->sacked)
            return sb;
        node = node->prev;
    }
    return NULL;
}

/* RFC 8985 Sec 7.3: arm tail loss probe on t_rack when idle waiting for ACKs. */
static void sscp_tlp_arm(struct sscp_stream *ss)
{
    struct sscp_buf *tail;
    uint32_t now;
    uint32_t pto;
    uint32_t expire;
    uint32_t delay;

    if (ss->state != SSCP_ESTABLISHED || ss->t_rack.active ||
        ss->fr_active || ss->tlp_sent || ss->timeout_count != 0U ||
        ss->pacing_next != NULL)
        return;
    if (ss->snd_una == ss->snd_nxt || ss->srtt == 0U || !ss->t_retrans.active)
        return;

    tail = sscp_tlp_tail(ss);
    if (!tail)
        return;

    now = sscp_now_time();
    pto = max(sscp_rack_pto(ss), 10U * SSCP_TICK_SCALE);
    expire = tail->last_tx_time + pto;
    if (!SEQ_LT(expire, ss->t_retrans.expire))
        return;

    delay = SSCP_TICK_SCALE;
    if (SEQ_GT(expire, now))
        delay = expire - now;
    sscp_rack_arm_timer(ss, delay);
}

static void sscp_tlp_probe(struct sscp_stream *ss)
{
    struct sscp_buf *tail;
    uint32_t now;
    uint32_t pto;
    uint32_t expire;

    if (ss->fr_active || ss->tlp_sent || ss->timeout_count != 0U ||
        ss->pacing_next != NULL || ss->snd_una == ss->snd_nxt)
        return;

    tail = sscp_tlp_tail(ss);
    if (!tail)
        return;

    now = sscp_now_time();
    pto = max(sscp_rack_pto(ss), 10U * SSCP_TICK_SCALE);
    expire = tail->last_tx_time + pto;
    if (SEQ_LT(now, expire)) {
        sscp_tlp_arm(ss);
        return;
    }

    if (sscp_output_data(ss, tail) < 0) {
        sscp_rack_arm_timer(ss, SSCP_TICK_SCALE);
        return;
    }

    ss->tlp_sent = 1;
    tail->retransmitted = 1;
    tail->tx_inflight = 0;
    ss->rtx_cnt++;
}

static void sscp_timer_rack_cb(void *arg)
{
    struct sscp_stream *ss = arg;
    int sent;

    if (ss->state != SSCP_ESTABLISHED || list_empty(&ss->snd_q))
        return;

    sent = sscp_rack_detect_loss(ss);
    if (sent > 0) {
        sscp_retrans_timer_reset(ss);
        return;
    }
    if (!ss->t_rack.active)
        sscp_tlp_probe(ss);
}

static int sscp_handle_dupack(struct sscp_stream *ss)
{
    int sent = 0;

    if (!SEQ_LT(ss->snd_una, ss->snd_nxt))
        return 0;

    if (ss->dup_acks < UINT8_MAX)
        ss->dup_acks++;

    if (ss->dup_acks >= 3 && !ss->fr_active) {
        sscp_enter_recovery(ss);
        sent = sscp_retransmit(ss);
        ss->dup_acks = 0;
    }
    return sent;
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
    uint32_t acked;
    int has_sack;
    int rexmit_sent;

    if (SEQ_LT(ack, ss->snd_una) || SEQ_GT(ack, ss->snd_nxt))
        goto out;

    old_una = ss->snd_una;
    if (SEQ_GT(ack, old_una)) {
        acked = ack - old_una;
        sscp_exit_recovery(ss, ack);
        if (ss->cc_ops->on_ack)
            ss->cc_ops->on_ack(ss, acked);
        ss->rto_recovery = 0;
    }

    ss->snd_una = ack;
    ss->snd_wnd = wnd;
    if (ss->rto == SSCP_RTO_MAX && ss->rto_recovery < 31U)
        ss->rto_recovery++;

    sscp_snd_buf_free(ss, ack);
    has_sack = sscp_handle_sack(ss, sb_ack);
    rexmit_sent = sscp_rack_detect_loss(ss);

    // New data ACKed
    if (SEQ_GT(ss->snd_una, old_una)) {
        ss->timeout_count = 0;
        ss->dup_acks = 0;
        ss->tlp_sent = 0;
        sscp_retrans_timer_reset(ss);
        goto out;
    }

    // No new ACK: SACKed holes are owned by RACK; plain dupACK uses 3-dupACK.
    if (!has_sack)
        rexmit_sent += sscp_handle_dupack(ss);
    if (rexmit_sent > 0)
        sscp_retrans_timer_reset(ss);

out:
    if (!list_empty(&ss->snd_q)) {
        sscp_output(ss);
        sscp_tlp_arm(ss);
    } else if (ss->close_pending) {
        sscp_send_fin(ss);
    }
}

/*
 *If we send data or ping, return ack.
 */
static void sscp_output_ack(struct sscp_stream *ss, struct sscp_hdr *data_sh)
{
    uint8_t pkt[SSCP_ACK_PKT_MAX];
    struct sscp_hdr *sh;
    uint16_t ext_len;
    size_t total_len;

    sh = (struct sscp_hdr *)pkt;
    memset(sh, 0, sizeof(*sh));

    sh->seq = htonl(ss->snd_nxt);
    sh->ack = htonl(ss->rcv_nxt);
    sh->wnd = htonl(ss->rcv_wnd);
    sh->flags = htons(SSCP_FLAG_ACK);
    sh->fd = htonl(ss->dst_fd);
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
        sh->flags |= htons(SSCP_FLAG_SACK);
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
static int sscp_output_data(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_hdr *hdr = (struct sscp_hdr *)sb->data;
    uint32_t now = sscp_now_time();
    uint32_t flight;
    int rc;

    hdr->seq    = htonl(sb->seq);
    hdr->ack    = htonl(ss->rcv_nxt);
    hdr->pkt_id = htonl(sb->pkt_id);
    hdr->wnd    = htonl(ss->rcv_wnd);
    hdr->len    = htons((uint16_t)SSCP_BUF_PLEN(sb));
    hdr->flags  = htons(SSCP_FLAG_DATA);
    hdr->fd     = htonl(ss->dst_fd);
    hdr->time_val = htonl(now);

    hdr->cksum = 0;
    hdr->cksum = in_checksum(sb->data, sb->len);

    sscp_debug_dump_tx("DATA", sb->data, sb->len);
    sscp_dump_hdr(ss, "DATA", hdr);
    rc = ss->st_class->send(ss->st_class->user, sb->data, sb->len);
    if (rc < 0)
        return -1;

    if (!sb->retransmitted && sb->tx_inflight == 0U) {
        flight = 0;
        if (SEQ_GT(ss->snd_nxt, ss->snd_una))
            flight = ss->snd_nxt - ss->snd_una;
        sb->tx_inflight = flight + SSCP_BUF_PLEN(sb);
    }

    sb->last_tx_time = now;
    ss->packet_count++;
    ss->packet_bytes += SSCP_BUF_PLEN(sb);
    return 0;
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
        if (ss->snd_una == ss->snd_nxt && ss->cc_ops->on_tx_start)
            ss->cc_ops->on_tx_start(ss);
    }
    while (ss->schedule_next) {
        struct sscp_buf *sb;
        struct list_node *next;
        uint32_t frag_len;

        sb = ss->schedule_next;
        next = sb->list.next;
        frag_len = SSCP_BUF_PLEN(sb);

        if (frag_len > available)
            break;

        //Maybe data sent all, so we need to check it.
        if (!ss->pacing_next) {
            ss->pacing_next = sb;
        }

        sb->sent_time = ss->pacing_next_time;
        if (ss->cc_ops->pacing_time)
            ss->pacing_next_time += ss->cc_ops->pacing_time(ss, sb, frag_len);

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
    uint32_t due;
    uint32_t frag_len;
    uint32_t end_seq;
    struct sscp_buf *sb;
    struct sscp_buf *next_buf;
    struct list_node *next;
    int sent_any = 0;

    now = sscp_now_time();
    while (ss->pacing_next != NULL) {
        sb = ss->pacing_next;
        due = (uint32_t)(sb->sent_time >> SSCP_PACING_SHIFT);
        if (SEQ_GT(due, now))
            break;

        frag_len = SSCP_BUF_PLEN(sb);
        end_seq = sb->seq + frag_len;
        if (sscp_output_data(ss, sb) < 0) {
            sb->sent_time = (uint64_t)(now + SSCP_TICK_SCALE) << SSCP_PACING_SHIFT;
            break;
        }

        if (SEQ_GT(end_seq, ss->snd_nxt))
            ss->snd_nxt = end_seq;

        next = sb->list.next;
        ss->pacing_next = NULL;
        if (next != &ss->snd_q) {
            next_buf = container_of(next, struct sscp_buf, list);
            if (next_buf != ss->schedule_next)
                ss->pacing_next = next_buf;
        }
        sent_any = 1;
    }

    if (sent_any) {
        ss->tlp_sent = 0;
        if (!ss->t_retrans.active && ss->snd_una != ss->snd_nxt)
            sscp_timer_create(&ss->t_retrans, sscp_timer_retrans_cb, ss, ss->rto);
        sscp_tlp_arm(ss);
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

    if (!ss || ss->state != SSCP_CLOSED || ss->close_pending || (len && !data))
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
    uint32_t flight;
    uint32_t win;
    int rc;

    if (!ss) return -1;
    if (ss->state != SSCP_ESTABLISHED || ss->close_pending) return -1;
    if (!len) return 0;
    if (!buf) return -1;

    flight = ss->snd_nxt - ss->snd_una;
    win = ss->snd_wnd;
    if (flight >= win) return SSCP_ERR_NOBUF;

    rc = sscp_enqueue(ss, buf, len, (uint32_t)MSS);
    if (rc != 0)
        return rc;

    sscp_output(ss);
    return 0;
}

static void sscp_commit_pending(struct sscp_stream *ss, struct list_node *pending)
{
    struct sscp_buf *sb;

    while (!list_empty(pending)) {
        sb = container_of(pending->next, struct sscp_buf, list);
        list_remove(&sb->list);
        sb->pkt_id = ++ss->snd_pkt_seq;
        queue_enqueue(&ss->snd_q, &sb->list);
        ss->snd_q_count++;
        if (!ss->schedule_next)
            ss->schedule_next = sb;
    }
}

static void sscp_free_pending(struct list_node *pending)
{
    struct sscp_buf *sb;

    while (!list_empty(pending)) {
        sb = container_of(pending->next, struct sscp_buf, list);
        list_remove(&sb->list);
        sscp_free(sb);
    }
}

static int sscp_enqueue(struct sscp_stream *ss, const void *buf, size_t len,
                        uint32_t first_mss)
{
    struct list_node pending;
    struct sscp_buf *sb;
    const uint8_t *src = buf;
    size_t off = 0;
    size_t required = 0;
    uint32_t frag;
    uint32_t total;
    int err = 0;

    if (len > SEND_MEM_MAX - ss->snd_wmem)
        return SSCP_ERR_NOBUF;

    list_node_init(&pending);
    while (off < len) {
        frag = MSS;
        if (off == 0)
            frag = first_mss;
        if (len - off < frag)
            frag = (uint32_t)(len - off);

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

        sb->len             = sizeof(struct sscp_hdr) + frag;
        sb->seq             = ss->snd_seq_q + (uint32_t)off;
        sb->pacing_work_q32 = 0;
        sb->tx_inflight     = 0;
        sb->dir             = SSCP_DIR_SEND;
        sb->retransmitted   = 0;

        memcpy(SSCP_BUF_PAYLOAD(sb), src + off, frag);
        queue_enqueue(&pending, &sb->list);
        required += total;
        off += frag;
    }

    sscp_commit_pending(ss, &pending);
    ss->snd_seq_q += (uint32_t)len;
    ss->snd_wmem += (uint32_t)required;
    return 0;

free:
    sscp_free_pending(&pending);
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

static void sscp_enter_established(struct sscp_stream *ss, const struct sscp_hdr *sh)
{
    sscp_hs_rtt_sample(ss);
    sscp_timer_delete(&ss->t_retrans);
    ss->retry = 0;
    ss->snd_wnd = ntohl(sh->wnd);
    ss->state = SSCP_ESTABLISHED;
    sscp_timer_create(&ss->t_persist, sscp_timer_persist_cb, ss, PERSIST_INTERVAL);
}

static int sscp_syn_sent_validate(struct sscp_stream *ss, struct sscp_buf *sb, uint32_t ack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    struct sscp_buf *sb0;
    uint32_t early_end = ss->snd_una;
    uint32_t cookie;

    if (ss->cookie && !list_empty(&ss->snd_q)) {
        sb0 = container_of(ss->snd_q.next, struct sscp_buf, list);
        early_end = sb0->seq + SSCP_BUF_PLEN(sb0);
    }

    switch (ntohs(sh->flags)) {
    case SSCP_FLAG_CONNECT_ACK:
        if (sb->len != sizeof(*sh) + sizeof(uint32_t))
            return 0;
        if (!SEQ_EQ(ack, ss->snd_una) && !SEQ_EQ(ack, early_end))
            return 0;
        memcpy(&cookie, sb->data + sizeof(*sh), sizeof(cookie));
        ss->cookie = ntohl(cookie);
        return 1;

    case SSCP_FLAG_DATA:
        if (SEQ_EQ(early_end, ss->snd_una))
            return 0;
        if (!SEQ_EQ(ack, early_end) || ntohl(sh->pkt_id) != 1U)
            return 0;
        return 1;

    default:
        return 0;
    }
}

static void sscp_syn_sent_process(struct sscp_stream *ss, struct sscp_buf *sb, uint32_t ack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;

    if (!sscp_syn_sent_validate(ss, sb, ack))
        goto free;

    sscp_enter_established(ss, sh);
    ss->irs = ntohl(sh->seq);
    ss->rcv_nxt = ss->irs;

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

    if (ntohs(sh->flags) == SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }
    if (list_empty(&ss->snd_q))
        sscp_output_ack(ss, NULL);
free:
    sscp_buf_free(ss, sb);
}

static void sscp_syn_recv_process(struct sscp_stream *ss, struct sscp_buf *sb, uint32_t ack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    uint16_t flags = ntohs(sh->flags);
    uint16_t expected = SSCP_FLAG_ACK | SSCP_FLAG_DATA;

    if (flags == SSCP_FLAG_CONNECT && SEQ_EQ(ntohl(sh->seq), ss->irs)) {
        if (!ss->retry)
            ss->retry = 1;
        sscp_output_ctrl(ss);
        goto free;
    }

    if (!(flags & expected) || !SEQ_EQ(ack, ss->snd_nxt))
        goto free;

    sscp_enter_established(ss, sh);
    ss->snd_una = ack;

    if (flags & SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }
    if (flags & SSCP_FLAG_FIN)
        sscp_process_fin(ss, sh);
free:
    sscp_buf_free(ss, sb);
}

static int sscp_est_handle_hs(struct sscp_stream *ss, const struct sscp_hdr *sh)
{
    switch (ntohs(sh->flags)) {
    case SSCP_FLAG_CONNECT:
        if (SEQ_EQ(ntohl(sh->seq), ss->irs))
            sscp_output_hs(ss, SSCP_FLAG_CONNECT_ACK, 0, NULL, 0);
        return 1;

    case SSCP_FLAG_CONNECT_ACK:
        if (SEQ_EQ(ntohl(sh->seq), ss->irs))
            sscp_output_ack(ss, NULL);
        return 1;

    default:
        return 0;
    }
}

/*
 * Only a pure ACK (with or without optional SACK) carries an echoed
 * DATA timestamp.
 *
 * FIN|ACK and other control packets do not carry an RTT echo.
 * Reading their time_val would interpret an unrelated or
 * uninitialized value as a send timestamp and could make the
 * unsigned subtraction wrap to a value near UINT32_MAX.
 */
static void sscp_ack_rtt_sample(struct sscp_stream *ss, const struct sscp_hdr *sh)
{
    uint32_t time_val;
    uint32_t now;
    uint32_t sample;

    if ((ntohs(sh->flags) & ~SSCP_FLAG_SACK) != SSCP_FLAG_ACK)
        return;

    time_val = ntohl(sh->time_val);
    if (time_val == 0)
        return;

    now = sscp_now_time();
    sample = 1U;
    if (SEQ_GT(now, time_val))
        sample = now - time_val;
    /* Discard absurd samples (e.g., OS sleep/suspend clock jumps). */
    if (sample > SSCP_RTT_SAMPLE_MAX)
        return;

    ss->rtt_sample = sample;
    ss->rtt_updated = 1;
    ss->rtt_echo_pkt_id = ntohl(sh->pkt_id);
    sscp_update_rtt_base(ss);
    sscp_update_rtt(ss);
}

static void sscp_est_handle_ack(struct sscp_stream *ss, struct sscp_buf *sb,
                                uint32_t ack, uint32_t wnd)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;

    if (ss->state == SSCP_FIN_WAIT || ss->state == SSCP_LAST_ACK) {
        if (ss->t_retrans.active && SEQ_EQ(ack, ss->snd_nxt)) {
            sscp_timer_delete(&ss->t_retrans);
            ss->retry = 0;
            ss->snd_una = ack;
        }
        return;
    }

    ss->rtt_updated = 0;
    ss->rtt_echo_pkt_id = 0;
    if (!SEQ_LT(ack, ss->snd_una) && !SEQ_GT(ack, ss->snd_nxt))
        sscp_ack_rtt_sample(ss, sh);
    sscp_process_ack(ss, sb, ack, wnd);
    ss->rtt_updated = 0;
    ss->rtt_echo_pkt_id = 0;
}

/*
 * Complete connection close without discarding unread receive data.
 * If rcv_data_q still holds bytes, stop all timers and keep the stream
 * alive in SSCP_CLOSED until sscp_recv() drains it or sscp_close() frees it.
 */
static void sscp_finish_close(struct sscp_stream *ss)
{
    ss->state = SSCP_CLOSED;
    if (list_empty(&ss->rcv_data_q)) {
        sscp_stream_free(ss);
        return;
    }

    ss->close_pending = 1;
    sscp_timer_delete(&ss->t_retrans);
    sscp_timer_delete(&ss->t_persist);
    sscp_timer_delete(&ss->t_pacing);
    sscp_timer_delete(&ss->t_ack);
    sscp_timer_delete(&ss->t_rack);
    while (ss->rcv_buf_q.rb_node) {
        struct rb_node *node = rb_first(&ss->rcv_buf_q);
        struct sscp_buf *sb = container_of(node, struct sscp_buf, rb);
        rb_remove_node(&ss->rcv_buf_q, node);
        sscp_buf_free(ss, sb);
    }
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
    uint16_t flags = ntohs(sh->flags);

    if (sscp_est_handle_hs(ss, sh)) {
        sscp_buf_free(ss, sb);
        return;
    }

    if (flags & SSCP_FLAG_ACK)
        sscp_est_handle_ack(ss, sb, ack, wnd);
    if (flags & SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }
    if (flags & SSCP_FLAG_PING)
        sscp_output_ack(ss, NULL);
    if (flags & SSCP_FLAG_FIN)
        sscp_process_fin(ss, sh);

    sscp_buf_free(ss, sb);
    if (ss->state == SSCP_LAST_ACK && !ss->t_retrans.active)
        sscp_finish_close(ss);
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

    if (sb->len < hs_len || ntohs(sh->flags) != SSCP_FLAG_CONNECT)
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
    uint32_t ack;
    uint32_t wnd;
    uint16_t calc;

    (void)ctx;
    if (!buf || len < sizeof(struct sscp_hdr) || len > MTU)
        return SSCP_ERR_GENERIC;

    sscp_debug_dump_rx(buf, len);

    sh = (struct sscp_hdr *)buf;
    if (ntohs(sh->len) != len - sizeof(struct sscp_hdr))
        return SSCP_ERR_GENERIC;

    calc = in_checksum(buf, len);
    if (calc != 0)
        return -1;

    ack = ntohl(sh->ack);
    wnd = ntohl(sh->wnd);

    ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)ntohl(sh->fd));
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
        if (ss->close_pending) {
            sscp_buf_free(ss, sb);
            break;
        }
        sscp_accept_connect(ss, sb);
        break;
    case SSCP_SYN_SENT:
        sscp_syn_sent_process(ss, sb, ack);
        break;
    case SSCP_SYN_RECV:
        sscp_syn_recv_process(ss, sb, ack);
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
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    struct list_node *node;
    struct sscp_buf *sb;
    uint8_t *dst = buf;
    uint8_t *payload;
    size_t copied = 0;
    uint32_t total_payload;
    uint32_t payload_len;
    uint32_t take;
    uint32_t old_wnd;

    if (!ss) return -1;

    while (copied < len && !list_empty(&ss->rcv_data_q)) {
        node = ss->rcv_data_q.next;
        sb = container_of(node, struct sscp_buf, list);

        total_payload = SSCP_BUF_PLEN(sb);
        payload_len   = total_payload - sb->payload_off;
        take          = payload_len;
        if (len - copied < take)
            take = (uint32_t)(len - copied);

        payload = SSCP_BUF_PAYLOAD(sb) + sb->payload_off;
        memcpy(dst + copied, payload, take);
        copied += take;

        if (take == payload_len) {
            list_remove(node);
            sscp_buf_free(ss, sb);
        } else {
            sb->payload_off += take;
        }
    }

    if (copied > ss->sb_cc)
        ss->sb_cc = 0;
    else
        ss->sb_cc -= (uint32_t)copied;

    old_wnd = ss->rcv_wnd;
    sscp_update_rcv_wnd(ss);
    if (ss->state == SSCP_CLOSED && ss->close_pending) {
        if (list_empty(&ss->rcv_data_q))
            sscp_stream_free(ss);
        return (int)copied;
    }
    if (old_wnd == 0 && ss->rcv_wnd > 0)
        sscp_output_ack(ss, NULL);

    return (int)copied;
}

int sscp_is_closed(int fd)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);

    if (!ss)
        return 1;
    return ss->state == SSCP_CLOSED && list_empty(&ss->rcv_data_q);
}

struct sscp_bp {
    uint64_t work_sum_q32;
    uint32_t gain_q16;
    uint32_t next_tick;
};

static void sscp_bp_init(struct sscp_bp *bp)
{
    bp->work_sum_q32 = 0;
    bp->gain_q16 = SSCP_GAIN_ONE_Q16;
    bp->next_tick = sscp_now_time();
}

static void sscp_bp_reset(struct sscp_bp *bp)
{
    bp->gain_q16 = SSCP_GAIN_ONE_Q16;
    bp->next_tick = sscp_now_time();
}

static void sscp_bp_update_gain(const struct sscp_stream *ss,
                                struct sscp_bp *bp)
{
    uint32_t now;
    uint64_t gain;

    if (ss->fr_active || ss->timeout_count)
        return;
    now = sscp_now_time();
    if (!SEQ_GEQ(now, bp->next_tick))
        return;
    gain = (bp->work_sum_q32 + (1ULL << 15)) >> 16;
    bp->gain_q16 = (uint32_t)max(gain, (uint64_t)SSCP_GAIN_ONE_Q16);
    bp->next_tick = now + ss->srtt;
}

static uint64_t sscp_bp_interval(const struct sscp_stream *ss,
                                 const struct sscp_bp *bp,
                                 uint32_t frag_len)
{
    uint32_t rtt;
    uint64_t reciprocal_q32;

    if (!ss->srtt)
        return (uint64_t)SSCP_TICK_SCALE << SSCP_PACING_SHIFT;

    rtt = ss->srtt + min(ss->rtt_jitter >> 1, ss->srtt >> 2);
    reciprocal_q32 = ((uint64_t)SSCP_GAIN_ONE_Q16 << SSCP_PACING_SHIFT) / bp->gain_q16;
    return ((uint64_t)frag_len * rtt * reciprocal_q32) / ss->cwnd;
}

/* Shared pacing work helper: converts predicted (w, next_w) into Q32 work. */
static uint64_t sscp_pacing_work_from_window(const struct sscp_stream *ss,
                                             uint64_t w,
                                             uint64_t next_w,
                                             uint32_t frag_len)
{
    uint32_t dw;

    w = min(w, (uint64_t)CWND_WIN_MAX);
    next_w = min(next_w, (uint64_t)CWND_WIN_MAX);
    if (next_w < 1ULL)
        next_w = 1ULL;
    dw = min(ss->snd_wnd, (uint32_t)next_w) - min(ss->snd_wnd, (uint32_t)w);
    return (((uint64_t)frag_len + (uint64_t)dw) << 32) / next_w;
}

/*
 * Congestion control starts here.
 * We keep the whole stack in one sscp.c + sscp.h on purpose: reading and
 * thinking through everything in a single file is much easier.
 * Even in one file, mechanism and policy stay strictly split: the core only
 * talks through ss->cc_ops, each algorithm owns its own cc_ctx, and algorithms
 * do not cross-call each other.
 */
#include <math.h>
//if you want to know why, please see docs.

/*
 * Hysteresis boundaries:
 *   q_low  = 2/5 = 0.4  -> 26214
 *   q_high = 3/5 = 0.6  -> 39321
 *   65535 is exactly divisible by 5.
 *
 * Delay logit calibration:
 *   logit(0.4) = -ln(1.5)               -> Q16.16: -26573
 *   logit(0.6) - logit(0.4) = 2*ln(1.5) -> Q16.16:  53145
 *   gamma = -1.5 * ln(1.5) (invariant)  -> Q16.16: -39859
 *   Initial span = 24 ms: d_L = 6 ms, d_H = 30 ms, beta_d -> Q16.16: 2214
 */
#define SSCP_Q_LOW_U16                ((uint16_t)26214U)
#define SSCP_Q_HIGH_U16               ((uint16_t)39321U)
#define SSCP_Q_HIGH_F                 0.6f

#define SSCP_PROB_CWND_MIN_SEGS       2U
#define SSCP_PROB_C_INC               1.0f
#define SSCP_PROB_BETA_DEC            0.30f
#define SSCP_PROB_BETA_P              10.14f
#define SSCP_PROB_JITTER_K            1.5f

#define SSCP_LOGIT_46_SPAN_Q16        53145U
#define SSCP_PROB_BETA_DEFAULT_Q16    2214
#define SSCP_PROB_GAMMA_DEFAULT_Q16   (-39859)
#define SSCP_PROB_SPAN_INIT_MS        24.0f

#define SSCP_PROB_ALPHA0              0.125
#define SSCP_PROB_UPD_RTTS            25U
#define SSCP_PROB_MIN_SAMPLES         10U
#define SSCP_PROB_ENV_MIN_MS          (20U * SSCP_TICK_SCALE)
#define SSCP_PROB_ENV_MAX_MS          (50U * SSCP_TICK_SCALE)

static inline uint16_t logistic(int32_t z)
{
    float zf = (float)z / 65536.0f;
    float qf;

    zf = min(zf, 20.0f);
    zf = max(zf, -20.0f);
    qf = 1.0f / (1.0f + expf(-zf));
    return (uint16_t)(qf * 65535.0f);
}

enum sscp_prob_phase {
    SSCP_PROB_PHASE_INC = 0,
    SSCP_PROB_PHASE_DEC = 1
};

struct sscp_prob_ctx {
    uint32_t ssthresh;
    uint32_t last_pkt_cnt;
    uint32_t last_rtx_cnt;
    uint32_t p;
    uint32_t p_ema;
    int32_t gamma_q16;
    int32_t beta_q16;
    float span_ms;
    uint16_t cong_q;
    uint16_t cong_q_ema;
    uint16_t cong_q_delay;
    uint8_t phase;
    uint32_t dec_until;

    /* Dual-window min-RTT envelope (suppresses link-layer jitter spikes) */
    uint32_t rtt_env_win_ts;
    uint32_t rtt_env_prev;
    uint32_t rtt_env_curr;

    /* Form B online Welford moments for (tx_inflight, rtt_sample) */
    uint32_t adapt_next_ts;
    uint32_t adapt_n;
    double adapt_mf;
    double adapt_mr;
    double adapt_m2f;
    double adapt_m2r;
    double adapt_cfr;
    double adapt_mr0;

    struct sscp_bp bp;
};

static void sscp_prob_adapt_reset(struct sscp_prob_ctx *pc)
{
    pc->adapt_n = 0;
    pc->adapt_mf = 0.0;
    pc->adapt_mr = 0.0;
    pc->adapt_m2f = 0.0;
    pc->adapt_m2r = 0.0;
    pc->adapt_cfr = 0.0;
    pc->adapt_mr0 = 0.0;
}

/*
 * Form B self-attribution span update:
 *   p_k   = r^2(tx_inflight, rtt) when cov > 0, else 0.
 *   S*    = alpha0 * r0 + 0.8 * (1 - p_k) * max(E[r] - r0, 0), in [0.1, 2*r0].
 *   S_new = 0.5 * (S_old + S*), beta_d = 2*ln(1.5) / S_new, gamma fixed.
 */
static void sscp_prob_adapt_commit(struct sscp_prob_ctx *pc)
{
    double p_k = 0.0;
    double excess = 0.0;
    double s_star;
    double s_max;
    double s_new;
    int32_t beta_q16;

    if (pc->adapt_n < SSCP_PROB_MIN_SAMPLES || pc->adapt_mr0 <= 0.0)
        return;

    if (pc->adapt_m2f > 1e-12 && pc->adapt_m2r > 1e-12 && pc->adapt_cfr > 0.0) {
        p_k = (pc->adapt_cfr * pc->adapt_cfr) / (pc->adapt_m2f * pc->adapt_m2r);
        p_k = min(p_k, 1.0);
    }

    if (pc->adapt_mr > pc->adapt_mr0)
        excess = pc->adapt_mr - pc->adapt_mr0;

    s_max = 2.0 * pc->adapt_mr0;
    s_star = SSCP_PROB_ALPHA0 * pc->adapt_mr0 + 0.8 * (1.0 - p_k) * excess;
    s_star = max(s_star, 0.1);
    s_star = min(s_star, s_max);

    if (pc->span_ms <= 0.0f)
        pc->span_ms = (float)(SSCP_PROB_ALPHA0 * pc->adapt_mr0);
    s_new = 0.5 * ((double)pc->span_ms + s_star);
    pc->span_ms = (float)s_new;

    beta_q16 = (int32_t)((double)SSCP_LOGIT_46_SPAN_Q16 / s_new + 0.5);
    pc->beta_q16 = max(beta_q16, 1);
    pc->gamma_q16 = SSCP_PROB_GAMMA_DEFAULT_Q16;
}

static void sscp_prob_on_sample(struct sscp_stream *ss, uint32_t tx_inflight)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;
    uint32_t now;
    uint32_t win_ticks;
    double scale = (double)SSCP_TICK_SCALE;
    double f_mss;
    double r_ms;
    double r0_ms;
    double inv_n;
    double df;
    double dr;

    if (ss->rtt_sample == 0 || ss->rtt_base == 0 || ss->state != SSCP_ESTABLISHED)
        return;

    now = sscp_now_time();
    if (pc->adapt_next_ts == 0) {
        win_ticks = ss->rtt_base * SSCP_PROB_UPD_RTTS;
        win_ticks = max(win_ticks, SSCP_TICK_SCALE);
        pc->adapt_next_ts = now + win_ticks;
    }

    f_mss = (double)tx_inflight / (double)MSS;
    r_ms  = (double)ss->rtt_sample / scale;
    r0_ms = (double)ss->rtt_base / scale;

    pc->adapt_n++;
    inv_n = 1.0 / (double)pc->adapt_n;
    df = f_mss - pc->adapt_mf;
    dr = r_ms  - pc->adapt_mr;
    pc->adapt_mf  += df * inv_n;
    pc->adapt_mr  += dr * inv_n;
    pc->adapt_m2f += df * (f_mss - pc->adapt_mf);
    pc->adapt_m2r += dr * (r_ms  - pc->adapt_mr);
    pc->adapt_cfr += df * (r_ms  - pc->adapt_mr);
    pc->adapt_mr0 += (r0_ms - pc->adapt_mr0) * inv_n;

    if (!SEQ_GEQ(now, pc->adapt_next_ts))
        return;

    win_ticks = ss->rtt_base * SSCP_PROB_UPD_RTTS;
    win_ticks = max(win_ticks, SSCP_TICK_SCALE);
    pc->adapt_next_ts = now + win_ticks;
    sscp_prob_adapt_commit(pc);
    sscp_prob_adapt_reset(pc);
}

static void sscp_prob_on_rtt(struct sscp_stream *ss)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;
    uint32_t rtt = ss->rtt_sample;
    uint32_t now;
    uint32_t win;

    if (rtt == 0)
        return;

    now = sscp_now_time();
    win = SSCP_PROB_ENV_MIN_MS;
    if (ss->rtt_base > 0)
        win = ss->rtt_base >> 2;
    win = max(win, SSCP_PROB_ENV_MIN_MS);
    win = min(win, SSCP_PROB_ENV_MAX_MS);

    if (pc->rtt_env_curr == 0) {
        pc->rtt_env_prev = rtt;
        pc->rtt_env_curr = rtt;
        pc->rtt_env_win_ts = now;
    } else if ((uint32_t)(now - pc->rtt_env_win_ts) >= win) {
        pc->rtt_env_prev = pc->rtt_env_curr;
        pc->rtt_env_curr = rtt;
        pc->rtt_env_win_ts = now;
    } else if (rtt < pc->rtt_env_curr) {
        pc->rtt_env_curr = rtt;
    }
}

static void sscp_prob_update_loss(struct sscp_stream *ss)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;
    uint32_t sent = ss->packet_count - pc->last_pkt_cnt;
    uint32_t lost = ss->rtx_cnt - pc->last_rtx_cnt;
    uint32_t wnd;
    uint64_t p_raw;
    uint32_t p_sample;

    /* Scale-invariant ~1/4 RTT loss sampling window (4 updates per RTT) */
    wnd = (ss->cwnd / (uint32_t)MSS) >> 2;
    wnd = max(wnd, 8U);
    wnd = min(wnd, 512U);
    if (sent < wnd)
        return;

    p_raw = ((uint64_t)lost << 16) / sent;
    p_sample = (uint32_t)min(p_raw, 65535ULL);

    /* Fast ~1 RTT EMA for prompt DEC release; slow ~4 RTT EMA for trigger */
    if (pc->p == 0)
        pc->p = p_sample;
    else
        pc->p = (pc->p * 3U + p_sample) >> 2;

    if (pc->p_ema == 0)
        pc->p_ema = p_sample;
    else
        pc->p_ema = (pc->p_ema * 15U + p_sample) >> 4;

    pc->last_pkt_cnt = ss->packet_count;
    pc->last_rtx_cnt = ss->rtx_cnt;
}

static uint32_t sscp_prob_rtt_filt(const struct sscp_stream *ss,
                                   const struct sscp_prob_ctx *pc)
{
    if (pc->rtt_env_curr == 0)
        return ss->srtt;
    if (pc->rtt_env_prev > 0 && pc->rtt_env_prev < pc->rtt_env_curr)
        return pc->rtt_env_prev;
    return pc->rtt_env_curr;
}

static uint32_t sscp_prob_rtt_est(const struct sscp_stream *ss)
{
    if (ss->srtt > 0)
        return ss->srtt;
    if (ss->rtt_base > 0)
        return ss->rtt_base;
    return SSCP_RTO_MIN;
}

/*
 * Decoupled asymmetric extreme-loss backstop + delay logit:
 *   p_eff = min(p_fast, p_ema)
 *   z     = max(gamma + beta_d * d_q, gamma + beta_p * p_eff^2 / (1 - p_eff))
 */
static void sscp_prob_eval(struct sscp_stream *ss)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;
    uint32_t rtt_filt = sscp_prob_rtt_filt(ss, pc);
    uint32_t p_eff = min(pc->p, pc->p_ema);
    float d_q_ms = 0.0f;
    float gamma;
    float beta_d;
    float p;
    float z_delay;
    float z_loss;
    float z_total;

    if (ss->rtt_base > 0 && rtt_filt > ss->rtt_base) {
        float jitter_ms = (float)ss->rtt_jitter / (float)SSCP_TICK_SCALE;

        d_q_ms = (float)(rtt_filt - ss->rtt_base) / (float)SSCP_TICK_SCALE;
        d_q_ms -= SSCP_PROB_JITTER_K * jitter_ms;
        d_q_ms = max(d_q_ms, 0.0f);
    }

    gamma = (float)pc->gamma_q16 / 65536.0f;
    beta_d = (float)pc->beta_q16 / 65536.0f;

    p = (float)p_eff / 65536.0f;
    p = min(p, 0.98f);

    z_delay = gamma + beta_d * d_q_ms;
    z_loss = gamma + SSCP_PROB_BETA_P * ((p * p) / (1.0f - p));
    z_total = max(z_delay, z_loss);

    z_delay = max(z_delay, -20.0f);
    z_delay = min(z_delay, 20.0f);
    z_total = max(z_total, -20.0f);
    z_total = min(z_total, 20.0f);

    pc->cong_q_delay = logistic((int32_t)(z_delay * 65536.0f));
    pc->cong_q = logistic((int32_t)(z_total * 65536.0f));

    if (pc->cong_q_ema == 0)
        pc->cong_q_ema = pc->cong_q;
    else
        pc->cong_q_ema = (uint16_t)(((uint32_t)pc->cong_q_ema * 7U + pc->cong_q) >> 3);
}

static void sscp_prob_update_phase(struct sscp_stream *ss, float q)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;
    uint32_t now = sscp_now_time();
    uint8_t prev_phase = pc->phase;

    if (pc->phase == SSCP_PROB_PHASE_INC) {
        if (pc->cong_q >= SSCP_Q_HIGH_U16) {
            pc->phase = SSCP_PROB_PHASE_DEC;
            /* 1-RTT DEC hold only on loss-triggered entry to stop edge chatter */
            if (pc->cong_q_delay < SSCP_Q_HIGH_U16)
                pc->dec_until = now + sscp_prob_rtt_est(ss);
            else
                pc->dec_until = now;
            pc->ssthresh = 0;
        }
    } else if (pc->cong_q_delay <= SSCP_Q_LOW_U16 &&
               pc->cong_q < SSCP_Q_HIGH_U16 &&
               SEQ_GEQ(now, pc->dec_until)) {
        pc->phase = SSCP_PROB_PHASE_INC;
    }

    if (pc->phase == prev_phase)
        return;

    pc->bp.next_tick = now;
    if (pc->phase == SSCP_PROB_PHASE_DEC) {
        float dec_gain = 1.0f - SSCP_PROB_BETA_DEC * (q / SSCP_Q_HIGH_F);

        dec_gain = max(dec_gain, 0.5f);
        dec_gain = min(dec_gain, 1.0f);
        pc->bp.gain_q16 = (uint32_t)(dec_gain * (float)SSCP_GAIN_ONE_Q16);
    } else {
        pc->bp.gain_q16 = SSCP_GAIN_ONE_Q16;
    }
}

static float sscp_prob_inc_mod(const struct sscp_prob_ctx *pc, float q)
{
    float q0 = (float)logistic(pc->gamma_q16) / 65535.0f;
    float denom = 1.0f - q0;
    float mod = 1.0f;

    if (denom > 0.01f)
        mod = (1.0f - q) / denom;
    mod = max(mod, 0.0f);
    mod = min(mod, 1.0f);
    return mod;
}

static void sscp_prob_update_cwnd(struct sscp_stream *ss, uint32_t acked)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;
    float q = (float)pc->cong_q / 65535.0f;
    float w = (float)ss->cwnd;
    float w_min = (float)(SSCP_PROB_CWND_MIN_SEGS * (uint32_t)MSS);

    sscp_prob_update_phase(ss, q);

    if (pc->phase == SSCP_PROB_PHASE_INC) {
        float mod = sscp_prob_inc_mod(pc, q);

        if (ss->cwnd < pc->ssthresh) {
            w += mod * (float)acked;
        } else {
            float w_safe = max(w, 1.0f);

            w += SSCP_PROB_C_INC * sqrtf((float)MSS / w_safe) * mod * (float)acked;
        }
    } else {
        uint32_t inflight = 0;
        float pipe;
        float denom_bytes;
        float rate = SSCP_PROB_BETA_DEC * (q / SSCP_Q_HIGH_F);

        /* on_ack runs before snd_una advances, so snd_nxt - snd_una is pre-ACK pipe. */
        if (SEQ_GT(ss->snd_nxt, ss->snd_una))
            inflight = ss->snd_nxt - ss->snd_una;
        pipe = (float)inflight;
        denom_bytes = max(pipe, w);
        if (denom_bytes > 1.0f)
            w -= rate * w * ((float)acked / denom_bytes);
    }

    w = max(w, w_min);
    w = min(w, (float)CWND_WIN_MAX);
    ss->cwnd = (uint32_t)(w + 0.5f);
}

static void sscp_prob_init(struct sscp_stream *ss)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;

    ss->cwnd = SSCP_IW_SEGS * MSS;
    pc->ssthresh = CWND_WIN_MAX;
    pc->beta_q16 = SSCP_PROB_BETA_DEFAULT_Q16;
    pc->gamma_q16 = SSCP_PROB_GAMMA_DEFAULT_Q16;
    pc->span_ms = SSCP_PROB_SPAN_INIT_MS;
    pc->cong_q = logistic(pc->gamma_q16);
    pc->cong_q_ema = pc->cong_q;
    pc->cong_q_delay = pc->cong_q;
    pc->phase = SSCP_PROB_PHASE_INC;
    pc->last_pkt_cnt = ss->packet_count;
    pc->last_rtx_cnt = ss->rtx_cnt;
    sscp_bp_init(&pc->bp);
}

static void sscp_prob_update_gain(const struct sscp_stream *ss,
                                  struct sscp_prob_ctx *pc)
{
    uint32_t now;
    uint64_t gain;
    uint64_t g_max;

    if (ss->fr_active || ss->timeout_count)
        return;
    now = sscp_now_time();
    if (!SEQ_GEQ(now, pc->bp.next_tick))
        return;

    gain = (pc->bp.work_sum_q32 + (1ULL << 15)) >> 16;
    if (pc->phase == SSCP_PROB_PHASE_DEC) {
        gain = max(gain, (uint64_t)(SSCP_GAIN_ONE_Q16 >> 1));
        gain = min(gain, (uint64_t)SSCP_GAIN_ONE_Q16);
        pc->bp.gain_q16 = (uint32_t)gain;
        pc->bp.next_tick = now + ss->srtt;
        return;
    }

    if (ss->cwnd >= pc->ssthresh)
        g_max = ((uint64_t)SSCP_GAIN_ONE_Q16 * 5U) / 4U;
    else
        g_max = (uint64_t)SSCP_GAIN_ONE_Q16 << 1;

    gain = max(gain, (uint64_t)SSCP_GAIN_ONE_Q16);
    gain = min(gain, g_max);
    pc->bp.gain_q16 = (uint32_t)gain;
    pc->bp.next_tick = now + ss->srtt;
}

static void sscp_prob_on_ack(struct sscp_stream *ss, uint32_t acked)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;

    if (acked == 0)
        return;
    sscp_prob_update_gain(ss, pc);
    sscp_prob_update_loss(ss);
    sscp_prob_eval(ss);
    sscp_prob_update_cwnd(ss, acked);
}

static void sscp_prob_on_loss(struct sscp_stream *ss)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;

    sscp_bp_reset(&pc->bp);
}

static void sscp_prob_on_timeout(struct sscp_stream *ss)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;

    /* Sustained 100%-loss / blackout pushes fast loss estimate upward */
    pc->p = (pc->p * 7U + 65535U) >> 3;
    sscp_bp_reset(&pc->bp);
}

static uint64_t sscp_prob_pacing_work_dec(float w, float w_min,
                                          uint32_t flight, uint32_t frag_len,
                                          float q)
{
    float rate = SSCP_PROB_BETA_DEC * (q / SSCP_Q_HIGH_F);
    float w_pred = w - rate * (float)flight;
    float next_w;
    uint32_t shrink = 0;
    uint32_t release = 0;

    w_pred = max(w_pred, w_min);
    next_w = w_pred - rate * (float)frag_len;
    next_w = max(next_w, w_min);

    if (w_pred > next_w)
        shrink = (uint32_t)(w_pred - next_w + 0.5f);
    if (frag_len > shrink)
        release = frag_len - shrink;

    return ((uint64_t)release << 32) / (uint64_t)(next_w + 0.5f);
}

static uint64_t sscp_prob_pacing_work_inc(const struct sscp_stream *ss,
                                          float w, uint32_t flight,
                                          uint32_t frag_len, float q)
{
    const struct sscp_prob_ctx *pc = ss->cc_ctx;
    float mod = sscp_prob_inc_mod(pc, q);
    float w_pred;
    float w_safe;
    float dw_f;
    uint64_t w_u;
    uint64_t next_w;

    if (ss->cwnd < pc->ssthresh) {
        float ss_room = (float)(pc->ssthresh - ss->cwnd);
        float ss_add = mod * (float)flight;

        if (ss_add < ss_room) {
            w_pred = w + ss_add;
            dw_f = mod * (float)frag_len;
        } else {
            float rem = 0.0f;

            if (mod > 0.01f)
                rem = (float)flight - ss_room / mod;
            rem = max(rem, 0.0f);
            w_pred = (float)pc->ssthresh +
                     SSCP_PROB_C_INC * sqrtf((float)MSS / (float)pc->ssthresh) * mod * rem;
            w_safe = max(w_pred, 1.0f);
            dw_f = SSCP_PROB_C_INC * sqrtf((float)MSS / w_safe) * mod * (float)frag_len;
        }
    } else {
        w_pred = w + SSCP_PROB_C_INC * sqrtf((float)MSS / w) * mod * (float)flight;
        w_safe = max(w_pred, 1.0f);
        dw_f = SSCP_PROB_C_INC * sqrtf((float)MSS / w_safe) * mod * (float)frag_len;
    }

    w_u = (uint64_t)(w_pred + 0.5f);
    next_w = (uint64_t)(w_pred + dw_f + 0.5f);
    return sscp_pacing_work_from_window(ss, w_u, next_w, frag_len);
}

static uint64_t sscp_prob_pacing_time(struct sscp_stream *ss,
                                      struct sscp_buf *sb,
                                      uint32_t frag_len)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;
    uint32_t flight = sb->seq - ss->snd_una;
    float w_min = (float)(SSCP_PROB_CWND_MIN_SEGS * (uint32_t)MSS);
    float w = (float)ss->cwnd;
    float q;

    w = max(w, w_min);
    if (pc->cong_q > 0)
        q = (float)pc->cong_q / 65535.0f;
    else
        q = (float)logistic(pc->gamma_q16) / 65535.0f;

    if (pc->phase == SSCP_PROB_PHASE_DEC)
        sb->pacing_work_q32 = sscp_prob_pacing_work_dec(w, w_min, flight, frag_len, q);
    else
        sb->pacing_work_q32 = sscp_prob_pacing_work_inc(ss, w, flight, frag_len, q);

    pc->bp.work_sum_q32 += sb->pacing_work_q32;
    return sscp_bp_interval(ss, &pc->bp, frag_len);
}

static void sscp_prob_on_pkt_free(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_prob_ctx *pc = ss->cc_ctx;

    pc->bp.work_sum_q32 -= sb->pacing_work_q32;
}

static const struct sscp_cc_ops sscp_prob_ops = {
    .ctx_size    = sizeof(struct sscp_prob_ctx),
    .init        = sscp_prob_init,
    .on_ack      = sscp_prob_on_ack,
    .on_rtt      = sscp_prob_on_rtt,
    .on_sample   = sscp_prob_on_sample,
    .on_loss     = sscp_prob_on_loss,
    .on_timeout  = sscp_prob_on_timeout,
    .on_tx_start = NULL,
    .pacing_time = sscp_prob_pacing_time,
    .on_pkt_free = sscp_prob_on_pkt_free
};

struct sscp_aimd_ctx {
    uint32_t ssthresh;
    uint32_t cwnd_cnt;
    struct sscp_bp bp;
};

static void sscp_aimd_init(struct sscp_stream *ss)
{
    struct sscp_aimd_ctx *ac = ss->cc_ctx;

    ss->cwnd = SSCP_IW_SEGS * MSS;
    ac->ssthresh = CWND_WIN_MAX;
    ac->cwnd_cnt = 0;
    sscp_bp_init(&ac->bp);
}

static void sscp_aimd_on_ack(struct sscp_stream *ss, uint32_t acked)
{
    struct sscp_aimd_ctx *ac = ss->cc_ctx;
    uint64_t next_cwnd;

    if (acked == 0 || ss->fr_active)
        return;

    sscp_bp_update_gain(ss, &ac->bp);

    if (ss->cwnd < ac->ssthresh) {
        next_cwnd = (uint64_t)ss->cwnd + (uint64_t)acked;
    } else {
        uint64_t num = (uint64_t)MSS * (uint64_t)acked + ac->cwnd_cnt;
        uint32_t inc = (uint32_t)(num / (ss->cwnd ? ss->cwnd : 1U));

        ac->cwnd_cnt = (uint32_t)(num - (uint64_t)inc * ss->cwnd);
        next_cwnd = (uint64_t)ss->cwnd + inc;
    }

    if (next_cwnd > CWND_WIN_MAX) next_cwnd = CWND_WIN_MAX;
    if (next_cwnd < MSS) next_cwnd = MSS;
    ss->cwnd = (uint32_t)next_cwnd;
}

static void sscp_aimd_on_loss(struct sscp_stream *ss)
{
    struct sscp_aimd_ctx *ac = ss->cc_ctx;
    uint32_t half = ss->cwnd >> 1;
    uint32_t minimum = 2U * MSS;

    ac->ssthresh = half > minimum ? half : minimum;
    ss->cwnd = ac->ssthresh;
    ac->cwnd_cnt = 0;
    sscp_bp_reset(&ac->bp);
}

static void sscp_aimd_on_timeout(struct sscp_stream *ss)
{
    struct sscp_aimd_ctx *ac = ss->cc_ctx;
    uint32_t half = ss->cwnd >> 1;
    uint32_t minimum = 2U * MSS;

    ac->ssthresh = half > minimum ? half : minimum;
    ss->cwnd = MSS;
    ac->cwnd_cnt = 0;
    sscp_bp_reset(&ac->bp);
}

static uint64_t sscp_aimd_pacing_time(struct sscp_stream *ss,
                                      struct sscp_buf *sb,
                                      uint32_t frag_len)
{
    struct sscp_aimd_ctx *ac = ss->cc_ctx;
    uint32_t flight = sb->seq - ss->snd_una;
    uint64_t w = ss->cwnd;
    uint32_t dw;

    if (w < ac->ssthresh) {
        uint32_t ss_room = ac->ssthresh - (uint32_t)w;

        if (flight < ss_room) {
            w += flight;
            dw = frag_len;
        } else {
            w = ac->ssthresh +
                ((uint64_t)(flight - ss_room) * MSS) / ac->ssthresh;
            dw = (uint32_t)(((uint64_t)MSS * frag_len) / w);
        }
    } else {
        w += ((uint64_t)flight * MSS) / w;
        dw = (uint32_t)(((uint64_t)MSS * frag_len) / w);
    }

    sb->pacing_work_q32 = sscp_pacing_work_from_window(ss, w, w + dw, frag_len);
    ac->bp.work_sum_q32 += sb->pacing_work_q32;
    return sscp_bp_interval(ss, &ac->bp, frag_len);
}

static void sscp_aimd_on_pkt_free(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_aimd_ctx *ac = ss->cc_ctx;

    ac->bp.work_sum_q32 -= sb->pacing_work_q32;
}

static const struct sscp_cc_ops sscp_aimd_ops = {
    .ctx_size    = sizeof(struct sscp_aimd_ctx),
    .init        = sscp_aimd_init,
    .on_ack      = sscp_aimd_on_ack,
    .on_rtt      = NULL,
    .on_loss     = sscp_aimd_on_loss,
    .on_timeout  = sscp_aimd_on_timeout,
    .on_tx_start = NULL,
    .pacing_time = sscp_aimd_pacing_time,
    .on_pkt_free = sscp_aimd_on_pkt_free
};

struct sscp_cubic_ctx {
    uint32_t ssthresh;
    uint32_t cwnd_cnt;
    uint32_t epoch_start;
    uint32_t w_max;
    uint32_t origin;
    uint32_t k;
    uint32_t tcp_cwnd;
    uint32_t ack_cnt;
    struct sscp_bp bp;
};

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
    struct sscp_cubic_ctx *cc = ss->cc_ctx;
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
    if (cc->epoch_start) {
        uint32_t now = sscp_now_time();
        elapsed = SEQ_GT(now, cc->epoch_start) ?
                  (now - cc->epoch_start) : 0;
        origin = cc->origin;
        k = cc->k;
        tcp_base = cc->tcp_cwnd;
    } else {
        elapsed = 0;
        if (cc->w_max <= w) {
            origin = w;
            k = 0;
        } else {
            origin = cc->w_max;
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
    struct sscp_cubic_ctx *cc = ss->cc_ctx;

    ss->cwnd = SSCP_IW_SEGS * MSS;
    cc->ssthresh = CWND_WIN_MAX;
    sscp_bp_init(&cc->bp);
}

static void sscp_cubic_on_ack(struct sscp_stream *ss,
                              uint32_t acked)
{
    struct sscp_cubic_ctx *cc = ss->cc_ctx;
    uint32_t dw_rtt;
    uint32_t tcp_slope;
    uint64_t tcp_num;
    uint32_t tcp_inc;
    uint64_t num;
    uint32_t inc;
    uint64_t next_cwnd;

    if (acked == 0 || ss->fr_active)
        return;

    sscp_bp_update_gain(ss, &cc->bp);

    if (ss->cwnd < cc->ssthresh) {
        uint32_t thresh = ss->rtt_jitter << 2;
        uint32_t min_thresh = (ss->rtt_base >> 3) > (4U * SSCP_TICK_SCALE)
            ? (ss->rtt_base >> 3) : (4U * SSCP_TICK_SCALE);
        if (thresh < min_thresh)
            thresh = min_thresh;
        if (!cc->w_max && ss->cwnd >= 16U * MSS &&
            ss->srtt > ss->rtt_base + thresh) {
            cc->ssthresh = ss->cwnd;
        } else {
            next_cwnd = (uint64_t)ss->cwnd + (uint64_t)acked;
            if (next_cwnd > CWND_WIN_MAX)
                next_cwnd = CWND_WIN_MAX;
            ss->cwnd = (uint32_t)next_cwnd;
            return;
        }
    }

    if (!cc->epoch_start) {
        uint32_t now = sscp_now_time();
        cc->epoch_start = now ? now : 1U;
        cc->cwnd_cnt = 0;
        cc->tcp_cwnd = ss->cwnd;
        cc->ack_cnt = 0;
        if (cc->w_max <= ss->cwnd) {
            cc->w_max = ss->cwnd;
            cc->origin = ss->cwnd;
            cc->k = 0;
        } else {
            cc->origin = cc->w_max;
            cc->k = (uint32_t)((float)(1000 * SSCP_TICK_SCALE) *
                          cbrtf(2.5f * (float)(cc->w_max - ss->cwnd) /
                                (float)MSS));
        }
    }

    dw_rtt = sscp_cubic_dw_rtt(ss, ss->cwnd);

    /* RFC 9438 Sec 4.2: two-slope Reno-friendly estimate W_est (tcp_cwnd). */
    tcp_slope = (cc->tcp_cwnd < cc->w_max) ?
                ((9U * MSS) / 17U) : MSS;
    tcp_num = (uint64_t)tcp_slope * acked + cc->ack_cnt;
    tcp_inc = (uint32_t)(tcp_num / ss->cwnd);
    cc->ack_cnt = (uint32_t)(tcp_num - (uint64_t)tcp_inc * ss->cwnd);
    cc->tcp_cwnd = (uint32_t)min((uint64_t)cc->tcp_cwnd + tcp_inc,
                                 (uint64_t)CWND_WIN_MAX);

    num = (uint64_t)dw_rtt * acked + cc->cwnd_cnt;
    inc = (uint32_t)(num / ss->cwnd);
    cc->cwnd_cnt = (uint32_t)(num - (uint64_t)inc * ss->cwnd);

    next_cwnd = min((uint64_t)ss->cwnd + inc, (uint64_t)CWND_WIN_MAX);
    if (next_cwnd < cc->tcp_cwnd) {
        next_cwnd = cc->tcp_cwnd;
        cc->cwnd_cnt = 0;
    }
    ss->cwnd = (uint32_t)next_cwnd;
}

/*
 * RFC 9438 Sec 4.5 & 4.6: multiplicative decrease (beta = 0.7) with
 * fast convergence (W_max = W * (1 + beta) / 2 = 0.85 * W when W < W_max).
 */
static void sscp_cubic_on_loss(struct sscp_stream *ss)
{
    struct sscp_cubic_ctx *cc = ss->cc_ctx;
    uint32_t reduced;
    uint32_t minimum;

    if (ss->cwnd < cc->w_max)
        cc->w_max = (uint32_t)(((uint64_t)ss->cwnd * 17U) / 20U);
    else
        cc->w_max = ss->cwnd;

    reduced = (uint32_t)(((uint64_t)ss->cwnd * 7U) / 10U);
    minimum = 2U * MSS;
    cc->ssthresh = reduced > minimum ? reduced : minimum;
    ss->cwnd = cc->ssthresh;
    cc->cwnd_cnt = 0;
    cc->epoch_start = 0;
    sscp_bp_reset(&cc->bp);
}

static void sscp_cubic_on_timeout(struct sscp_stream *ss)
{
    struct sscp_cubic_ctx *cc = ss->cc_ctx;
    uint32_t reduced;
    uint32_t minimum;

    reduced = (uint32_t)(((uint64_t)ss->cwnd * 7U) / 10U);
    minimum = 2U * MSS;
    cc->ssthresh = reduced > minimum ? reduced : minimum;
    ss->cwnd = MSS;
    cc->cwnd_cnt = 0;
    cc->w_max = 0;
    cc->epoch_start = 0;
    sscp_bp_reset(&cc->bp);
}

static uint64_t sscp_cubic_pacing_time(struct sscp_stream *ss,
                                       struct sscp_buf *sb,
                                       uint32_t frag_len)
{
    struct sscp_cubic_ctx *cc = ss->cc_ctx;
    uint32_t flight = sb->seq - ss->snd_una;
    uint64_t w = ss->cwnd;
    uint32_t dw;
    uint32_t dw_rtt;

    if (w < cc->ssthresh) {
        uint32_t ss_room = cc->ssthresh - (uint32_t)w;

        if (flight < ss_room) {
            w += flight;
            dw = frag_len;
        } else {
            dw_rtt = sscp_cubic_dw_rtt(ss, cc->ssthresh);
            w = cc->ssthresh +
                ((uint64_t)(flight - ss_room) * dw_rtt) / cc->ssthresh;
            dw = (uint32_t)(((uint64_t)dw_rtt * frag_len) / w);
        }
    } else {
        dw_rtt = sscp_cubic_dw_rtt(ss, (uint32_t)w);
        w += ((uint64_t)flight * dw_rtt) / w;
        dw = (uint32_t)(((uint64_t)dw_rtt * frag_len) / w);
    }

    sb->pacing_work_q32 = sscp_pacing_work_from_window(ss, w, w + dw, frag_len);
    cc->bp.work_sum_q32 += sb->pacing_work_q32;
    return sscp_bp_interval(ss, &cc->bp, frag_len);
}

static void sscp_cubic_on_pkt_free(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_cubic_ctx *cc = ss->cc_ctx;

    cc->bp.work_sum_q32 -= sb->pacing_work_q32;
}

static void sscp_cubic_on_tx_start(struct sscp_stream *ss)
{
    struct sscp_cubic_ctx *cc = ss->cc_ctx;

    cc->epoch_start = 0;
}

static const struct sscp_cc_ops sscp_cubic_ops = {
    .ctx_size    = sizeof(struct sscp_cubic_ctx),
    .init        = sscp_cubic_init,
    .on_ack      = sscp_cubic_on_ack,
    .on_rtt      = NULL,
    .on_loss     = sscp_cubic_on_loss,
    .on_timeout  = sscp_cubic_on_timeout,
    .on_tx_start = sscp_cubic_on_tx_start,
    .pacing_time = sscp_cubic_pacing_time,
    .on_pkt_free = sscp_cubic_on_pkt_free
};

static int sscp_install_cc(struct sscp_stream *ss,
                          enum sscp_cc_id cc_id)
{
    const struct sscp_cc_ops *ops;
    void *ctx = NULL;

    if (!ss)
        return SSCP_ERR_GENERIC;

    switch (cc_id) {
    case SSCP_CC_PROB:
        ops = &sscp_prob_ops;
        break;
    case SSCP_CC_AIMD:
        ops = &sscp_aimd_ops;
        break;
    case SSCP_CC_CUBIC:
        ops = &sscp_cubic_ops;
        break;
    default:
        return SSCP_ERR_GENERIC;
    }

    if (ops->ctx_size > 0) {
        ctx = sscp_malloc(ops->ctx_size);
        if (!ctx)
            return SSCP_ERR_NOMEM;
        memset(ctx, 0, ops->ctx_size);
    }

    sscp_free(ss->cc_ctx);
    ss->cc_ops = ops;
    ss->cc_ctx = ctx;
    ss->cc_id = (uint8_t)cc_id;
    ss->dup_acks = 0;
    ss->fr_active = 0;
    ss->recover_seq = 0;

    if (ss->cc_ops->init)
        ss->cc_ops->init(ss);

    return 0;
}


int sscp_set_cc(int fd, enum sscp_cc_id cc_id)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);

    if (!ss || ss->state != SSCP_CLOSED || ss->close_pending)
        return SSCP_ERR_GENERIC;

    return sscp_install_cc(ss, cc_id);
}
