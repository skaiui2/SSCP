#include "transfer.h"
#include <stdlib.h>
#include <string.h>

#ifdef SSCP_NS3_HAS_KCP
#include "ikcp.h"
#endif

extern uint64_t lab_now_us(void);
extern int lab_send(void *endpoint, const void *data, size_t len);

struct sscp_pair {
    struct sscp_transport_class tx;
    struct sscp_transport_class rx;
    struct transfer sender;
    struct transfer receiver;
};

uint64_t sscp_now_time(void)
{
    return lab_now_us();
}

uint32_t sscp_mss_bytes(void)
{
    return (uint32_t)SSCP_MSS;
}

uint32_t sscp_cwnd_max_bytes(void)
{
    return (uint32_t)SSCP_CWND_WIN_MAX;
}

void *sscp_open(const char *mode, unsigned id, uint64_t bytes,
                uint32_t backlog_bytes, void *tx, void *rx)
{
    struct sscp_pair *p;
    int cc;
    int a;
    int b;

    cc = SSCP_CC_PROB;
    if (!strcmp(mode, "sscp-cubic"))
        cc = SSCP_CC_CUBIC;
    else if (!strcmp(mode, "sscp-aimd"))
        cc = SSCP_CC_AIMD;

    a = (int)(2U * id + 1U);
    b = a + 1;
    p = calloc(1U, sizeof(*p));
    if (!p)
        return NULL;
    p->tx = (struct sscp_transport_class) { .send = lab_send, .user = tx };
    p->rx = (struct sscp_transport_class) { .send = lab_send, .user = rx };
    if (transfer_init(&p->receiver, &p->rx, b, a, 0, bytes, cc) ||
        transfer_init(&p->sender, &p->tx, a, b, 1, bytes, cc)) {
        free(p);
        return NULL;
    }
    p->sender.send_backlog_bytes = backlog_bytes ? backlog_bytes : (4U << 20);
    return p;
}

int sscp_rx(void *pair, int at_sender, void *data, size_t len)
{
    struct sscp_pair *p;

    p = pair;
    return transfer_input(at_sender ? &p->sender : &p->receiver, data, len);
}

int sscp_step(void *pair, uint64_t *received)
{
    struct sscp_pair *p;

    p = pair;
    if (transfer_step(&p->sender) || transfer_step(&p->receiver))
        return -1;
    *received = p->receiver.received;
    return p->sender.done && p->receiver.done;
}

uint32_t sscp_cwnd_bytes(void *pair)
{
    struct sscp_pair *p;

    p = pair;
    return p->sender.stream ? p->sender.stream->cwnd : 0U;
}

uint64_t sscp_global_next_timer_us(void)
{
    return sscp_timer_next();
}

void sscp_close_pair(void *pair)
{
    struct sscp_pair *p;

    p = pair;
    transfer_cleanup(&p->sender);
    transfer_cleanup(&p->receiver);
    free(p);
}

#ifdef SSCP_NS3_HAS_KCP

struct kcp_pair {
    ikcpcb *sender;
    ikcpcb *receiver;
    uint64_t total;
    uint64_t sent;
    uint32_t snd_wnd;
    unsigned char *buf;
};

static int kcp_out(const char *data, int len, ikcpcb *k, void *user)
{
    (void)k;
    return lab_send(user, data, (size_t)len);
}

static unsigned char kcp_byte(uint64_t off)
{
    return (unsigned char)((off ^ (off >> 8) ^ (off >> 16) ^ (off >> 24)) & 0xFFU);
}

static ikcpcb *kcp_ep(unsigned conv, void *udp, uint32_t snd_wnd, uint32_t rcv_wnd)
{
    ikcpcb *k;

    k = ikcp_create(conv, udp);
    if (!k)
        return NULL;
    ikcp_setoutput(k, kcp_out);
    ikcp_setmtu(k, (int)(SSCP_MSS + 24U));
    ikcp_wndsize(k, (int)snd_wnd, (int)rcv_wnd);
    ikcp_nodelay(k, 1, 10, 2, 1);
    return k;
}

static void kcp_tick(ikcpcb *k)
{
    IUINT32 now;

    now = (IUINT32)(lab_now_us() / 1000ULL);
    if (!k->updated || k->current != now)
        ikcp_update(k, now);
}

void *kcp_open(const char *mode, unsigned id, uint64_t bytes,
               uint32_t wnd_pkts, void *tx, void *rx)
{
    struct kcp_pair *p;
    uint32_t rcv_wnd;

    (void)mode;
    if (wnd_pkts < 32U)
        wnd_pkts = 2048U;
    rcv_wnd = wnd_pkts * 2U;
    if (rcv_wnd < 8192U)
        rcv_wnd = 8192U;

    p = calloc(1U, sizeof(*p));
    if (!p)
        return NULL;
    p->total = bytes;
    p->snd_wnd = wnd_pkts;
    p->sender = kcp_ep(id + 1U, tx, wnd_pkts, rcv_wnd);
    p->receiver = kcp_ep(id + 1U, rx, wnd_pkts, rcv_wnd);
    p->buf = p->sender ? malloc(p->sender->mss) : NULL;
    if (!p->sender || !p->receiver || !p->buf) {
        if (p->sender)
            ikcp_release(p->sender);
        if (p->receiver)
            ikcp_release(p->receiver);
        free(p->buf);
        free(p);
        return NULL;
    }
    return p;
}

int kcp_rx(void *pair, int at_sender, void *data, size_t len)
{
    struct kcp_pair *p;
    ikcpcb *k;

    p = pair;
    k = at_sender ? p->sender : p->receiver;
    kcp_tick(k);
    return ikcp_input(k, (const char *)data, (long)len);
}

int kcp_step(void *pair, uint64_t *received)
{
    struct kcp_pair *p;
    ikcpcb *s;
    ikcpcb *r;
    int limit;

    p = pair;
    s = p->sender;
    r = p->receiver;
    limit = (int)(p->snd_wnd * 2U);
    while (p->sent < p->total && ikcp_waitsnd(s) < limit) {
        int n;
        int i;
        uint64_t rem;

        rem = p->total - p->sent;
        n = (rem < s->mss) ? (int)rem : (int)s->mss;
        for (i = 0; i < n; ++i)
            p->buf[i] = kcp_byte(p->sent + (uint64_t)i);
        if (ikcp_send(s, (const char *)p->buf, n) < 0)
            return -1;
        p->sent += (uint64_t)n;
    }
    kcp_tick(s);
    kcp_tick(r);
    while (ikcp_peeksize(r) >= 0) {
        int n;
        int i;

        n = ikcp_recv(r, (char *)p->buf, (int)r->mss);
        if (n <= 0 || (uint64_t)n > p->total - *received)
            return -1;
        for (i = 0; i < n; ++i) {
            if (p->buf[i] != kcp_byte(*received + (uint64_t)i))
                return -1;
        }
        *received += (uint64_t)n;
    }
    return (*received == p->total && ikcp_waitsnd(s) == 0);
}

uint32_t kcp_cwnd_bytes(void *pair)
{
    struct kcp_pair *p;

    p = pair;
    return p->sender ? (uint32_t)(p->sender->snd_wnd * p->sender->mss) : 0U;
}

void kcp_close_pair(void *pair)
{
    struct kcp_pair *p;

    p = pair;
    if (p->sender)
        ikcp_release(p->sender);
    if (p->receiver)
        ikcp_release(p->receiver);
    free(p->buf);
    free(p);
}

#endif
