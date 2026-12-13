/* Exercise the real relay framing/pumps with deterministic short TCP reads/writes,
 * the project's virtual datagram network, and the unmodified SSCP core. */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#ifdef _WIN32
#define NOMINMAX
#ifndef FD_SETSIZE
#define FD_SETSIZE 512
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <arpa/inet.h>
#endif
#define SSCP_CORE_INCLUDED
#include "sscp.c"
static int read_bytes(int side, char *dst, int n, int flags);
static int write_bytes(int side, const char *src, int n, int flags);
static int finish_bytes(int side, int direction);
#define recv read_bytes
#define send(s,p,n,f) write_bytes(s,p,n,f)
#define shutdown finish_bytes
#define main relay_program_main
#include "relay.c"
#undef main
#undef recv
#undef send
#undef shutdown
#include "../test/virtual/vnet.h"
#include "../test/common/transfer.h"

static const int length[2] = {1050681, 75431};
static int read_pos[2], write_pos[2], got_eof[2], failed;
static unsigned char pattern(int side, int offset) {
    return (unsigned char)(offset * 13 + (offset >> 8) + side);
}
static int read_bytes(int side, char *dst, int n, int flags) {
    (void)flags;
    int count = min(n, length[side] - read_pos[side]);
    count = min(count, 1493);
    for (int i = 0; i < count; ++i) dst[i] = (char)pattern(side, read_pos[side]++);
    return count;
}
static int write_bytes(int side, const char *src, int n, int flags) {
    (void)flags;
    int count = min(n, 241);
    for (int i = 0; i < count; ++i)
        if ((unsigned char)src[i] != pattern(1 - side, write_pos[side]++)) failed = 1;
    return count;
}
static int finish_bytes(int side, int direction) {
    if (direction != SHUT_WRITE || got_eof[side] || write_pos[side] != length[1 - side])
        failed = 1;
    got_eof[side] = 1;
    return 0;
}
int main(void) {
    struct flow f[2] = {0};
    struct transfer t[2] = {0};
    struct vnet_endpoint endpoints[2] = {{0}, {1}};
    vnet_init(5, 100, 5000, 13);
    sscp_init(16);
    for (int i = 0; i < 2; ++i) {
        f[i].tcp = i;
        f[i].id = i + 1;
        f[i].transport.send = vnet_send;
        f[i].transport.user = &endpoints[i];
        t[i].fd = f[i].id;
        t[i].stream = f[i].stream = sscp_stream_alloc(&f[i].transport, i + 1, 2 - i);
        if (!t[i].stream || sscp_set_cc(i + 1, SSCP_CC_AIMD)) return 1;
    }
    vnet_attach(&t[0], &t[1]);
    t[0].started = 1;
    if (sscp_connect(1, 0U, NULL, 0U)) return 1;
    for (int step = 0; step < 100000; ++step) {
        if (vnet_step() || failed) return 1;
        for (int i = 0; i < 2; ++i) {
            if (sscp_is_closed(i + 1) || f[i].stream->state != SSCP_ESTABLISHED) continue;
            if (pump_download(&f[i]) || pump_upload(&f[i], !i || got_eof[i])) return 1;
        }
        if (f[0].confirmed && f[1].confirmed && got_eof[0] && got_eof[1]) {
            printf("upload=%d download=%d dropped=%" PRIu64 " short TCP writes, both EOFs acknowledged\n",
                   write_pos[1], write_pos[0], vnet_dropped);
            return (failed || !vnet_dropped);
        }
    }
    fprintf(stderr, "timeout, received %d/%d and %d/%d\n", write_pos[1],length[0],write_pos[0],length[1]);
    return 1;
}
