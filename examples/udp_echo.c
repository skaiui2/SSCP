/*
 * Minimal POSIX UDP echo example demonstrating SSCP integration:
 *   - monotonic clock (sscp_now_time)
 *   - UDP transport callbacks (sscp_transport_class)
 *   - poll() sleep via sscp_timer_next() + sscp_timer_process()
 *   - 1-RTT handshake, sscp_state(), sscp_send/recv(), graceful sscp_close()
 *
 * Usage:
 *   sscp_udp_echo server <port>
 *   sscp_udp_echo client <ip> <port> [message]
 */
#define _POSIX_C_SOURCE 200809L
#include "sscp.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct udp_peer {
    int sock;
    struct sockaddr_in addr;
    int has_addr;
};

uint64_t sscp_now_time(void)
{
    struct timespec ts;
    uint64_t scale = (uint64_t)SSCP_TICK_SCALE;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL * scale +
           ((uint64_t)ts.tv_nsec * scale) / 1000000ULL;
}

static int udp_send_cb(void *user, const void *buf, size_t len)
{
    struct udp_peer *peer = user;
    ssize_t n;

    if (!peer->has_addr)
        return -1;
    n = sendto(peer->sock, buf, len, 0,
               (const struct sockaddr *)&peer->addr, sizeof(peer->addr));
    return n < 0 ? -1 : (int)n;
}

static int udp_wait_and_recv(struct udp_peer *peer, uint64_t wait_ticks)
{
    struct pollfd pfd;
    uint8_t pkt[SSCP_MTU];
    struct sockaddr_in from;
    socklen_t from_len;
    uint64_t ms;
    int timeout_ms = -1;
    int rc;
    ssize_t n;

    if (wait_ticks != UINT64_MAX) {
        ms = wait_ticks / (uint64_t)SSCP_TICK_SCALE;
        if (wait_ticks > 0 && ms == 0)
            ms = 1;
        if (ms > (uint64_t)INT_MAX)
            ms = (uint64_t)INT_MAX;
        timeout_ms = (int)ms;
    }

    pfd = (struct pollfd) { .fd = peer->sock, .events = POLLIN };
    rc = poll(&pfd, 1, timeout_ms);
    if (rc <= 0)
        return rc;

    from_len = sizeof(from);
    n = recvfrom(peer->sock, pkt, sizeof(pkt), 0,
                 (struct sockaddr *)&from, &from_len);
    if (n <= 0)
        return 0;

    peer->addr = from;
    peer->has_addr = 1;
    sscp_input(NULL, pkt, (size_t)n);
    return 1;
}

static int run_server(struct udp_peer *peer, int fd)
{
    char buf[1024];
    int established = 0;
    int n;

    for (;;) {
        sscp_timer_process();
        if (sscp_state(fd) == SSCP_ESTABLISHED)
            established = 1;
        while ((n = sscp_recv(fd, buf, sizeof(buf))) > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
            fputc('\n', stdout);
            fflush(stdout);
            sscp_send(fd, buf, (size_t)n);
        }
        if (established && sscp_is_closed(fd))
            return 0;
        if (udp_wait_and_recv(peer, sscp_timer_next()) < 0)
            return 1;
    }
}

static int run_client(struct udp_peer *peer, int fd, const char *msg)
{
    size_t len = strlen(msg);
    size_t got = 0;
    int sent = 0;
    int closing = 0;
    char buf[1024];
    int n;

    if (sscp_connect(fd, 0, NULL, 0) != 0)
        return 1;

    for (;;) {
        sscp_timer_process();
        if (!sent && sscp_state(fd) == SSCP_ESTABLISHED) {
            if (sscp_send(fd, msg, len) == 0)
                sent = 1;
        }
        while ((n = sscp_recv(fd, buf, sizeof(buf))) > 0) {
            fwrite(buf, 1, (size_t)n, stdout);
            got += (size_t)n;
        }
        if (!closing && got >= len) {
            fputc('\n', stdout);
            fflush(stdout);
            sscp_close(fd);
            closing = 1;
        }
        if (closing && sscp_is_closed(fd))
            return 0;
        if (udp_wait_and_recv(peer, sscp_timer_next()) < 0)
            return 1;
    }
}

int main(int argc, char **argv)
{
    struct sscp_transport_class st;
    struct udp_peer peer;
    struct sockaddr_in bind_addr;
    int is_server;
    int src_fd;
    int dst_fd;
    int rc = 1;
    const char *msg = "hello sscp";

    if (argc < 3) {
        fprintf(stderr, "Usage:\n  %s server <port>\n  %s client <ip> <port> [msg]\n",
                argv[0], argv[0]);
        return 1;
    }

    is_server = strcmp(argv[1], "server") == 0;
    if (!is_server && (strcmp(argv[1], "client") != 0 || argc < 4))
        return 1;

    memset(&peer, 0, sizeof(peer));
    peer.sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (peer.sock < 0)
        return 1;

    if (is_server) {
        bind_addr = (struct sockaddr_in) {
            .sin_family = AF_INET,
            .sin_addr.s_addr = htonl(INADDR_ANY),
            .sin_port = htons((uint16_t)atoi(argv[2]))
        };
        if (bind(peer.sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0)
            goto out_sock;
        src_fd = 2;
        dst_fd = 1;
    } else {
        peer.addr.sin_family = AF_INET;
        peer.addr.sin_port = htons((uint16_t)atoi(argv[3]));
        if (inet_pton(AF_INET, argv[2], &peer.addr.sin_addr) != 1)
            goto out_sock;
        peer.has_addr = 1;
        if (argc >= 5)
            msg = argv[4];
        src_fd = 1;
        dst_fd = 2;
    }

    st = (struct sscp_transport_class) { .send = udp_send_cb, .user = &peer };
    if (sscp_init(8) != 0)
        goto out_sock;
    if (!sscp_stream_alloc(&st, src_fd, dst_fd))
        goto out_sscp;
    sscp_set_cc(src_fd, SSCP_CC_PROB);

    if (is_server)
        rc = run_server(&peer, src_fd);
    else
        rc = run_client(&peer, src_fd, msg);

out_sscp:
    sscp_deinit();
out_sock:
    close(peer.sock);
    return rc;
}
