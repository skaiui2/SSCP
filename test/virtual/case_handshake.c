#include "sscp.h"
#include "vnet.h"
#include "../common/transfer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>

static unsigned remaining, dropped;
static uint16_t fast_drop_flag;
static struct transfer a, b;

static int send_a(void *user, const void *buf, size_t len)
{
    const struct sscp_hdr *header = buf;
    if (ntohs(header->flags) == SSCP_FLAG_ACK && remaining &&
        b.stream->state == SSCP_SYN_RECV) {
        --remaining;
        ++dropped;
        return (int)len;
    }
    return vnet_send(user, buf, len);
}

static int send_fast(void *user, const void *buf, size_t len)
{
    const struct sscp_hdr *hdr = buf;
    if (fast_drop_flag && ntohs(hdr->flags) == fast_drop_flag) {
        fast_drop_flag = 0;
        return (int)len;
    }
    return vnet_send(user, buf, len);
}

static int run_0rtt_case(uint32_t peer, uint32_t cookie,
                         size_t req_len, size_t rsp_len,
                         uint16_t drop_flag, uint32_t *out_cookie,
                         uint32_t *out_first, uint32_t *out_rsp)
{
    struct vnet_endpoint ea = {0}, eb = {1};
    struct sscp_transport_class ta = {.send = send_fast, .user = &ea};
    struct sscp_transport_class tb = {.send = send_fast, .user = &eb};
    unsigned char req[4096], rsp[14300], rbuf[2048];
    struct sscp_stream *cli, *srv;
    size_t i, s_rx = 0, c_rx = 0;
    uint64_t t0;
    uint32_t first_ms = 0, rsp_ms = 0;
    int rsp_sent = 0, ok = 0;

    for (i = 0; i < req_len; ++i) req[i] = (unsigned char)(i * 31U + 7U);
    for (i = 0; i < rsp_len; ++i) rsp[i] = (unsigned char)(i * 17U + 3U);

    fast_drop_flag = drop_flag;
    cli = sscp_stream_alloc(&ta, 1, 2);
    srv = sscp_stream_alloc(&tb, 2, 1);
    sscp_set_cc(1, SSCP_CC_AIMD);
    sscp_set_cc(2, SSCP_CC_AIMD);
    sscp_set_peer(2, peer);

    t0 = sscp_now_time();
    if (sscp_connect(1, cookie, req, req_len) != 0)
        goto out;

    while (sscp_now_time() - t0 < 5000U * SSCP_TICK_SCALE) {
        int n;
        if (vnet_step()) break;
        if (!req_len && cli->state == SSCP_ESTABLISHED && srv->state == SSCP_ESTABLISHED) {
            rsp_sent = 1;
            break;
        }
        while ((n = sscp_recv(2, rbuf, sizeof(rbuf))) > 0) {
            if (!first_ms) first_ms = (uint32_t)(sscp_now_time() - t0);
            if (s_rx + (size_t)n > req_len || memcmp(rbuf, req + s_rx, (size_t)n))
                goto out;
            s_rx += (size_t)n;
            if (s_rx == req_len && !rsp_sent) {
                sscp_send(2, rsp, rsp_len);
                rsp_sent = 1;
            }
        }
        while ((n = sscp_recv(1, rbuf, sizeof(rbuf))) > 0) {
            if (c_rx + (size_t)n > rsp_len || memcmp(rbuf, rsp + c_rx, (size_t)n))
                goto out;
            c_rx += (size_t)n;
            if (c_rx == rsp_len) {
                rsp_ms = (uint32_t)(sscp_now_time() - t0);
                break;
            }
        }
        if (req_len && c_rx == rsp_len)
            break;
    }

    ok = rsp_sent && s_rx == req_len && c_rx == rsp_len;
    if (ok && out_cookie) *out_cookie = sscp_get_cookie(1);
    if (ok && out_first) *out_first = first_ms;
    if (ok && out_rsp) *out_rsp = rsp_ms;
out:
    sscp_stream_free(cli);
    sscp_stream_free(srv);
    return ok;
}

static int run_0rtt_suite(void)
{
    uint32_t peer = 0x10203040U, c = 0, c2 = 0, first = 0, rsp = 0;
    int ok = 1;

    vnet_init(50U, 100, 0, 7);
    if (sscp_init(16)) return 1;

    ok &= run_0rtt_case(peer, 0, 0, 0, 0, &c, NULL, NULL) && c != 0;
    ok &= run_0rtt_case(peer, c, 4000, 512, 0, &c2, &first, &rsp) &&
          c2 == c && first <= 65U * SSCP_TICK_SCALE;
    ok &= run_0rtt_case(peer, c ^ 1U, 4000, 512, 0, &c2, &first, &rsp) &&
          c2 == c && first >= 140U * SSCP_TICK_SCALE;
    ok &= run_0rtt_case(peer, c, 4000, 512, SSCP_FLAG_CONNECT, &c2, &first, &rsp) &&
          c2 == c;
    ok &= run_0rtt_case(peer, c, 512, 14300, SSCP_FLAG_CONNECT_ACK, &c2, &first, &rsp) &&
          c2 == c && rsp <= 130U * SSCP_TICK_SCALE;

    sscp_deinit();
    vnet_free();
    printf("%s [0rtt]: cookie=0x%x\n", ok ? "PASS" : "FAIL", c);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    struct vnet_endpoint ea = {0}, eb = {1};
    struct sscp_transport_class ta = {.send = send_a, .user = &ea};
    struct sscp_transport_class tb = {.send = vnet_send, .user = &eb};
    unsigned requested = 0;
    int rescue = 0, ok = 0, established = 0;
    uint64_t est_time = 0;
    uint32_t a_srtt = 0, b_srtt = 0;

    if (argc != 2) return 2;
    if (!strcmp(argv[1], "0rtt"))
        return run_0rtt_suite();
    if (!strcmp(argv[1], "rescue")) {
        rescue = 1;
        requested = 1;
    }
    if (!rescue) {
        requested = (unsigned)atoi(argv[1]);
        if (requested != 1 && requested != 2) return 2;
    }
    remaining = requested;

    vnet_init(10, 100, 0, 7);
    if (sscp_init(16) ||
        transfer_init(&b, &tb, 2, 1, 0, 1048576, SSCP_CC_AIMD) ||
        transfer_init(&a, &ta, 1, 2, 1, 1048576, SSCP_CC_AIMD)) return 1;
    vnet_attach(&a, &b);

    while (sscp_now_time() < 30000U * SSCP_TICK_SCALE) {
        if (vnet_step()) break;
        if (!a.established && !sscp_is_closed(a.fd) &&
            a.stream->state == SSCP_ESTABLISHED && a.stream->t_retrans.active) break;
        if (!b.established && !sscp_is_closed(b.fd) &&
            b.stream->state == SSCP_ESTABLISHED && b.stream->t_retrans.active) break;
        if (!established && !sscp_is_closed(a.fd) && !sscp_is_closed(b.fd) &&
            a.stream->state == SSCP_ESTABLISHED && b.stream->state == SSCP_ESTABLISHED) {
            established = 1;
            est_time = sscp_now_time();
            a_srtt = a.stream->srtt;
            b_srtt = b.stream->srtt;
        }
        if (established || rescue) {
            if (transfer_step(&a) || transfer_step(&b)) break;
        }
        if (a.done && b.done) {
            ok = established && dropped == requested && a_srtt > 0;
            if (rescue)
                ok = ok && est_time < 80U * SSCP_TICK_SCALE && b_srtt > 0;
            break;
        }
    }
    transfer_cleanup(&a);
    transfer_cleanup(&b);
    sscp_deinit();
    vnet_free();
    printf("%s [%s]: dropped=%u est_ms=%.1f a_srtt=%.1f b_srtt=%.1f\n",
           ok ? "PASS" : "FAIL", argv[1], dropped,
           (double)est_time / SSCP_TICK_SCALE,
           (double)a_srtt / SSCP_TICK_SCALE,
           (double)b_srtt / SSCP_TICK_SCALE);
    return ok ? 0 : 1;
}
