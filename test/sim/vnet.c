#include "sscp.h"
#include "vnet.h"
#include "rbtree.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

#define VNET_MAX_FDS     4096
#define VNET_NS_PER_TICK (1000000ULL / (uint64_t)SSCP_TICK_SCALE)
#define VNET_REC_MAGIC   0x564E4556U

struct vnet_pkt {
    struct rb_node rb;
    uint64_t deliver_ns;
    uint32_t fid;
    uint16_t len;
    uint8_t data[SSCP_MTU];
};

struct vnet_dir {
    struct netlink_ch link;
    struct rb_root wire_tree;
};

struct vnet_state {
    struct vnet_dir ch[2];
    uint64_t clock_tick;
    struct transfer *apps[2];
    struct transfer *apps_by_fd[VNET_MAX_FDS];
    vnet_transfer_fn app_input;
    vnet_observer observer;
    vnet_qdelay_fn qdelay_cb;
    vnet_filter_fn filter;
    FILE *rec_fp;
    FILE *rep_fp;
    struct vnet_rec_hdr rep_hdr;
    uint8_t *rep_buf;
    int rep_has_next;
    int rep_err;
    int replaying;
};

static struct vnet_state g_vnet;
static int g_vnet_inited;

uint64_t vnet_packets;
uint64_t vnet_dropped;
uint64_t vnet_queue_dropped;
uint64_t vnet_fwd_queue_dropped_bytes;
uint64_t vnet_pending;

static int cmp_pkt(struct rb_node *a, struct rb_node *b)
{
    struct vnet_pkt *pa;
    struct vnet_pkt *pb;

    pa = container_of(a, struct vnet_pkt, rb);
    pb = container_of(b, struct vnet_pkt, rb);
    if (pa->deliver_ns < pb->deliver_ns)
        return -1;
    if (pa->deliver_ns > pb->deliver_ns)
        return 1;
    return 0;
}

static void tree_clear(struct rb_root *root)
{
    while (root->first_node) {
        struct rb_node *fn;
        struct vnet_pkt *pkt;

        fn = root->first_node;
        pkt = container_of(fn, struct vnet_pkt, rb);
        rb_remove_node(root, fn);
        free(pkt);
    }
}

static void rec_write(uint64_t time_ns, unsigned dir, uint32_t fid,
                      uint8_t kind, uint8_t reason,
                      const void *buf, size_t len)
{
    struct vnet_rec_hdr h;

    if (!g_vnet.rec_fp)
        return;
    h = (struct vnet_rec_hdr) {
        .time_ns = time_ns,
        .fid = fid,
        .len = (uint16_t)len,
        .dir = (uint8_t)dir,
        .kind = kind,
        .reason = reason,
    };
    fwrite(&h, sizeof(h), 1, g_vnet.rec_fp);
    if (kind == VNET_REC_RX && len > 0)
        fwrite(buf, 1, len, g_vnet.rec_fp);
}

uint64_t sscp_now_time(void)
{
    return g_vnet.clock_tick;
}

struct netlink_ch *vnet_channel(unsigned direction)
{
    return &g_vnet.ch[direction & 1U].link;
}

void vnet_observe(vnet_observer callback)
{
    g_vnet.observer = callback;
}

void vnet_on_qdelay(vnet_qdelay_fn callback)
{
    g_vnet.qdelay_cb = callback;
}

void vnet_filter(vnet_filter_fn callback)
{
    g_vnet.filter = callback;
}

void vnet_record(FILE *fp)
{
    uint32_t magic;

    g_vnet.rec_fp = fp;
    if (fp) {
        magic = VNET_REC_MAGIC;
        fwrite(&magic, sizeof(magic), 1, fp);
    }
}

void vnet_attach_with(struct transfer *a, struct transfer *b, vnet_transfer_fn fn)
{
    g_vnet.apps[0] = b;
    g_vnet.apps[1] = a;
    g_vnet.app_input = fn;
}

void vnet_attach_flow_with(int fd, struct transfer *t, vnet_transfer_fn fn)
{
    if (fd >= 0 && fd < VNET_MAX_FDS)
        g_vnet.apps_by_fd[fd] = t;
    g_vnet.app_input = fn;
}

void vnet_queue_limit(uint32_t packets)
{
    unsigned d;

    for (d = 0; d < 2U; ++d) {
        struct netlink_ch *c;

        c = &g_vnet.ch[d].link;
        if (packets > 0U && c->bn_mode == NETLINK_BN_NONE)
            c->bn_mode = NETLINK_BN_FIFO;
        netlink_ch_set_pkt_limit(c, packets);
    }
}

void vnet_queue_bytes(uint64_t bytes)
{
    unsigned d;

    for (d = 0; d < 2U; ++d) {
        struct netlink_ch *c;

        c = &g_vnet.ch[d].link;
        if (bytes > 0ULL && c->bn_mode == NETLINK_BN_NONE)
            c->bn_mode = NETLINK_BN_FIFO;
        c->max_q_bytes = bytes;
    }
}

void vnet_queue_ms(uint32_t ms)
{
    unsigned d;

    for (d = 0; d < 2U; ++d) {
        struct netlink_ch *c;

        c = &g_vnet.ch[d].link;
        if (ms > 0U && c->bn_mode == NETLINK_BN_NONE)
            c->bn_mode = NETLINK_BN_FIFO;
        c->max_q_ns = (uint64_t)ms * 1000000ULL;
    }
}

void vnet_reorder(uint32_t reorder_ppm, uint32_t extra_delay_ms)
{
    unsigned d;

    for (d = 0; d < 2U; ++d) {
        g_vnet.ch[d].link.reorder_p = (double)reorder_ppm / 1000000.0;
        g_vnet.ch[d].link.reorder_extra_ns = (uint64_t)extra_delay_ms * 1000000ULL;
    }
}

void vnet_jitter(enum netlink_jitter_mode mode, uint32_t param_ms)
{
    unsigned d;

    for (d = 0; d < 2U; ++d)
        netlink_ch_set_jitter(&g_vnet.ch[d].link, mode, (uint64_t)param_ms * 1000000ULL);
}

void vnet_preserve_order(int enable)
{
    unsigned d;

    for (d = 0; d < 2U; ++d)
        g_vnet.ch[d].link.enforce_flow_fifo = enable ? 1 : 0;
}

void vnet_policer(uint32_t mbps, uint32_t burst_bytes)
{
    unsigned d;

    for (d = 0; d < 2U; ++d)
        netlink_ch_set_policer(&g_vnet.ch[d].link, (double)mbps, (double)burst_bytes);
}

void vnet_bw_schedule(const struct netlink_bw_seg *segs, size_t n, uint64_t period_ns)
{
    unsigned d;

    for (d = 0; d < 2U; ++d)
        netlink_ch_set_bw_schedule(&g_vnet.ch[d].link, segs, n, period_ns);
}

void vnet_blackout(uint32_t start_ms, uint32_t duration_ms)
{
    uint64_t s;
    uint64_t e;
    unsigned d;

    s = (uint64_t)start_ms * 1000000ULL;
    e = s + (uint64_t)duration_ms * 1000000ULL;
    for (d = 0; d < 2U; ++d) {
        g_vnet.ch[d].link.blackout_start_ns = s;
        g_vnet.ch[d].link.blackout_end_ns = e;
    }
}

void vnet_free(void)
{
    unsigned d;

    if (!g_vnet_inited)
        return;
    for (d = 0; d < 2U; ++d) {
        tree_clear(&g_vnet.ch[d].wire_tree);
        netlink_ch_free(&g_vnet.ch[d].link);
        rb_root_init(&g_vnet.ch[d].wire_tree, cmp_pkt);
    }
    vnet_pending = 0ULL;
    g_vnet.apps[0] = NULL;
    g_vnet.apps[1] = NULL;
    memset(g_vnet.apps_by_fd, 0, sizeof(g_vnet.apps_by_fd));
    g_vnet.app_input = NULL;
    g_vnet.observer = NULL;
    g_vnet.qdelay_cb = NULL;
    g_vnet.filter = NULL;
    g_vnet.rec_fp = NULL;
    free(g_vnet.rep_buf);
    g_vnet.rep_buf = NULL;
    g_vnet.rep_fp = NULL;
    g_vnet.rep_has_next = 0;
    g_vnet.rep_err = 0;
    g_vnet.replaying = 0;
}

void vnet_init(uint32_t delay_ms, uint32_t mbps, uint32_t loss_ppm, uint32_t seed)
{
    unsigned d;
    uint64_t prop_ns;
    uint64_t s64;

    vnet_free();
    g_vnet_inited = 1;
    g_vnet.clock_tick = 0ULL;
    prop_ns = (uint64_t)delay_ms * 1000000ULL;
    s64 = seed ? (uint64_t)seed : 1ULL;

    for (d = 0; d < 2U; ++d) {
        struct netlink_ch *c;

        c = &g_vnet.ch[d].link;
        netlink_ch_init(c, (int)d, prop_ns, s64);
        if (mbps > 0U)
            netlink_ch_set_fifo(c, (double)mbps, 0ULL);
        c->post_loss_p = (double)loss_ppm / 1000000.0;
        rb_root_init(&g_vnet.ch[d].wire_tree, cmp_pkt);
    }

    vnet_packets = 0ULL;
    vnet_dropped = 0ULL;
    vnet_queue_dropped = 0ULL;
    vnet_fwd_queue_dropped_bytes = 0ULL;
    vnet_pending = 0ULL;
}

int vnet_send(void *user, const void *buf, size_t len)
{
    struct vnet_endpoint *ep;
    struct vnet_dir *ch;
    struct vnet_pkt *pkt;
    uint64_t now_ns;
    uint64_t deliv_ns;
    uint64_t q_ns;
    int64_t extra_us;
    int rc;

    if (len > SSCP_MTU)
        return -1;

    ep = (struct vnet_endpoint *)user;
    ch = &g_vnet.ch[ep->direction & 1U];
    now_ns = g_vnet.clock_tick * VNET_NS_PER_TICK;
    extra_us = 0;

    vnet_packets++;
    if (g_vnet.observer)
        g_vnet.observer(ep->direction & 1U, VNET_SEND, buf, len, g_vnet.clock_tick);
    if (g_vnet.replaying)
        return (int)len;
    rec_write(now_ns, ep->direction & 1U, ep->fid, VNET_REC_TX, 0U, buf, len);

    if (g_vnet.filter) {
        extra_us = g_vnet.filter(ep->direction & 1U, buf, len, now_ns / 1000ULL);
        if (extra_us < 0) {
            vnet_dropped++;
            rec_write(now_ns, ep->direction & 1U, ep->fid, VNET_REC_DROP, NETLINK_DROP_BLK, NULL, 0U);
            return (int)len;
        }
    }

    q_ns = 0ULL;
    rc = netlink_step(&ch->link, now_ns, ep->fid, len,
                      (uint64_t)extra_us * 1000ULL, &deliv_ns, &q_ns);
    if (rc != NETLINK_PASS) {
        vnet_dropped++;
        if (rc == NETLINK_DROP_QUEUE || rc == NETLINK_DROP_POLICE) {
            vnet_queue_dropped++;
            if ((ep->direction & 1U) == 0U)
                vnet_fwd_queue_dropped_bytes += (uint64_t)len;
        }
        rec_write(now_ns, ep->direction & 1U, ep->fid, VNET_REC_DROP, (uint8_t)rc, NULL, 0U);
        return (int)len;
    }
    if (g_vnet.qdelay_cb)
        g_vnet.qdelay_cb(ep->direction & 1U, q_ns, g_vnet.clock_tick);

    pkt = (struct vnet_pkt *)malloc(sizeof(*pkt));
    if (!pkt)
        abort();
    rb_node_init(&pkt->rb);
    pkt->deliver_ns = deliv_ns;
    pkt->fid = ep->fid;
    pkt->len = (uint16_t)len;
    memcpy(pkt->data, buf, len);
    rb_insert_node(&ch->wire_tree, &pkt->rb);
    vnet_pending++;
    return (int)len;
}

static int dispatch_buf(unsigned direction, void *buf, size_t len)
{
    const struct sscp_hdr *hdr;
    int fd;
    int result;

    if (g_vnet.observer)
        g_vnet.observer(direction, VNET_ARRIVAL, buf, len, g_vnet.clock_tick);

    hdr = (const struct sscp_hdr *)buf;
    fd = (int)ntohl(hdr->fd);

    if (g_vnet.app_input && fd >= 0 && fd < VNET_MAX_FDS && g_vnet.apps_by_fd[fd])
        result = g_vnet.app_input(g_vnet.apps_by_fd[fd], buf, len);
    else if (g_vnet.app_input && g_vnet.apps[direction])
        result = g_vnet.app_input(g_vnet.apps[direction], buf, len);
    else
        result = sscp_input(NULL, buf, len);

    if (result < 0 && sscp_is_closed(fd))
        result = 0;
    if (result >= 0 && g_vnet.observer)
        g_vnet.observer(direction, VNET_INPUT_RETURNED, buf, len, g_vnet.clock_tick);
    return result;
}

static struct vnet_pkt *pop_arrived(struct vnet_dir *ch, uint64_t now_ns)
{
    struct rb_node *fn;
    struct vnet_pkt *pkt;

    fn = ch->wire_tree.first_node;
    if (!fn)
        return NULL;
    pkt = container_of(fn, struct vnet_pkt, rb);
    if (pkt->deliver_ns > now_ns)
        return NULL;
    rb_remove_node(&ch->wire_tree, fn);
    vnet_pending--;
    return pkt;
}

static void replay_prefetch(void)
{
    struct vnet_rec_hdr h;
    uint8_t *buf;
    size_t n;

    g_vnet.rep_has_next = 0;
    if (!g_vnet.rep_fp)
        return;
    for (;;) {
        n = fread(&h, 1, sizeof(h), g_vnet.rep_fp);
        if (n == 0U) {
            if (ferror(g_vnet.rep_fp))
                g_vnet.rep_err = 1;
            return;
        }
        if (n != sizeof(h)) {
            g_vnet.rep_err = 1;
            return;
        }
        if (h.dir > 1U || h.kind < VNET_REC_TX || h.kind > VNET_REC_RX) {
            g_vnet.rep_err = 1;
            return;
        }
        if (h.kind != VNET_REC_RX)
            continue;
        if (h.len > SSCP_MTU) {
            g_vnet.rep_err = 1;
            return;
        }
        buf = (uint8_t *)malloc(h.len ? h.len : 1U);
        if (!buf) {
            g_vnet.rep_err = 1;
            return;
        }
        if (h.len > 0 && fread(buf, 1, h.len, g_vnet.rep_fp) != h.len) {
            free(buf);
            g_vnet.rep_err = 1;
            return;
        }
        g_vnet.rep_hdr = h;
        g_vnet.rep_buf = buf;
        g_vnet.rep_has_next = 1;
        return;
    }
}

int vnet_replay_open(FILE *fp)
{
    uint32_t magic;

    if (!fp)
        return -1;
    if (fread(&magic, sizeof(magic), 1, fp) != 1 || magic != VNET_REC_MAGIC)
        return -1;
    free(g_vnet.rep_buf);
    g_vnet.rep_buf = NULL;
    g_vnet.rep_fp = fp;
    g_vnet.rep_has_next = 0;
    g_vnet.rep_err = 0;
    g_vnet.replaying = 1;
    replay_prefetch();
    return g_vnet.rep_err ? -1 : 0;
}

static int step_replay_to(uint64_t target_tick)
{
    uint64_t next;
    uint64_t now_ns;

    if (g_vnet.rep_err)
        return -1;
    next = target_tick;
    if (g_vnet.rep_has_next) {
        uint64_t rx_tick;

        rx_tick = (g_vnet.rep_hdr.time_ns + VNET_NS_PER_TICK - 1ULL) / VNET_NS_PER_TICK;
        if (rx_tick < next)
            next = rx_tick;
    }
    if (next <= g_vnet.clock_tick)
        next = g_vnet.clock_tick + 1ULL;

    g_vnet.clock_tick = next;
    now_ns = next * VNET_NS_PER_TICK;

    while (g_vnet.rep_has_next && g_vnet.rep_hdr.time_ns <= now_ns) {
        unsigned dir;
        size_t len;
        uint8_t *buf;
        int result;

        dir = g_vnet.rep_hdr.dir & 1U;
        len = g_vnet.rep_hdr.len;
        buf = g_vnet.rep_buf;
        g_vnet.rep_buf = NULL;
        replay_prefetch();
        result = dispatch_buf(dir, buf, len);
        free(buf);
        if (result < 0 || g_vnet.rep_err)
            return -1;
    }

    sscp_timer_process();
    return 0;
}

int vnet_step_to(uint64_t target_tick)
{
    uint64_t next;
    uint64_t now_ns;
    unsigned d;

    if (g_vnet.replaying)
        return step_replay_to(target_tick);

    next = target_tick;
    for (d = 0; d < 2U; ++d) {
        struct rb_node *fn;
        struct vnet_pkt *pkt;
        uint64_t due_tick;

        fn = g_vnet.ch[d].wire_tree.first_node;
        if (!fn)
            continue;
        pkt = container_of(fn, struct vnet_pkt, rb);
        due_tick = (pkt->deliver_ns + VNET_NS_PER_TICK - 1ULL) / VNET_NS_PER_TICK;
        if (due_tick < next)
            next = due_tick;
    }
    if (next <= g_vnet.clock_tick)
        next = g_vnet.clock_tick + 1ULL;

    g_vnet.clock_tick = next;
    now_ns = next * VNET_NS_PER_TICK;

    for (d = 0; d < 2U; ++d) {
        struct vnet_pkt *pkt;

        while ((pkt = pop_arrived(&g_vnet.ch[d], now_ns)) != NULL) {
            int result;

            rec_write(now_ns, d, pkt->fid, VNET_REC_RX, 0U, pkt->data, pkt->len);
            result = dispatch_buf(d, pkt->data, pkt->len);
            free(pkt);
            if (result < 0)
                return -1;
        }
    }

    sscp_timer_process();
    return 0;
}

int vnet_step(void)
{
    return vnet_step_to(g_vnet.clock_tick + 1ULL);
}
