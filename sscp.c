#include "sscp.h"
#include <stdlib.h>
#include <arpa/inet.h>
#include <string.h>
#include <stdio.h>

static void sscp_send_window_probe(struct sscp_stream *ss);
static int sscp_retransmit(struct sscp_stream *ss);
static int sscp_output(struct sscp_stream *ss);
static void sscp_finish_close(struct sscp_stream *ss);
static void sscp_pacing_timer_cb(void *arg);
static void sscp_pacing_send_due(struct sscp_stream *ss);
static int sscp_install_cc(struct sscp_stream *ss,
                          enum sscp_cc_id cc_id);
void sscp_output_data(struct sscp_stream *ss, struct sscp_buf *sb);
void sscp_output_ack(struct sscp_stream *ss, struct sscp_hdr *data_sh);

extern uint32_t sscp_now_time(void);

static struct rb_root sscp_timer_tree;
static struct hashmap sscp_stream_map;
static struct list_node sscp_stream_queue;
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
    uint32_t seq  = ntohl(h->seq);
    uint32_t ack  = ntohl(h->ack);
    uint32_t sack = ntohl(h->sack);
    uint32_t wnd  = ntohl(h->wnd);
    uint32_t len  = ntohs(h->len);

    printf("{\"t\":%u,"
           "\"type\":\"hdr\","
           "\"dir\":\"%s\","
           "\"seq\":%u,"
           "\"ack\":%u,"
           "\"sack\":%u,"
           "\"len\":%u,"
           "\"wnd\":%u,"
           "\"flags\":%u,",
           sscp_now_time(),
           dir,
           seq,
           ack,
           sack,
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

/*
 *Update cwnd
 *If retrans too many, we close.
 *The timer is period.
*/
static void sscp_timer_retrans_cb(void *arg)
{
    struct sscp_stream *ss = arg;
    if (!ss || ss->state == SSCP_CLOSED) return;

    if (ss->cc_on_timeout)
        ss->cc_on_timeout(ss);

    ss->dup_acks = 0;
    ss->fr_active = 0;
    ss->recover_seq = 0;
    ss->pacing_gain_q16 = SSCP_GAIN_ONE_Q16;
    ss->pacing_next_tick = sscp_now_time();
    if (ss->timeout_count >= 2) {
        struct list_node *n;
        for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
            struct sscp_buf *sb = container_of(n, struct sscp_buf, list);
            sb->sacked = 0;
            sb->retransmitted = 0;
        }
        ss->sacked_bytes = 0;
    }

    sscp_retransmit(ss);

    ss->timeout_count++;

    if (ss->timeout_count > RETRANS_COUNT_MAX) {
        SSCP_PRINT("RETRANS FAIL!\r\n");

        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        return;
    }

    uint32_t next_rto = ss->rto * 2; 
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
    if (!ss || ss->state == SSCP_CLOSED || ss->ack_pending == 0)
        return;
    sscp_output_ack(ss, NULL);
}

static void sscp_schedule_ack(struct sscp_stream *ss,
                              struct sscp_hdr *data_sh,
                              int immediate)
{
    if (data_sh && data_sh->time_val)
        ss->ack_echo_time = data_sh->time_val;
    if (ss->ack_pending < UINT16_MAX)
        ss->ack_pending++;
    if (immediate || ss->ack_pending >= SSCP_ACK_BATCH_MAX) {
        sscp_output_ack(ss, data_sh);
        return;
    }
    if (!ss->t_ack.active) {
        sscp_timer_create(&ss->t_ack,
                          sscp_timer_ack_cb,
                          ss,
                          SSCP_ACK_DELAY_MS);
    }
}

/*
 *In zero windows, we perisit remote.
 *If don't connect in a time, it is keeplive timer.
*/
static void sscp_timer_persist_cb(void *arg)
{
    struct sscp_stream *ss = arg;
    if (!ss || ss->state == SSCP_CLOSED)
        return;

    uint32_t now = sscp_now_time();
    int need_probe = 0;

    uint32_t idle = now - ss->last_active;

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

/*
 *If our data is non orider, must rcv_buf_q first and rcv_data_q is not neibor
 *So (rcv_data_q last, rcv_buf_q first) is we need.
 */
static inline uint32_t sscp_calc_sack(struct sscp_stream *ss)
{
    if (ss->rcv_buf_q.rb_node == NULL)
        return ss->rcv_nxt;

    struct rb_node *n = rb_first(&ss->rcv_buf_q);
    struct sscp_buf *first = container_of(n, struct sscp_buf, rb);
    return first->seq;
}

static void sscp_fill_sack_blocks(struct sscp_stream *ss, struct sscp_hdr *sh)
{
    int have_first = 0, have_recent = 0;
    uint32_t first_s = 0, first_e = 0;
    uint32_t recent_s = 0, recent_e = 0;
    uint32_t cur_s = 0, cur_e = 0;
    int cur_valid = 0;
    uint64_t map0 = 0, map1 = 0;
    struct rb_node *n;

    memset(sh->sack_blk, 0, sizeof(sh->sack_blk));
    memset(sh->sack_map, 0, sizeof(sh->sack_map));
    for (n = rb_first(&ss->rcv_buf_q); n != NULL; n = rb_next(n)) {
        struct sscp_buf *b = container_of(n, struct sscp_buf, rb);
        uint32_t plen = (uint32_t)(b->len - sizeof(struct sscp_hdr));
        uint32_t s = b->seq;
        uint32_t e = s + plen;
        if (!plen || SEQ_LEQ(e, ss->rcv_nxt))
            continue;
        if (SEQ_LT(s, ss->rcv_nxt))
            s = ss->rcv_nxt;
        if (plen == MSS) {
            uint32_t off = s - ss->rcv_nxt;
            if (off >= MSS && (off % MSS) == 0) {
                uint32_t idx = (off / MSS) - 1U;
                if (idx < 64U)
                    map0 |= (1ULL << idx);
                else if (idx < 128U)
                    map1 |= (1ULL << (idx - 64U));
            }
        }
        if (!cur_valid) {
            cur_s = s; cur_e = e; cur_valid = 1;
        } else if (SEQ_LEQ(s, cur_e)) {
            if (SEQ_GT(e, cur_e)) cur_e = e;
        } else {
            if (!have_first) {
                first_s = cur_s; first_e = cur_e; have_first = 1;
            }
            if (SEQ_GEQ(ss->last_ooo_seq, cur_s) && SEQ_LT(ss->last_ooo_seq, cur_e)) {
                recent_s = cur_s; recent_e = cur_e; have_recent = 1;
            }
            cur_s = s; cur_e = e;
        }
    }
    if (cur_valid) {
        if (!have_first) {
            first_s = cur_s; first_e = cur_e; have_first = 1;
        }
        if (SEQ_GEQ(ss->last_ooo_seq, cur_s) && SEQ_LT(ss->last_ooo_seq, cur_e)) {
            recent_s = cur_s; recent_e = cur_e; have_recent = 1;
        } else if (!have_recent) {
            /* Fall back to highest contiguous block so sender sees the right edge. */
            recent_s = cur_s; recent_e = cur_e; have_recent = 1;
        }
    }
    /* RFC 2018: sack_blk[0] = most recently received block, sack_blk[1] = head block. */
    if (have_recent) {
        sh->sack_blk[0].start = htonl(recent_s);
        sh->sack_blk[0].end   = htonl(recent_e);
        if (have_first && (first_s != recent_s || first_e != recent_e)) {
            sh->sack_blk[1].start = htonl(first_s);
            sh->sack_blk[1].end   = htonl(first_e);
        }
    } else if (have_first) {
        sh->sack_blk[0].start = htonl(first_s);
        sh->sack_blk[0].end   = htonl(first_e);
    }
    sh->sack_map[0] = map0;
    sh->sack_map[1] = map1;
    sh->sack = have_first ? htonl(first_s) : htonl(ss->rcv_nxt);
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
    if (!ss) {
        return NULL;
    }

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
            .cwnd = MTU, 
            .dup_acks = 0,
            .last_gap_rexmit_ack = 0,
            .last_gap_rexmit_valid = 0,
            .fr_active = 0,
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
    sscp_timer_node_init(&ss->t_hs);
    sscp_timer_node_init(&ss->t_fin);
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
    sscp_timer_remove(&ss->t_hs);
    sscp_timer_remove(&ss->t_fin);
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
            .sack  = htonl(sscp_calc_sack(ss)),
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
 * SACK-based selective retransmit.
 * Resend all bytes in [gap_start, gap_end) from snd_q.
 * rely on cwnd path for congestion control.
 */
int sscp_retransmit_gap(struct sscp_stream *ss,
                        uint32_t gap_start,
                        uint32_t gap_end,
                        int max_frags)
{
    struct list_node *n;
    int sent_frags = 0;

    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        struct sscp_buf *sb = container_of(n, struct sscp_buf, list);
        uint32_t total = sb->len - sizeof(struct sscp_hdr);

        uint32_t seg_start = sb->seq;
        uint32_t seg_end   = sb->seq + total;

        // skip segments fully before gap
        if (SEQ_LEQ(seg_end, gap_start))
            continue;

        // stop when segment starts after gap
        if (SEQ_GEQ(seg_start, gap_end))
            return sent_frags;

        // RFC 6675: each lost segment is fast-retransmitted at most once; RTO recovers dropped rexmits.
        if (sb->retransmitted)
            continue;

        sb->retransmitted = 1;
        ss->loss_cnt++;
        ss->rtx_cnt++;
        sscp_output_data(ss, sb); 
        sent_frags++;

        if (sent_frags >= max_frags)
            return sent_frags;

    }

    return sent_frags;
}

static int sscp_retransmit_sack_holes(struct sscp_stream *ss,
                                      uint32_t highest_sacked,
                                      int max_frags)
{
    struct list_node *n;
    int sent_frags = 0;
    uint32_t now = sscp_now_time();
    uint32_t rtx_cool = ss->srtt ? (ss->rto + SSCP_ACK_DELAY_MS) : SSCP_RTO_MIN;

    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        struct sscp_buf *sb = container_of(n, struct sscp_buf, list);
        uint32_t total = (uint32_t)(sb->len - sizeof(struct sscp_hdr));
        uint32_t seg_start = sb->seq;
        uint32_t seg_end   = sb->seq + total;

        if (SEQ_LEQ(seg_end, ss->snd_una))
            continue;
        if (SEQ_GEQ(seg_start, highest_sacked))
            break;
        if (sb->sacked)
            continue;
        /* RFC 6675 dupthresh=3: require >= 3*MSS SACKed beyond seg_end unless head-of-line */
        if (SEQ_GT(seg_start, ss->snd_una) &&
            SEQ_LT(highest_sacked, seg_end + 3U * (uint32_t)MSS))
            continue;
        if (sb->retransmitted && (now - sb->last_tx_time) < rtx_cool)
            continue;

        sb->retransmitted = 1;
        ss->loss_cnt++;
        ss->rtx_cnt++;
        sscp_output_data(ss, sb);
        sent_frags++;

        if (sent_frags >= max_frags)
            return sent_frags;
    }

    return sent_frags;
}

/*
 * RTO-based retransmit (safe version).
 * Only retransmit the first unacked segment (snd_una).
 * This avoids queue explosion and RTO storms.
 */
static int sscp_retransmit(struct sscp_stream *ss)
{
    uint32_t max_frags = 1 << ss->rto_recovery;

    if (max_frags > RETRANS_RECO_MAX)
        max_frags = RETRANS_RECO_MAX;

    uint32_t sent = 0;

    struct list_node *n;
    for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
        struct sscp_buf *sb = container_of(n, struct sscp_buf, list);
        uint32_t total = sb->len - sizeof(struct sscp_hdr);

        uint32_t seg_start = sb->seq;
        uint32_t seg_end   = sb->seq + total;

        if (SEQ_LEQ(seg_end, ss->snd_una) || sb->sacked)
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

/*
* Just for swap iss.
*/
static void sscp_output_connect(struct sscp_stream *ss)
{
    struct sscp_hdr hdr = {
        .seq = htonl(ss->iss),
        .ack = 0,
        .sack = htonl(sscp_calc_sack(ss)),
        .wnd = htonl(ss->rcv_wnd),
        .len = 0,
        .flags = SSCP_FLAG_CONNECT,
        .fd = ss->dst_fd,
    };
    hdr.cksum = in_checksum(&hdr, sizeof(hdr));
    sscp_debug_dump_tx("CONNECT", &hdr, sizeof(hdr));
    sscp_dump_hdr(ss, "CONNECT", &hdr);
    ss->st_class->send(ss->st_class->user, &hdr, sizeof(hdr));
}

/*
* Swap iss.
*/
static void sscp_output_connect_ack(struct sscp_stream *ss)
{
    struct sscp_hdr hdr = {
        .seq = htonl(ss->snd_nxt),
        .ack = htonl(ss->rcv_nxt),
        .sack = htonl(sscp_calc_sack(ss)),
        .wnd = htonl(ss->rcv_wnd),
        .len = 0,
        .flags = SSCP_FLAG_CONNECT_ACK,
        .fd = ss->dst_fd,
    };
    hdr.cksum = 0;
    hdr.cksum = in_checksum(&hdr, sizeof(hdr));
    sscp_debug_dump_tx("CONNECT_ACK", &hdr, sizeof(hdr));
    sscp_dump_hdr(ss, "CONNECT_ACK", &hdr);
    ss->st_class->send(ss->st_class->user, &hdr, sizeof(hdr));
}

static void sscp_output_fin_first(struct sscp_stream *ss)
{
    struct sscp_hdr hdr = {0};

    hdr.seq  = htonl(ss->snd_nxt);
    hdr.ack  = htonl(ss->rcv_nxt);
    hdr.sack = htonl(sscp_calc_sack(ss));
    hdr.wnd  = htonl(ss->rcv_wnd);
    hdr.len  = 0;
    hdr.flags = SSCP_FLAG_FIN | SSCP_FLAG_ACK;
    hdr.fd   = ss->dst_fd;
    hdr.cksum = 0;
    hdr.cksum = in_checksum(&hdr, sizeof(hdr));

    sscp_debug_dump_tx("FIN_ACK", &hdr, sizeof(hdr));
    sscp_dump_hdr(ss, "FIN_ACK", &hdr);
    ss->st_class->send(ss->st_class->user, &hdr, sizeof(hdr));

    ss->snd_nxt++;   
}

static void sscp_output_fin_retrans(struct sscp_stream *ss)
{
    struct sscp_hdr hdr = {0};

    hdr.seq  = htonl(ss->snd_nxt - 1);  
    hdr.ack  = htonl(ss->rcv_nxt);
    hdr.sack = htonl(sscp_calc_sack(ss));
    hdr.wnd  = htonl(ss->rcv_wnd);
    hdr.len  = 0;
    hdr.flags = SSCP_FLAG_FIN | SSCP_FLAG_ACK;
    hdr.fd   = ss->dst_fd;
    hdr.cksum = 0;
    hdr.cksum = in_checksum(&hdr, sizeof(hdr));

    sscp_debug_dump_tx("FIN_RETRANS", &hdr, sizeof(hdr));
    sscp_dump_hdr(ss, "FIN_RETRANS", &hdr);
    ss->st_class->send(ss->st_class->user, &hdr, sizeof(hdr));
}


/*
*For handshake timeout, we need to retrans it.
*/
static void sscp_handle_handshake_timeout(void *arg)
{
    struct sscp_stream *ss = arg;
    if (!ss) return;

    if (ss->state != SSCP_SYN_SENT && ss->state != SSCP_SYN_RECV) {
        sscp_timer_delete(&ss->t_hs);  
        return;
    }

    if (ss->retry++ < 5) {

        if (ss->state == SSCP_SYN_SENT)
            sscp_output_connect(ss);
        else
            sscp_output_connect_ack(ss);

        sscp_timer_delete(&ss->t_hs);
        sscp_timer_create(&ss->t_hs,
            sscp_handle_handshake_timeout,
            ss,
            ss->rto << ss->retry
        );

        return;
    }

    ss->state = SSCP_CLOSED;

    sscp_timer_delete(&ss->t_hs);
    sscp_stream_free(ss);
}

static void sscp_handle_fin_timeout(void *arg)
{
    struct sscp_stream *ss = arg;
    if (!ss) return;

    if (ss->state != SSCP_FIN_WAIT && ss->state != SSCP_LAST_ACK) {
        sscp_timer_delete(&ss->t_fin);
        return;
    }

    if (ss->retry++ < 5) {
        sscp_output_fin_retrans(ss);

        sscp_timer_delete(&ss->t_fin);
        sscp_timer_create(&ss->t_fin,
            sscp_handle_fin_timeout,
            ss,
            ss->rto << ss->retry
        );

        return;
    }

    ss->state = SSCP_CLOSED;

    sscp_timer_delete(&ss->t_fin);
    sscp_stream_free(ss);
}

static void sscp_handle_close_drain_timeout(void *arg)
{
    struct sscp_stream *ss = arg;
    ss->state = SSCP_CLOSED;
    sscp_stream_free(ss);
}

static void sscp_finish_close(struct sscp_stream *ss)
{
    if (!ss->close_pending || ss->state != SSCP_ESTABLISHED ||
        !list_empty(&ss->snd_q) || ss->snd_una != ss->snd_seq_q)
        return;

    ss->state = ss->peer_fin ? SSCP_LAST_ACK : SSCP_FIN_WAIT;
    ss->retry = 0;
    sscp_timer_delete(&ss->t_pacing);
    sscp_timer_delete(&ss->t_retrans);
    sscp_timer_create(&ss->t_fin, sscp_handle_fin_timeout, ss, ss->rto);
    sscp_output_fin_first(ss);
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
        int filled_hole = 0;
        s->rcv_nxt += payload_len;
        queue_enqueue(&s->rcv_data_q, &sb->list);
        s->sb_cc += payload_len;
        sscp_update_rcv_wnd(s);

        // consume any buffered contiguous out-of-order segments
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
                sscp_schedule_ack(s, sh, 0);
                sscp_buf_free(s, sb);
                return;
            }
        }
    }

    // new out-of-order segment
    {
        int opened_first_hole = (s->rcv_buf_q.rb_node == NULL);
        s->last_ooo_seq = seq;
        rb_node_init(&sb->rb);
        rb_insert_node(&s->rcv_buf_q, &sb->rb);
        sscp_schedule_ack(s, sh, opened_first_hole);
    }
}

/*
*When get ack, remote has acked, must free buf.
*/
void sscp_snd_buf_free(struct sscp_stream *ss, uint32_t ack)
{
    struct list_node *cur = ss->snd_q.next;

    while (cur != &ss->snd_q) {
        struct sscp_buf *sb = container_of(cur, struct sscp_buf, list);
        struct list_node *next = cur->next;

        uint32_t payload_len = sb->len - sizeof(struct sscp_hdr);
        uint32_t end_seq     = sb->seq + payload_len;

        if (SEQ_LEQ(end_seq, ack)) {
            if (sb->sacked) {
                ss->sacked_bytes = ss->sacked_bytes > payload_len
                    ? (ss->sacked_bytes - payload_len) : 0;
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
}

static inline void sscp_update_loss(struct sscp_stream *ss)
{
    if (ss->sent_cnt < P_WND)
        return;

    uint32_t p_sample =
        (uint32_t)(((uint64_t)ss->loss_cnt << 16) / ss->sent_cnt);

    if (ss->p == 0)
        ss->p = p_sample;
    else
        ss->p = (ss->p * 7 + p_sample) >> 3;

    if (ss->p_ema == 0)
        ss->p_ema = p_sample;
    else
        ss->p_ema = (ss->p_ema * 31 + p_sample) >> 5;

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
        s->rttvar     = rtt_sample >> 1;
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
        return;
    }

    if (rtt < ss->rtt_base) {
        ss->rtt_base = rtt;
    }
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

static inline int sscp_sack_gap_valid(struct sscp_stream *ss,
                                     uint32_t ack,
                                     uint32_t sack)
{
    // ack < sack <= snd_nxt
    if (!SEQ_GT(sack, ack))
        return 0;

    //The peer cannot SACK data beyond what we have sent.
    if (SEQ_GT(sack, ss->snd_nxt))
        return 0;

    return 1;
}

/* 
 * An ACK tells us the peer has received data.
 * We update RTT from this sample and free sent buffers.
 * The ACK also reflects the peer’s congestion state.
 * Handle ACK: update RTT, free bufferr, run SB.
 */
static void sscp_process_ack(struct sscp_stream *ss,
                            struct sscp_hdr *sh,
                            uint32_t ack,
                            uint32_t wnd,
                            uint32_t sack)
{
    uint32_t old_una;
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
            if (g < SSCP_GAIN_ONE_Q16)
                g = SSCP_GAIN_ONE_Q16;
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
         * episode suppress AIMD/CUBIC cwnd growth; probability-driven SSCP-PROB
         * continues updating cwnd from q_t on newly ACKed bytes.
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

    int rexmit_sent = 0;
    uint32_t highest_sacked = ack;
    int has_sack_blocks = 0;

    if (sh) {
        uint32_t blk_l[SSCP_SACK_BLOCKS], blk_r[SSCP_SACK_BLOCKS];
        int nblk = 0;
        uint64_t map0 = sh->sack_map[0];
        uint64_t map1 = sh->sack_map[1];
        for (int i = 0; i < SSCP_SACK_BLOCKS; ++i) {
            uint32_t l = ntohl(sh->sack_blk[i].start);
            uint32_t r = ntohl(sh->sack_blk[i].end);
            if (SEQ_GT(l, ack) && SEQ_GT(r, l) && SEQ_LEQ(r, ss->snd_nxt)) {
                blk_l[nblk] = l;
                blk_r[nblk] = r;
                if (SEQ_GT(r, highest_sacked))
                    highest_sacked = r;
                nblk++;
            }
        }
        if (map1) {
            for (int bit = 63; bit >= 0; --bit) {
                if (map1 & (1ULL << bit)) {
                    uint32_t r = ack + (uint32_t)(bit + 66) * (uint32_t)MSS;
                    if (SEQ_LEQ(r, ss->snd_nxt) && SEQ_GT(r, highest_sacked))
                        highest_sacked = r;
                    break;
                }
            }
        } else if (map0) {
            for (int bit = 63; bit >= 0; --bit) {
                if (map0 & (1ULL << bit)) {
                    uint32_t r = ack + (uint32_t)(bit + 2) * (uint32_t)MSS;
                    if (SEQ_LEQ(r, ss->snd_nxt) && SEQ_GT(r, highest_sacked))
                        highest_sacked = r;
                    break;
                }
            }
        }
        if (nblk > 0 || map0 || map1) {
            has_sack_blocks = 1;
            struct list_node *n;
            for (n = ss->snd_q.next; n != &ss->snd_q; n = n->next) {
                struct sscp_buf *sb = container_of(n, struct sscp_buf, list);
                uint32_t plen = (uint32_t)(sb->len - sizeof(struct sscp_hdr));
                uint32_t seg_start = sb->seq;
                uint32_t seg_end = seg_start + plen;
                if (SEQ_GEQ(seg_start, highest_sacked))
                    break;
                if (sb->sacked || SEQ_LEQ(seg_end, ack))
                    continue;
                int hit = 0;
                if (plen == MSS) {
                    uint32_t off = seg_start - ack;
                    if (off >= MSS && (off % MSS) == 0) {
                        uint32_t idx = (off / MSS) - 1U;
                        if (idx < 64U && (map0 & (1ULL << idx))) hit = 1;
                        else if (idx >= 64U && idx < 128U && (map1 & (1ULL << (idx - 64U)))) hit = 1;
                    }
                }
                for (int i = 0; !hit && i < nblk; ++i) {
                    if (SEQ_GEQ(seg_start, blk_l[i]) && SEQ_LEQ(seg_end, blk_r[i]))
                        hit = 1;
                }
                if (hit) {
                    sb->sacked = 1;
                    ss->sacked_bytes += plen;
                }
            }
            if (SEQ_GT(highest_sacked, ack)) {
                sscp_enter_recovery(ss);
                rexmit_sent += sscp_retransmit_sack_holes(ss, highest_sacked, RETRANS_GAP_MAX);
                ss->last_gap_rexmit_ack = ack;
                ss->last_gap_rexmit_valid = 1;
            }
        }
    }

    if (!has_sack_blocks && sscp_sack_gap_valid(ss, ack, sack)) {
        int new_gap =
            !ss->last_gap_rexmit_valid ||
            SEQ_GT(ack, ss->last_gap_rexmit_ack);

        if (new_gap) {
            sscp_enter_recovery(ss);

            rexmit_sent += sscp_retransmit_gap(ss, ack, sack, RETRANS_GAP_MAX);

            ss->last_gap_rexmit_ack = ack;
            ss->last_gap_rexmit_valid = 1;
        } else if (ss->fr_active) {
            rexmit_sent += sscp_retransmit_gap(ss, ack, sack, 1);
        }
    }

    // New data ACKed
    if (SEQ_GT(ss->snd_una, old_una)) {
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

            if (sscp_sack_gap_valid(ss, ack, sack)) {
                rexmit_sent += sscp_retransmit_gap(ss, ack, sack, RETRANS_GAP_MAX);

                ss->last_gap_rexmit_ack = ack;
                ss->last_gap_rexmit_valid = 1;
            }else {
                rexmit_sent += sscp_retransmit(ss);
            }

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
    if (!list_empty(&ss->snd_q)) {
        sscp_output(ss);
    }
    sscp_finish_close(ss);
}

/*
 *If we send data or ping, return ack.
 */
void sscp_output_ack(struct sscp_stream *ss, struct sscp_hdr *data_sh)
{
    struct sscp_hdr sh;
    memset(&sh, 0, sizeof(sh));

    sh.seq = htonl(ss->snd_nxt);
    sh.ack = htonl(ss->rcv_nxt);
    sscp_fill_sack_blocks(ss, &sh);
    sh.wnd   = htonl(ss->rcv_wnd);
    sh.len   = 0;
    sh.flags = SSCP_FLAG_ACK;
    sh.fd    = ss->dst_fd;
    if (data_sh && data_sh->time_val) {
        sh.time_val = data_sh->time_val;
    } else if (ss->ack_echo_time) {
        sh.time_val = ss->ack_echo_time;
    }
    ss->ack_pending = 0;
    ss->ack_echo_time = 0;
    sscp_timer_delete(&ss->t_ack);

    sh.cksum = 0;
    sh.cksum = in_checksum(&sh, sizeof(struct sscp_hdr));

    sscp_debug_dump_tx("ACK", &sh, sizeof(struct sscp_hdr));
    sscp_dump_hdr(ss, "ACK", &sh);
    ss->st_class->send(ss->st_class->user, &sh, sizeof(struct sscp_hdr));
}

/* Build a transmit-ready packet for this fragment.
 * sb->data holds only payload; every send needs a fresh header.
 * Fragments may start at any offset, so we must assemble [hdr][payload].
 * sb->data is persistent state and must not be modified in-place.
 */
void sscp_output_data(struct sscp_stream *ss, struct sscp_buf *sb)
{
    struct sscp_hdr *hdr = (struct sscp_hdr *)sb->data;

    hdr->seq   = htonl(sb->seq);
    hdr->ack   = htonl(ss->rcv_nxt);
    sscp_fill_sack_blocks(ss, hdr);
    hdr->wnd   = htonl(ss->rcv_wnd);
    hdr->len   = htons((uint16_t)sb->len - sizeof(struct sscp_hdr));
    hdr->flags = SSCP_FLAG_DATA;
    hdr->fd    = ss->dst_fd;
    sb->last_tx_time = sscp_now_time();
    hdr->time_val  = htonl(sb->last_tx_time);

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
    uint32_t flight;
    uint32_t win;

    if (!ss->schedule_next)
        return 0;

    win = min(ss->snd_wnd, ss->cwnd);
    {
        uint32_t raw_flight = ss->schedule_next->seq - ss->snd_una;
        flight = raw_flight > ss->sacked_bytes ? (raw_flight - ss->sacked_bytes) : 0;
    }

    if (win == 0 || flight >= win)
        return 0;

    sscp_output_to_pacing(ss, win - flight);
    sscp_pacing_send_due(ss);

    sscp_pacing_arm_timer(ss);

    return 0;
}

static void sscp_pacing_send_due(struct sscp_stream *ss)
{
    uint32_t now;
    uint8_t sent_any = 0;

    if (!ss || ss->state != SSCP_ESTABLISHED)
        return;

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

    if (!ss || ss->state != SSCP_ESTABLISHED)
        return;
    sscp_pacing_send_due(ss);

    if (ss->pacing_next) {
        sscp_pacing_arm_timer(ss);
    } else {
        sscp_output(ss);
    }
}

/*
* swap iss. start timer.
*/
int sscp_connect(int fd)
{
    struct sscp_stream *ss = hashmap_get(&sscp_stream_map, (void *)(uintptr_t)fd);
    if (!ss || ss->state != SSCP_CLOSED)
        return -1;

    ss->iss      = random32();
    ss->snd_seq_q  = ss->iss;
    ss->snd_una  = ss->iss;
    ss->snd_nxt = ss->iss;

    ss->state = SSCP_SYN_SENT;
    ss->retry = 0;

    sscp_output_connect(ss);

    sscp_timer_delete(&ss->t_hs);
    sscp_timer_create(&ss->t_hs,
        sscp_handle_handshake_timeout, 
        ss,                         
        ss->rto                      
    );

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

    struct list_node pending;
    size_t off = 0;
    size_t count = len / MSS + (len % MSS != 0);
    size_t overhead = sizeof(struct sscp_buf) + sizeof(struct sscp_hdr);
    size_t required;
    if (len > SEND_MEM_MAX || count > (SEND_MEM_MAX - len) / overhead)
        return SSCP_ERR_NOBUF;
    required = len + count * overhead;
    if (required > SEND_MEM_MAX - ss->snd_wmem)
        return SSCP_ERR_NOBUF;
    list_node_init(&pending);
    while (off < len) {
        uint32_t frag = (len - off > MSS) ? MSS : (uint32_t)(len - off);
        uint32_t total = sizeof(struct sscp_buf) + sizeof(struct sscp_hdr) + frag;

        struct sscp_buf *sb = sscp_buf_alloc(total);
        if (!sb) {
            while (!list_empty(&pending)) {
                struct sscp_buf *p = container_of(pending.next, struct sscp_buf, list);
                list_remove(&p->list);
                sscp_free(p);
            }
            return SSCP_ERR_NOMEM;
        }

        sb->len  = sizeof(struct sscp_hdr) + frag;
        sb->seq  = ss->snd_seq_q + (uint32_t)off;
        sb->pacing_work_q32 = 0;
        sb->dir = SSCP_DIR_SEND;
        sb->retransmitted = 0;

        uint8_t *pure = sb->data + sizeof(struct sscp_hdr);
        memcpy(pure, (uint8_t *)buf + off, frag);
        queue_enqueue(&pending, &sb->list);

        off += frag;
    }
    while (!list_empty(&pending)) {
        struct sscp_buf *sb = container_of(pending.next, struct sscp_buf, list);
        list_remove(&sb->list);
        queue_enqueue(&ss->snd_q, &sb->list);
        ss->snd_q_count++;

        if (!ss->schedule_next)
            ss->schedule_next = sb;

    }
    ss->snd_seq_q += (uint32_t)len;
    ss->snd_wmem += (uint32_t)required;

    sscp_output(ss);
    return 0;
}

/*
*To swap iss, respond syn+ack.
*/
static void sscp_listen_like_process(struct sscp_stream *ss,
                              struct sscp_buf *sb,
                              uint32_t ack,
                              uint32_t wnd)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    if (sh->flags & SSCP_FLAG_CONNECT) {

        ss->state = SSCP_SYN_RECV;

        ss->irs     = ntohl(sh->seq);
        ss->rcv_nxt = ss->irs;

        ss->iss      = random32();
        ss->snd_seq_q  = ss->iss;
        ss->snd_una  = ss->iss;
        ss->snd_nxt = ss->iss;

        sscp_output_connect_ack(ss);

        ss->retry = 0;

        sscp_timer_delete(&ss->t_hs);
        sscp_timer_create(&ss->t_hs,
            sscp_handle_handshake_timeout,  
            ss,                           
            ss->rto                        
        );
    }

    sscp_buf_free(ss, sb);
}

/*
* handshake has done, delete t_hs.  
* start persist for zeor wnd and keeplive.
*/
static void sscp_syn_sent_process(struct sscp_stream *ss,
                                 struct sscp_buf *sb,
                                 uint32_t ack,
                                 uint32_t wnd)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    if (sh->flags & SSCP_FLAG_CONNECT_ACK) {

        ss->irs = ntohl(sh->seq);
        ss->rcv_nxt = ss->irs;

        sscp_output_ack(ss, NULL);

        ss->state = SSCP_ESTABLISHED;

        sscp_timer_delete(&ss->t_hs);

        sscp_timer_create(&ss->t_persist,
                sscp_timer_persist_cb,
                ss,
                PERSIST_INTERVAL
            );
    }

    sscp_buf_free(ss, sb);
}

static void sscp_syn_recv_process(struct sscp_stream *ss,
                                 struct sscp_buf *sb,
                                 uint32_t ack,
                                 uint32_t wnd)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    if (sh->flags & SSCP_FLAG_ACK) {
        ss->state = SSCP_ESTABLISHED;

        sscp_timer_delete(&ss->t_hs);

        sscp_timer_create(&ss->t_persist,
                sscp_timer_persist_cb,
                ss,
                PERSIST_INTERVAL
            );

        if (sh->flags & SSCP_FLAG_DATA) {
            sscp_process_data(ss, sb);
            return;
        }

        sscp_buf_free(ss, sb);
        return;
    }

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
                            uint32_t wnd,
                            uint32_t sack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    if (sh->flags == SSCP_FLAG_CONNECT_ACK) {
        if (ntohl(sh->seq) == ss->irs)
            sscp_output_ack(ss, NULL);

        sscp_buf_free(ss, sb);
        return;
    }
    if (sh->flags & SSCP_FLAG_ACK) {
        /*
         * Only a pure ACK carries an echoed DATA timestamp.
         *
         * FIN|ACK and other control packets do not carry an RTT echo.
         * Reading their time_val would interpret an unrelated or
         * uninitialized value as a send timestamp and could make the
         * unsigned subtraction wrap to a value near UINT32_MAX.
         */
        if (sh->flags == SSCP_FLAG_ACK) {
            uint32_t time_val = ntohl(sh->time_val);

            if (time_val) {
                uint32_t sample = sscp_now_time() - time_val;

                if (!sample)
                    sample = 1;

                ss->rtt_sample = sample;
                sscp_update_rtt_base(ss);
                sscp_update_rtt(ss);
            }
        }

        sscp_process_ack(ss, sh, ack, wnd, sack);
    }

    if (sh->flags & SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }

    if (sh->flags & SSCP_FLAG_PING) {
        sscp_output_ack(ss, NULL);
    }

    if (sh->flags & SSCP_FLAG_FIN) {
        uint32_t seq = ntohl(sh->seq);

        if (SEQ_LT(seq, ss->rcv_nxt)) {
            sscp_output_ack(ss, NULL);
            sscp_buf_free(ss, sb);
            return;
        }

        ss->rcv_nxt = seq + 1;
        sscp_output_ack(ss, NULL);

        ss->peer_fin = 1;
        sscp_close(ss->src_fd);
        sscp_buf_free(ss, sb);
        return;
    }

    sscp_buf_free(ss, sb);
}

static void sscp_fin_wait_process(struct sscp_stream *ss,
                                 struct sscp_buf *sb,
                                 uint32_t ack,
                                 uint32_t wnd,
                                 uint32_t sack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    if (sh->flags & SSCP_FLAG_ACK) {
        sscp_process_ack(ss, sh, ack, wnd, sack);
    }

    if (sh->flags & SSCP_FLAG_PING) {
        sscp_output_ack(ss, NULL);
    }

    if (sh->flags & SSCP_FLAG_DATA) {
        sscp_process_data(ss, sb);
        return;
    }

    if (sh->flags & SSCP_FLAG_FIN) {
        uint32_t seq = ntohl(sh->seq);
        if (SEQ_GEQ(seq, ss->rcv_nxt)) {
            ss->rcv_nxt = seq + 1;
        }

        sscp_output_ack(ss, NULL);

        sscp_timer_delete(&ss->t_fin);

        ss->state = SSCP_CLOSED;
        sscp_buf_free(ss, sb);
        sscp_stream_free(ss);
        return;
    }

    sscp_buf_free(ss, sb);
}

static void sscp_last_ack_process(struct sscp_stream *ss,
                                 struct sscp_buf *sb,
                                 uint32_t ack,
                                 uint32_t wnd,
                                 uint32_t sack)
{
    struct sscp_hdr *sh = (struct sscp_hdr *)sb->data;
    if (sh->flags & SSCP_FLAG_PING) {
        sscp_output_ack(ss, NULL);
    }

    if (sh->flags & SSCP_FLAG_FIN) {
        sscp_output_ack(ss, NULL);
        sscp_buf_free(ss, sb);
        return;
    }

    if (sh->flags & SSCP_FLAG_ACK) {
        sscp_timer_delete(&ss->t_fin);

        ss->state = SSCP_CLOSED;
        sscp_buf_free(ss, sb);
        sscp_stream_free(ss);
        return;
    }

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
    uint32_t sack = ntohl(sh->sack);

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
        sscp_listen_like_process(ss, sb, ack, wnd);
        break;
    case SSCP_SYN_SENT:
        sscp_syn_sent_process(ss, sb, ack, wnd);
        break;
    case SSCP_SYN_RECV:
        sscp_syn_recv_process(ss, sb, ack, wnd);
        break;
    case SSCP_ESTABLISHED:
        sscp_est_process(ss, sb, ack, wnd, sack);
        break;
    case SSCP_FIN_WAIT:
        sscp_fin_wait_process(ss, sb, ack, wnd, sack);
        break;
    case SSCP_LAST_ACK:
        sscp_last_ack_process(ss, sb, ack, wnd, sack);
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
        if (!ss->close_pending) {
            ss->close_pending = 1;
            sscp_timer_create(&ss->t_fin, sscp_handle_close_drain_timeout,
                             ss, IDLE_TIMEOUT);
        }
        sscp_finish_close(ss);
        break;

    case SSCP_SYN_SENT:
    case SSCP_SYN_RECV:
        ss->state = SSCP_CLOSED;
        sscp_stream_free(ss);
        break;

    case SSCP_FIN_WAIT:
    case SSCP_LAST_ACK:
        break;

    case SSCP_CLOSED:
    default:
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

/*
 * Lambda = 2 expansion in logit space:
 *
 * q_dec_star = 4/13 ≈ 0.307692
 * q_inc_star = 9/13 ≈ 0.692308
 */
#define SSCP_Q_DEC_STAR  (4.0f / 13.0f)
#define SSCP_Q_INC_STAR  (9.0f / 13.0f)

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

/*
 * logit(0.2) = -ln(4) ~= -1.386294361
 * logit(0.8) = +ln(4) ~= +1.386294361
 *
 * Q16.16:
 *     logit(0.2) ~= -90852
 *     logit(0.8) ~= +90852
 *
 * Full logit span:
 *     logit(0.8) - logit(0.2) ~= 181704
 */
#define SSCP_LOGIT_02_Q16       ((int32_t)-90852)
#define SSCP_LOGIT_08_Q16       ((int32_t) 90852)
#define SSCP_LOGIT_28_SPAN_Q16  ((uint32_t)181704U)
#define SSCP_PROB_Q16_ONE       ((uint32_t)65536U)

/*
 * Configure:
 *
 *     q(d_min)               ~= 0.2
 *     q(d_min + rtt_span_ms) ~= 0.8
 *
 * where:
 *
 *     d_min = loss_q16 * (SSCP_RTO_MIN / SSCP_TICK_SCALE)
 *
 * Parameters:
 *
 *     rtt_span_ms:
 *         Expected effective-RTT variation range.
 *         For 120 ms to 200 ms, pass 80.
 *
 *     loss_q16:
 *         Expected average loss probability in Q16.16.
 *         For 10%, pass approximately 6554.
 */
int sscp_prob_configure(struct sscp_stream *ss,
                              uint32_t rtt_span_ms,
                              uint32_t loss_q16)
{
    uint64_t d_min_ms;
    uint64_t d_max_ms;
    uint64_t beta_q16;
    int64_t gamma_q16;

    if (!ss)
        return SSCP_ERR_GENERIC;

    if (rtt_span_ms == 0)
        return SSCP_ERR_GENERIC;

    if (loss_q16 > SSCP_PROB_Q16_ONE)
        return SSCP_ERR_GENERIC;

    /*
     * d_min = configured_loss * (SSCP_RTO_MIN / SSCP_TICK_SCALE)
     *
     * Round to the nearest millisecond.
     */
    d_min_ms =
        ((uint64_t)loss_q16 *
         (uint64_t)(SSCP_RTO_MIN / SSCP_TICK_SCALE) +
         (1ULL << 15)) >> 16;

    d_max_ms =
        d_min_ms +
        (uint64_t)rtt_span_ms;

    /*
     * d is converted to signed Q16.16 later, so its integer
     * part must fit within INT32_MAX >> 16.
     */
    if (d_max_ms > (uint64_t)(INT32_MAX >> 16))
        return SSCP_ERR_GENERIC;

    /*
     * beta =
     *
     *   [logit(0.8) - logit(0.2)] / rtt_span
     *
     * beta_q16 is Q16.16 per millisecond.
     */
    beta_q16 =
        ((uint64_t)SSCP_LOGIT_28_SPAN_Q16 +
         (uint64_t)rtt_span_ms / 2U) /
        (uint64_t)rtt_span_ms;

    if (beta_q16 == 0)
        beta_q16 = 1;

    if (beta_q16 > (uint64_t)INT32_MAX)
        return SSCP_ERR_GENERIC;

    /*
     * Anchor the theoretical minimum effective delay at q=0.2:
     *
     *   gamma + beta*d_min = logit(0.2)
     *
     * Therefore:
     *
     *   gamma = logit(0.2) - beta*d_min
     */
    gamma_q16 =
        (int64_t)SSCP_LOGIT_02_Q16 -
        (int64_t)beta_q16 *
        (int64_t)d_min_ms;

    if (gamma_q16 < INT32_MIN ||
        gamma_q16 > INT32_MAX) {
        return SSCP_ERR_GENERIC;
    }

    ss->prob_beta_q16 =
        (int32_t)beta_q16;

    ss->prob_gamma_q16 =
        (int32_t)gamma_q16;

    /*
     * Clear state generated using an older mapping.
     */
    ss->cong_q = 0;
    ss->cong_q_ema = 0;
    ss->z = 0;
    ss->cc_phase = SSCP_CC_PHASE_INC;

    return 0;
}

static inline void sscp_md_prob(struct sscp_stream *ss)
{
    int64_t d_q16 = 0;

    if (ss->rtt_base > 0 && ss->srtt > 0) {
        d_q16 = (((int64_t)ss->srtt -
                  (int64_t)ss->rtt_base) * 65536LL) / SSCP_TICK_SCALE;

        if (d_q16 < 0)
            d_q16 = 0;
    }

    if (d_q16 > INT32_MAX)
        d_q16 = INT32_MAX;

    int32_t d = (int32_t)d_q16;
    ss->d = d;

    int64_t z64 =
        (int64_t)ss->prob_gamma_q16 +
        (((int64_t)ss->prob_beta_q16 * d) >> 16);

    if (z64 > INT32_MAX)
        z64 = INT32_MAX;
    if (z64 < INT32_MIN)
        z64 = INT32_MIN;

    ss->z = (int32_t)z64;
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
    const float q_inc_star = SSCP_Q_INC_STAR;
    const float q_dec_star = SSCP_Q_DEC_STAR;
    const float k_dec = 0.3f;

    float q_inst =
        (float)ss->cong_q / 65535.0f;

    float q_ema =
        (float)ss->cong_q_ema / 65535.0f;

    float w = (float)ss->cwnd;

    if (ss->cc_phase == SSCP_CC_PHASE_INC) {
        if (ss->cong_q >= SSCP_Q_HIGH_U16) {
            ss->cc_phase = SSCP_CC_PHASE_DEC;
            if (ss->cong_q_ema >= SSCP_Q_HIGH_U16 && ss->ssthresh > ss->cwnd)
                ss->ssthresh = ss->cwnd;
        }
    } else {
        if (ss->cong_q <= SSCP_Q_LOW_U16)
        ss->cc_phase = SSCP_CC_PHASE_INC;
    }

    if (ss->cc_phase == SSCP_CC_PHASE_INC) {
        /*
         * Increase-branch virtual zero:
         *
         * q_inc_star = 9/13 ~= 0.6923 > q_high.
         */
        float x = q_inst / q_inc_star;

        if (x < 0.0f)
            x = 0.0f;
        if (x > 1.0f)
            x = 1.0f;

        {
            float weight = 1.0f - x * x;
            float denom = w > 1.0f ? w : 1.0f;
            float add = (ss->cwnd < ss->ssthresh)
                ? (weight * (float)acked)
                : (weight * ((float)MSS * (float)acked / denom));

            if (add < 1.0f)
                add = 1.0f;

            w += add;
        }
    } else {
        float q_dec = q_ema;

        if (q_dec < q_inst)
            q_dec = q_inst;

        {
            float x =
                (q_dec - q_dec_star) /
                (1.0f - q_dec_star);

            if (x < 0.0f)
                x = 0.0f;
            if (x > 1.0f)
                x = 1.0f;

            {
                float g = x * x;
                float excess = w - (float)MSS;
                float acked_ratio;
                float dec;

                if (excess < 0.0f)
                    excess = 0.0f;

                acked_ratio =
                    (w > 0.0f) ?
                    ((float)acked / w) :
                    0.0f;

                if (acked_ratio > 1.0f)
                    acked_ratio = 1.0f;

                dec =
                    k_dec *
                    g *
                    excess *
                    acked_ratio;

                if (dec > excess)
                    dec = excess;

                w -= dec;
            }
        }
    }

    if (w < (float)MSS)
        w = (float)MSS;

    if (w > (float)CWND_WIN_MAX)
        w = (float)CWND_WIN_MAX;

    ss->cwnd = (uint32_t)w;
}

static void sscp_prob_init(struct sscp_stream *ss)
{
    ss->cwnd = SSCP_IW_SEGS * MSS;

    ss->sent_cnt = 0;
    ss->loss_cnt = 0;

    ss->p = 0;
    ss->p_ema = 0;

    ss->d = 0;
    ss->z = 0;

    ss->cong_q = 0;
    ss->cong_q_ema = 0;

    ss->cc_phase = SSCP_CC_PHASE_INC;

    ss->ssthresh = CWND_WIN_MAX;
    ss->recover_seq = 0;
    ss->fr_active = 0;
}

static void sscp_prob_on_ack(struct sscp_stream *ss,
                            uint32_t acked)
{
    sscp_md_prob(ss);
    sscp_update_cwnd_fast(ss, acked);
}

static void sscp_prob_on_loss(struct sscp_stream *ss)
{

    (void)ss;
}

static void sscp_prob_on_timeout(struct sscp_stream *ss)
{
    (void)ss;
}

static uint32_t sscp_prob_on_rtt(struct sscp_stream *ss)
{
    uint32_t loss_rtt;
    uint32_t rtt;
    loss_rtt = ((uint64_t)ss->p_ema * SSCP_RTO_MIN) >> 16;
    rtt = ss->rtt_sample + loss_rtt;
    return rtt;
}

static uint64_t sscp_aimd_pacing_work(struct sscp_stream *ss,
                                      uint32_t frag_len);

static uint64_t sscp_prob_pacing_work(struct sscp_stream *ss,
                                      uint32_t frag_len)
{
    if (ss->cc_phase == SSCP_CC_PHASE_INC && ss->cwnd < ss->ssthresh)
        return sscp_aimd_pacing_work(ss, frag_len);
    return ((uint64_t)frag_len << 32) / ss->cwnd;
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
        if (thresh < SSCP_TICK_SCALE)
            thresh = SSCP_TICK_SCALE;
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
