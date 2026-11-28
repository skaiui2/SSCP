/* Fixed-destination TCP forwarding over one independent SSCP stream per connection. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L
#ifdef _WIN32
#define NOMINMAX
#ifndef FD_SETSIZE
#define FD_SETSIZE 512
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET socket_t;
#define BAD_SOCKET INVALID_SOCKET
#define close_socket closesocket
#define SHUT_WRITE SD_SEND
static int transient(void) {
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR;
}
static int nonblocking(socket_t s) {
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on);
}
#else
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/select.h>
typedef int socket_t;
#define BAD_SOCKET (-1)
#define close_socket close
#define SHUT_WRITE SHUT_WR
static int transient(void) {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR;
}
static int nonblocking(socket_t s) {
    int flags = fcntl(s, F_GETFL);
    return flags < 0 || s >= FD_SETSIZE ? -1 : fcntl(s, F_SETFL, flags | O_NONBLOCK);
}
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <math.h>
#include "obfs.h"
#ifndef SSCP_CORE_INCLUDED
#define SSCP_CORE_INCLUDED
#include "sscp.c"
#endif

enum {
    MAX_FLOWS = 256,
    BLOCK = 16384,
    BACKLOG = 4 * 1024 * 1024,
    UDP_BUF_BYTES = 4 * 1024 * 1024,
    PSK_TAG_LEN = 4,
    GATED_ENTER_PPM = 5000,
    GATED_EXIT_PPM = 2500,
    DUP_QUEUE_CAP = 64,
    DUP_STEP_MS = 8,
    DUP_SMALL_PAYLOAD = 600,
    DUP_EARLY_BYTES = 8192
};
/* 2-byte network order length; zero = TCP EOF, 65535 = peer delivered our EOF. */
enum { END_STREAM = 0, END_DELIVERED = 65535 };

enum relay_cc_mode {
    RELAY_CC_AIMD = 0,
    RELAY_CC_PROB = 1,
    RELAY_CC_CUBIC = 2,
    RELAY_CC_PROB_GATED = 3,
    RELAY_CC_CUBIC_LOSS10 = 4
};

static const char *const relay_cc_names[] = {"aimd", "prob", "cubic", "prob-gated", "cubic-loss10"};

enum { CUBIC_LOSS10_Q16 = 6554 }; /* 10.0% loss threshold in Q16.16 */

struct flow {
    int id;
    socket_t tcp;
    struct sockaddr_in peer;
    struct sscp_transport_class transport;
    struct sscp_stream *stream;
    int connecting, closing, local_eof, remote_eof, confirm_pending, confirmed;
    unsigned char outgoing[BLOCK + 2], incoming[BLOCK], header[2];
    int queued, header_used, remaining, start, end;
    uint64_t from_tcp, to_tcp;
    /* Paper-aligned Gated SCP-PROB per-flow state. */
    void (*native_ack)(struct sscp_stream *, uint32_t);
    uint32_t block_tick, block_segments, block_gaps, recent_ppm, prev_ppm;
    uint32_t block_acked_bytes, prev_rtx_cnt;
    uint32_t pending_hole, qualifying_blocks, low_loss_blocks, admission_ppm;
    uint32_t mode_switches, phase_switches;
    uint32_t cubic_guard_seq;
    int hole_pending, prob_active, high_evidence, queued_in_block, backlog_blocked;
    double max_backlog_packets, live_ppm, raw_srtt;
};
static struct flow flows[MAX_FLOWS];
static struct sscp_stream ct_calibration;
static struct sockaddr_in target;
static socket_t udp, listener = BAD_SOCKET;
static int server;
static uint32_t next_id;
static enum relay_cc_mode cc_mode = RELAY_CC_AIMD;
static uint32_t prob_span_ms = 100U;
static uint32_t prob_loss_q16 = 8000U;
static int psk_enabled;
static unsigned char psk_tag[PSK_TAG_LEN];
static const char *psk_secret;
static enum obfs_mode obfs_mode = OBFS_NONE;
static uint8_t obfs_pad;
static int dup_copies = 1;
static struct obfs_ctx obfs;
struct dup_slot {
    int active;
    uint32_t due_ms;
    struct sockaddr_in peer;
    int len;
    unsigned char wire[MTU + OBFS_MAX_OVERHEAD];
};
static struct dup_slot dup_queue[DUP_QUEUE_CAP];
static FILE *trace_file;
static uint64_t tx_bytes, rx_bytes, tx_packets, rx_packets, rx_dropped_auth, app_read, app_written;

static void stats(void) {
    printf("{\"event\":\"stats\",\"udp_tx_bytes\":%" PRIu64 ",\"udp_rx_bytes\":%" PRIu64
           ",\"udp_tx_packets\":%" PRIu64 ",\"udp_rx_packets\":%" PRIu64
           ",\"udp_dropped_auth\":%" PRIu64
           ",\"tcp_read_bytes\":%" PRIu64 ",\"tcp_written_bytes\":%" PRIu64 "}\n",
           tx_bytes, rx_bytes, tx_packets, rx_packets, rx_dropped_auth, app_read, app_written);
}

static void trace_row(const char *event, const struct flow *f) {
    if (!trace_file || !f) return;
    const struct sscp_stream *s =
        hashmap_get(&sscp_stream_map, (void *)(uintptr_t)f->id);
    uint32_t srtt = s ? s->srtt : 0;
    uint32_t rtt_base = s ? s->rtt_base : 0;
    uint32_t rtt_sample = s ? s->rtt_sample : 0;
    uint32_t rto = s ? s->rto : 0;
    uint32_t cwnd = s ? s->cwnd : 0;
    uint32_t flight = s ? (s->snd_nxt - s->snd_una) : 0;
    uint32_t ssthresh = s ? s->ssthresh : 0;
    unsigned cong_q = s ? (unsigned)s->cong_q : 0U;
    unsigned cc_phase = s ? (unsigned)s->cc_phase : 0U;
    fprintf(trace_file,
            "%u,%s,%d,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%.2f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
            sscp_now_time(), event, f->id, relay_cc_names[cc_mode],
            srtt, rtt_base, rtt_sample, rto, cwnd, flight, ssthresh,
            cong_q, cc_phase,
            cc_mode == RELAY_CC_PROB ? 1 : f->prob_active,
            f->mode_switches, f->recent_ppm, f->live_ppm,
            f->from_tcp, f->to_tcp, tx_bytes, rx_bytes);
}

static void derive_psk_tag(const char *key, unsigned char tag[PSK_TAG_LEN]) {
    uint32_t h = 2166136261U;
    for (const unsigned char *p = (const unsigned char *)key; *p; ++p) {
        h ^= (uint32_t)*p;
        h *= 16777619U;
    }
    tag[0] = (unsigned char)(h >> 24);
    tag[1] = (unsigned char)(h >> 16);
    tag[2] = (unsigned char)(h >> 8);
    tag[3] = (unsigned char)h;
}

static struct flow *flow_for_fd(uint32_t fd) {
    for (int i = 0; i < MAX_FLOWS; ++i) {
        if (flows[i].id == (int)fd) return &flows[i];
    }
    return NULL;
}

static int queue_allows_prob(const struct sscp_stream *stream) {
    return stream->rtt_base && stream->srtt <= 2U * stream->rtt_base;
}

static double observed_backlog_packets(const struct sscp_stream *stream) {
    uint32_t raw = stream->rtt_sample;
    uint32_t base = stream->rtt_base;
    uint32_t noise = stream->rtt_jitter << 1;
    if (!base || raw <= base + noise) return 0.0;
    double flight_packets = (double)(stream->snd_nxt - stream->snd_una) / MSS;
    return flight_packets * (double)(raw - base - noise) / raw;
}

static void assess_evidence(struct flow *f, struct sscp_stream *stream, uint32_t acked) {
    uint32_t now = sscp_now_time();
    uint32_t segs;
    uint32_t gap;

    if (!f->block_tick) f->block_tick = now;
    if (stream->rtt_sample) {
        double r = (double)stream->rtt_sample / SSCP_TICK_SCALE;
        f->raw_srtt = f->raw_srtt > 0.0 ? (0.875 * f->raw_srtt + 0.125 * r) : r;
    }
    f->block_acked_bytes += acked;
    segs = f->block_acked_bytes / (uint32_t)MSS;
    f->block_acked_bytes %= (uint32_t)MSS;
    f->block_segments += segs;
    f->queued_in_block |= !queue_allows_prob(stream);
    double backlog = observed_backlog_packets(stream);
    if (backlog > f->max_backlog_packets) f->max_backlog_packets = backlog;
    f->backlog_blocked |= backlog >= 3.0;
    /* Multi-hole SACK accurate loss count via monotonic stream->rtx_cnt. */
    gap = stream->rtx_cnt - f->prev_rtx_cnt;
    f->prev_rtx_cnt = stream->rtx_cnt;
    f->block_gaps += gap;
    if (f->prob_active && (segs > 0 || gap > 0)) {
        uint32_t tx_segs = segs + gap;
        double win_segs = fmax(64.0, 2.0 * (double)stream->cwnd / MSS);
        double alpha = fmin(1.0, (double)tx_segs / win_segs);
        double step_ppm = ((double)gap * 1000000.0) / (double)tx_segs;
        f->live_ppm = (1.0 - alpha) * f->live_ppm + alpha * step_ppm;
    }

    if ((now - f->block_tick >= 2000U * SSCP_TICK_SCALE && f->block_segments >= 16) ||
        f->block_segments >= 64) {
        uint32_t block_tx = f->block_segments + f->block_gaps;
        f->prev_ppm = f->recent_ppm;
        f->recent_ppm = block_tx
            ? (uint32_t)((uint64_t)f->block_gaps * 1000000U / block_tx)
            : 0U;
        int enough = f->block_segments >= 16;
        if (enough && f->recent_ppm >= GATED_ENTER_PPM && !f->queued_in_block &&
            !f->backlog_blocked) {
            ++f->qualifying_blocks;
            f->low_loss_blocks = 0;
        } else {
            f->qualifying_blocks = 0;
            if (enough && f->recent_ppm <= GATED_EXIT_PPM)
                ++f->low_loss_blocks;
            else
                f->low_loss_blocks = 0;
        }

        if (!enough || f->queued_in_block || f->low_loss_blocks >= 2 ||
            (!f->prob_active && f->backlog_blocked))
            f->high_evidence = 0;
        else if (f->qualifying_blocks >= 2)
            f->high_evidence = 1;

        f->block_tick = now;
        f->block_segments = 0;
        f->block_gaps = 0;
        f->queued_in_block = 0;
        f->max_backlog_packets = 0;
        f->backlog_blocked = 0;
    }

    if (stream->fr_active && !f->prob_active) return;
    if (!queue_allows_prob(stream)) {
        f->high_evidence = 0;
        f->qualifying_blocks = 0;
    }
    int next_mode = f->high_evidence && queue_allows_prob(stream) &&
                    (f->prob_active || !f->backlog_blocked);
    if (next_mode == f->prob_active) return;
    f->prob_active = next_mode;
    ++f->mode_switches;
    stream->cc_id = f->prob_active ? SSCP_CC_PROB : SSCP_CC_AIMD;
    if (f->prob_active) {
        uint32_t adm = f->recent_ppm > f->prev_ppm ? f->recent_ppm : f->prev_ppm;
        if (adm > 800000U) adm = 800000U;
        f->admission_ppm = adm ? adm : GATED_ENTER_PPM;
        f->live_ppm = (double)f->admission_ppm;
        uint32_t adm_q16 = (uint32_t)(((uint64_t)f->admission_ppm * 65536ULL) / 1000000ULL);
        if (adm_q16 > 65535U) adm_q16 = 65535U;
        sscp_prob_configure(stream, 100, adm_q16);
        stream->cc_phase = SSCP_CC_PHASE_INC;
        stream->cong_q_ema = 0;
        stream->ssthresh = CWND_WIN_MAX;
    }
    if (trace_file) {
        trace_row("switch", f);
        fflush(trace_file);
    }
}

static void gated_prob_ack(const struct flow *f, struct sscp_stream *stream, uint32_t acked) {
    double base_ms = (double)stream->rtt_base / SSCP_TICK_SCALE;
    double srtt_ms = f->raw_srtt > base_ms ? f->raw_srtt : ((double)stream->srtt / SSCP_TICK_SCALE);
    double queue_ms = fmax(0.0, ((double)stream->srtt - stream->rtt_base) / SSCP_TICK_SCALE);
    double rto_min_ms = (double)SSCP_RTO_MIN / SSCP_TICK_SCALE;

    double base_ppm = fmax((double)f->admission_ppm, (double)GATED_ENTER_PPM);
    double p0 = fmin(0.8, base_ppm / 1000000.0);
    double sigma_ppm = 1000000.0 * sqrt(p0 * (1.0 - p0) / 64.0);

    double jitter_ms = (double)(stream->rtt_jitter << 1) / SSCP_TICK_SCALE;
    double raw_queue_ms = fmax(0.0, srtt_ms - base_ms - jitter_ms);
    double flight_pkts = (double)(stream->snd_nxt - stream->snd_una) / MSS;
    double smooth_backlog = srtt_ms > base_ms ? (flight_pkts * raw_queue_ms / srtt_ms) : 0.0;
    double queue_gate = fmin(1.0, smooth_backlog / 1.5);
    double thresh_ppm = 1.30 * base_ppm + 2.8 * sigma_ppm;
    double z_excess = sigma_ppm > 0.0 ? fmax(0.0, (f->live_ppm - thresh_ppm) / sigma_ppm) : 0.0;
    double recovery_ms = rto_min_ms * fmin(0.8, (double)f->recent_ppm / 1000000.0);
    double beta = stream->prob_beta_q16 ? (double)stream->prob_beta_q16 : (double)ct_calibration.prob_beta_q16;
    double gamma = stream->prob_beta_q16 ? (double)stream->prob_gamma_q16 : (double)ct_calibration.prob_gamma_q16;
    double d_star_ms = -gamma / beta;
    if (d_star_ms < 20.0) d_star_ms = 20.0;
    double overflow_ms = 1.5 * d_star_ms * queue_gate * z_excess;

    double d = queue_ms + recovery_ms + overflow_ms;
    double score = gamma + beta * d;

    stream->d = (int32_t)(d * 65536.0);
    stream->z = (int32_t)score;
    stream->cong_q = logistic(stream->z);
    stream->cong_q_ema = stream->cong_q_ema
        ? (uint16_t)((7U * stream->cong_q_ema + stream->cong_q) >> 3)
        : stream->cong_q;
    sscp_update_cwnd_fast(stream, acked);
}

static void gated_on_sender_ack(struct sscp_stream *stream, uint32_t acked) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (!f) {
        sscp_aimd_on_ack(stream, acked);
        return;
    }
    unsigned phase_before = stream->cc_phase;
    int active_before = f->prob_active;
    assess_evidence(f, stream, acked);
    if (f->prob_active)
        gated_prob_ack(f, stream, acked);
    else
        f->native_ack(stream, acked);
    if (active_before && f->prob_active && phase_before != stream->cc_phase)
        ++f->phase_switches;
}

static void gated_on_loss(struct sscp_stream *stream) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (f && f->prob_active)
        sscp_prob_on_loss(stream);
    else
        sscp_aimd_on_loss(stream);
}

static void gated_on_timeout(struct sscp_stream *stream) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (f && f->prob_active)
        sscp_prob_on_timeout(stream);
    else
        sscp_aimd_on_timeout(stream);
}

static uint64_t gated_pacing_work(struct sscp_stream *stream, uint32_t frag_len) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (f && f->prob_active)
        return sscp_prob_pacing_work(stream, frag_len);
    return sscp_aimd_pacing_work(stream, frag_len);
}

static void cubic_loss10_on_loss(struct sscp_stream *stream) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (f && f->cubic_guard_seq && SEQ_LT(stream->snd_una, f->cubic_guard_seq)) {
        stream->fr_active = 0;
        stream->recover_seq = 0;
        return;
    }
    if (f)
        f->cubic_guard_seq = stream->snd_nxt ? stream->snd_nxt : 1U;
    /* Use smooth ~256-pkt EWMA loss rate stream->p (Q16.16, 10% = 6554). */
    if (stream->p >= CUBIC_LOSS10_Q16) {
        sscp_cubic_on_loss(stream);
        return;
    }
    /* Loss rate < 10%: ignore window reduction and keep growing across random loss. */
    stream->fr_active = 0;
    stream->recover_seq = 0;
}

static void cubic_loss10_on_timeout(struct sscp_stream *stream) {
    if (stream->p >= CUBIC_LOSS10_Q16 || stream->timeout_count >= 2) {
        sscp_cubic_on_timeout(stream);
    }
}

static int endpoint(const char *ip, const char *port, struct sockaddr_in *a) {
    char *end;
    long number = strtol(port, &end, 10);
    if (!*port || *end || number < 1 || number > 65535) return -1;
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)number);
    return inet_pton(AF_INET, ip, &a->sin_addr) == 1 ? 0 : -1;
}
static socket_t open_socket(int type) {
    socket_t s = socket(AF_INET, type, 0);
    if (s != BAD_SOCKET && nonblocking(s)) { close_socket(s); return BAD_SOCKET; }
    return s;
}
static int should_dup_packet(const struct flow *f, const void *buf, size_t len) {
    if (dup_copies <= 1 || len < sizeof(struct sscp_hdr)) return 0;
    struct sscp_hdr hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.flags & (SSCP_FLAG_CONNECT | SSCP_FLAG_CONNECT_ACK | SSCP_FLAG_FIN))
        return 1;
    if (hdr.flags & SSCP_FLAG_DATA) {
        uint16_t plen = ntohs(hdr.len);
        if (plen < DUP_SMALL_PAYLOAD || f->from_tcp <= DUP_EARLY_BYTES)
            return 1;
    }
    return 0;
}
static void schedule_dup_copies(const struct sockaddr_in *peer, const unsigned char *wire, int total) {
    uint32_t now = sscp_now_time();
    for (int copy = 1; copy < dup_copies; ++copy) {
        for (int i = 0; i < DUP_QUEUE_CAP; ++i) {
            if (dup_queue[i].active) continue;
            dup_queue[i].active = 1;
            dup_queue[i].due_ms = now + (uint32_t)(copy * DUP_STEP_MS);
            dup_queue[i].peer = *peer;
            dup_queue[i].len = total;
            memcpy(dup_queue[i].wire, wire, (size_t)total);
            break;
        }
    }
}
static void flush_dup_queue(void) {
    if (dup_copies <= 1) return;
    uint32_t now = sscp_now_time();
    for (int i = 0; i < DUP_QUEUE_CAP; ++i) {
        if (!dup_queue[i].active || SEQ_GT(dup_queue[i].due_ms, now)) continue;
        int n = sendto(udp, (const char *)dup_queue[i].wire, dup_queue[i].len, 0,
                       (struct sockaddr *)&dup_queue[i].peer, sizeof(dup_queue[i].peer));
        if (n > 0) { tx_bytes += n; ++tx_packets; }
        dup_queue[i].active = 0;
    }
}
static int udp_send(void *user, const void *buf, size_t len) {
    struct flow *f = user;
    if (obfs_mode != OBFS_NONE) {
        if (len > MTU) return -1;
        unsigned char wire[MTU + OBFS_MAX_OVERHEAD];
        int total = obfs_wrap(&obfs, (const uint8_t *)buf, len, wire, sizeof(wire));
        if (total < 0) return -1;
        int n = sendto(udp, (const char *)wire, total, 0,
                       (struct sockaddr *)&f->peer, sizeof(f->peer));
        if (n > 0) { tx_bytes += n; ++tx_packets; }
        if (n == total && should_dup_packet(f, buf, len))
            schedule_dup_copies(&f->peer, wire, total);
        return n == total ? (int)len : -1;
    }
    if (!psk_enabled) {
        int n = sendto(udp, (const char *)buf, (int)len, 0,
                       (struct sockaddr *)&f->peer, sizeof(f->peer));
        if (n > 0) { tx_bytes += n; ++tx_packets; }
        return n;
    }
    if (len > MTU) return -1;
    unsigned char frame[MTU + PSK_TAG_LEN];
    memcpy(frame, psk_tag, PSK_TAG_LEN);
    memcpy(frame + PSK_TAG_LEN, buf, len);
    int total = (int)(len + PSK_TAG_LEN);
    int n = sendto(udp, (const char *)frame, total, 0,
                   (struct sockaddr *)&f->peer, sizeof(f->peer));
    if (n > 0) { tx_bytes += n; ++tx_packets; }
    return n == total ? (int)len : -1;
}
static struct flow *new_flow(int id, struct sockaddr_in peer) {
    for (int i = 0; i < MAX_FLOWS; ++i) {
        struct flow *f = &flows[i];
        if (f->id) continue;
        memset(f, 0, sizeof(*f));
        f->tcp = BAD_SOCKET;
        f->peer = peer;
        f->transport.send = udp_send;
        f->transport.user = f;
        f->stream = sscp_stream_alloc(&f->transport, id, id);
        if (!f->stream) return NULL;
        f->id = id;
        enum sscp_cc_id base_cc = SSCP_CC_AIMD;
        if (cc_mode == RELAY_CC_PROB) base_cc = SSCP_CC_PROB;
        else if (cc_mode == RELAY_CC_CUBIC || cc_mode == RELAY_CC_CUBIC_LOSS10) base_cc = SSCP_CC_CUBIC;
        sscp_set_cc(id, base_cc);
        if (cc_mode == RELAY_CC_PROB) {
            sscp_prob_configure(f->stream, prob_span_ms, prob_loss_q16);
        } else if (cc_mode == RELAY_CC_CUBIC_LOSS10) {
            f->stream->cc_on_loss    = cubic_loss10_on_loss;
            f->stream->cc_on_timeout = cubic_loss10_on_timeout;
        } else if (cc_mode == RELAY_CC_PROB_GATED) {
            if (!ct_calibration.prob_beta_q16)
                sscp_prob_configure(&ct_calibration, prob_span_ms, prob_loss_q16);
            f->native_ack = f->stream->cc_on_ack;
            f->stream->cc_on_ack      = gated_on_sender_ack;
            f->stream->cc_on_loss     = gated_on_loss;
            f->stream->cc_on_timeout  = gated_on_timeout;
            f->stream->cc_pacing_work = gated_pacing_work;
        }
        return f;
    }
    return NULL;
}
static void start_close(struct flow *f) {
    if (f->closing) return;
    f->closing = 1;
    if (f->tcp != BAD_SOCKET) { close_socket(f->tcp); f->tcp = BAD_SOCKET; }
    sscp_close(f->id);
}
static void accept_client(void) {
    socket_t s = accept(listener, NULL, NULL);
    if (s == BAD_SOCKET) return;
    if (nonblocking(s)) { close_socket(s); return; }
    next_id = next_id % INT_MAX + 1;
    struct flow *f = new_flow((int)next_id, target);
    if (!f) { close_socket(s); return; }
    f->tcp = s;
    if (sscp_connect(f->id)) start_close(f);
}
static void receive_datagrams(void) {
    unsigned char packet[MTU + OBFS_MAX_OVERHEAD + 1];
    unsigned char plain[MTU + OBFS_MAX_OVERHEAD + 1];
    for (int count = 0; count < 128; ++count) {
        struct sockaddr_in peer = {0};
        socklen_t size = sizeof(peer);
        int n = recvfrom(udp, (char *)packet, sizeof(packet), 0, (struct sockaddr *)&peer, &size);
        if (n < 0) return;
        rx_bytes += n; ++rx_packets;
        unsigned char *payload = packet;
        int plen = n;
        if (obfs_mode != OBFS_NONE) {
            int dlen = obfs_unwrap(&obfs, packet, (size_t)n, plain, sizeof(plain));
            if (dlen < (int)sizeof(struct sscp_hdr) || dlen > MTU) {
                ++rx_dropped_auth;
                continue;
            }
            payload = plain;
            plen = dlen;
        } else if (psk_enabled) {
            if (n < PSK_TAG_LEN + (int)sizeof(struct sscp_hdr) || n > MTU + PSK_TAG_LEN ||
                memcmp(packet, psk_tag, PSK_TAG_LEN) != 0) {
                ++rx_dropped_auth;
                continue;
            }
            payload = packet + PSK_TAG_LEN;
            plen = n - PSK_TAG_LEN;
        } else if (n < (int)sizeof(struct sscp_hdr) || n > MTU) {
            continue;
        }
        struct sscp_hdr hdr;
        memcpy(&hdr, payload, sizeof(hdr));
        if (!hdr.fd || hdr.fd > INT_MAX) continue;
        struct flow *f = flow_for_fd(hdr.fd);
        if (!f && server && hdr.flags == SSCP_FLAG_CONNECT && plen == (int)sizeof(hdr)
            && !hdr.len && !sscp_checksum(payload, (size_t)plen))
            f = new_flow((int)hdr.fd, peer);
        if (!f || f->peer.sin_addr.s_addr != peer.sin_addr.s_addr || f->peer.sin_port != peer.sin_port)
            continue;
        sscp_input(NULL, payload, (size_t)plen);
        if (cc_mode == RELAY_CC_PROB_GATED && (hdr.flags & SSCP_FLAG_ACK)) {
            struct sscp_stream *s =
                hashmap_get(&sscp_stream_map, (void *)(uintptr_t)f->id);
            if (s && s->state == SSCP_ESTABLISHED) {
                uint32_t ack = ntohl(hdr.ack);
                if (ack == s->snd_una && (hdr.flags & SSCP_FLAG_SACK)) {
                    f->pending_hole = ack;
                    f->hole_pending = 1;
                }
            }
        }
    }
}
static int open_destination(struct flow *f) {
    f->tcp = open_socket(SOCK_STREAM);
    if (f->tcp == BAD_SOCKET) return -1;
    if (connect(f->tcp, (struct sockaddr *)&target, sizeof(target)) == 0) return 0;
    if (!transient()) return -1;
    f->connecting = 1;
    return 0;
}
static void enqueue_header(struct flow *f, unsigned length) {
    f->outgoing[0] = (unsigned char)(length >> 8);
    f->outgoing[1] = (unsigned char)length;
    f->queued = 2;
}
static int pump_upload(struct flow *f, int readable) {
    for (int i = 0; i < 8; ++i) {
        if (f->stream->snd_seq_q - f->stream->snd_una >= BACKLOG) break;
        if (!f->queued && f->confirm_pending) {
            enqueue_header(f, END_DELIVERED);
            f->confirm_pending = 0;
        }
        if (!f->queued) {
            if (f->local_eof || !readable) break;
            int n = recv(f->tcp, (char *)f->outgoing + 2, BLOCK, 0);
            if (n < 0) return transient() ? 0 : -1;
            enqueue_header(f, (unsigned)n);
            f->queued += n;
            f->local_eof = !n;
            f->from_tcp += n; app_read += n;
        }
        int result = sscp_send(f->id, f->outgoing, (size_t)f->queued);
        if (result == SSCP_ERR_NOBUF) break;
        if (result) return -1;
        f->queued = 0;
    }
    return 0;
}
static int pump_download(struct flow *f) {
    for (int i = 0; i < 32; ++i) {
        if (f->start < f->end) {
            int n = send(f->tcp, (char *)f->incoming + f->start, f->end - f->start, 0);
            if (n <= 0) return n < 0 && transient() ? 0 : -1;
            f->start += n;
            f->to_tcp += n; app_written += n;
            continue;
        }
        if (f->remaining) {
            int n = sscp_recv(f->id, f->incoming, f->remaining);
            if (n <= 0) return n;
            f->start = 0; f->end = n; f->remaining -= n;
            continue;
        }
        int n = sscp_recv(f->id, f->header + f->header_used, 2 - f->header_used);
        if (n <= 0) return n;
        f->header_used += n;
        if (f->header_used < 2) continue;
        unsigned length = f->header[0] * 256U + f->header[1];
        f->header_used = 0;
        if (length == END_DELIVERED) {
            if (!f->local_eof || f->confirmed) return -1;
            f->confirmed = 1;
        } else if (f->remote_eof || length > BLOCK) return -1;
        else if (length == END_STREAM) {
            if (shutdown(f->tcp, SHUT_WRITE)) return -1;
            f->remote_eof = f->confirm_pending = 1;
        } else f->remaining = (int)length;
    }
    return 0;
}
static void watch(socket_t s, fd_set *set, socket_t *largest) {
    FD_SET(s, set);
    if (s > *largest) *largest = s;
}
static int run(void) {
    uint32_t last = sscp_now_time();
    uint32_t last_trace = last;
    for (;;) {
        fd_set reads, writes, errors;
        FD_ZERO(&reads); FD_ZERO(&writes); FD_ZERO(&errors);
        socket_t largest = udp;
        watch(udp, &reads, &largest);
        if (!server) watch(listener, &reads, &largest);
        for (int i = 0; i < MAX_FLOWS; ++i) {
            struct flow *f = &flows[i];
            if (!f->id || f->closing || f->tcp == BAD_SOCKET || sscp_is_closed(f->id)) continue;
            if (f->connecting) { watch(f->tcp, &writes, &largest); watch(f->tcp, &errors, &largest); }
            else if (f->stream->state == SSCP_ESTABLISHED) {
                if (!f->local_eof && !f->queued && f->stream->snd_seq_q - f->stream->snd_una < BACKLOG)
                    watch(f->tcp, &reads, &largest);
                if (f->start < f->end) watch(f->tcp, &writes, &largest);
            }
        }
        struct timeval timeout = {0, 1000};
        if (select((int)largest + 1, &reads, &writes, &errors, &timeout) < 0) {
            if (transient()) continue;
            return 1;
        }
        if (!server && FD_ISSET(listener, &reads)) accept_client();
        if (FD_ISSET(udp, &reads)) receive_datagrams();
        flush_dup_queue();
        sscp_timer_process();
        for (int i = 0; i < MAX_FLOWS; ++i) {
            struct flow *f = &flows[i];
            if (!f->id) continue;
            if (sscp_is_closed(f->id)) {
                if (trace_file) {
                    trace_row("close", f);
                    fflush(trace_file);
                }
                if (f->tcp != BAD_SOCKET) close_socket(f->tcp);
                printf("{\"event\":\"closed\",\"flow\":%d,\"tcp_read\":%" PRIu64 ",\"tcp_written\":%" PRIu64 "}\n",
                       f->id, f->from_tcp, f->to_tcp);
                f->id = 0;
                f->stream = NULL;
                stats();
                continue;
            }
            if (f->closing || f->stream->state != SSCP_ESTABLISHED) continue;
            if (server && f->tcp == BAD_SOCKET && open_destination(f)) { start_close(f); continue; }
            if (f->connecting) {
                if (!FD_ISSET(f->tcp, &writes) && !FD_ISSET(f->tcp, &errors)) continue;
                int err = 0;
                socklen_t len = sizeof(err);
                if (getsockopt(f->tcp, SOL_SOCKET, SO_ERROR, (char *)&err, &len) || err) { start_close(f); continue; }
                f->connecting = 0;
            }
            if (pump_download(f) || pump_upload(f, FD_ISSET(f->tcp, &reads))
                || (!server && f->confirmed && f->remote_eof && !f->confirm_pending && !f->queued))
                start_close(f);
        }
        uint32_t now = sscp_now_time();
        if (trace_file && now - last_trace >= 100) {
            for (int i = 0; i < MAX_FLOWS; ++i) {
                struct flow *f = &flows[i];
                if (f->id && f->stream && f->stream->state == SSCP_ESTABLISHED)
                    trace_row("sample", f);
            }
            last_trace = now;
        }
        if (now - last >= 1000) {
            stats();
            if (trace_file) fflush(trace_file);
            last = now;
        }
    }
}
static void usage(void) {
    fprintf(stderr,
            "usage: sscp-relay client|server listen-ip port destination-ip port "
            "[aimd|prob|prob-gated|cubic|cubic-loss10] [--psk KEY] [--obfs dtls|tls] "
            "[--pad 0..64] [--dup 1..3] [--prob-span MS] [--prob-loss Q16] [--trace FILE]\n");
}
int main(int argc, char **argv) {
    struct sockaddr_in local = {0};
    const char *trace_path = NULL;
    int cc_seen = 0;
    if (argc < 6 || (strcmp(argv[1], "client") && strcmp(argv[1], "server"))
        || endpoint(argv[2], argv[3], &local) || endpoint(argv[4], argv[5], &target)) {
        usage();
        return 2;
    }
    for (int i = 6; i < argc; ++i) {
        if (!strcmp(argv[i], "--psk")) {
            if (i + 1 >= argc || !argv[i + 1][0]) { usage(); return 2; }
            psk_secret = argv[++i];
            derive_psk_tag(psk_secret, psk_tag);
            psk_enabled = 1;
        } else if (!strcmp(argv[i], "--obfs")) {
            if (i + 1 >= argc) { usage(); return 2; }
            ++i;
            if (!strcmp(argv[i], "dtls")) obfs_mode = OBFS_DTLS;
            else if (!strcmp(argv[i], "tls")) obfs_mode = OBFS_TLS;
            else if (!strcmp(argv[i], "none")) obfs_mode = OBFS_NONE;
            else { usage(); return 2; }
        } else if (!strcmp(argv[i], "--pad")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 0 || v > OBFS_MAX_PAD) { usage(); return 2; }
            obfs_pad = (uint8_t)v;
        } else if (!strcmp(argv[i], "--dup")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 1 || v > 3) { usage(); return 2; }
            dup_copies = (int)v;
        } else if (!strcmp(argv[i], "--prob-span")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v <= 0 || v > 10000) { usage(); return 2; }
            prob_span_ms = (uint32_t)v;
        } else if (!strcmp(argv[i], "--prob-loss")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 0 || v > 65536) { usage(); return 2; }
            prob_loss_q16 = (uint32_t)v;
        } else if (!strcmp(argv[i], "--trace")) {
            if (i + 1 >= argc || !argv[i + 1][0]) { usage(); return 2; }
            trace_path = argv[++i];
        } else if (!cc_seen && argv[i][0] != '-') {
            if (!strcmp(argv[i], "aimd")) cc_mode = RELAY_CC_AIMD;
            else if (!strcmp(argv[i], "prob")) cc_mode = RELAY_CC_PROB;
            else if (!strcmp(argv[i], "prob-gated")) cc_mode = RELAY_CC_PROB_GATED;
            else if (!strcmp(argv[i], "cubic")) cc_mode = RELAY_CC_CUBIC;
            else if (!strcmp(argv[i], "cubic-loss10")) cc_mode = RELAY_CC_CUBIC_LOSS10;
            else { usage(); return 2; }
            cc_seen = 1;
        } else {
            usage();
            return 2;
        }
    }
    server = !strcmp(argv[1], "server");
    if (obfs_mode != OBFS_NONE) {
        if (!psk_secret) {
            fprintf(stderr, "--obfs requires --psk KEY\n");
            return 2;
        }
        if (obfs_ctx_init(&obfs, obfs_mode, server, psk_secret, obfs_pad) != 0) {
            fprintf(stderr, "failed to initialize AEAD obfs context\n");
            return 1;
        }
    }
    if (trace_path) {
        trace_file = fopen(trace_path, "w");
        if (!trace_file) {
            fprintf(stderr, "cannot open trace file: %s\n", trace_path);
            return 1;
        }
        fputs("tick_ms,event,flow_id,cc,srtt,rtt_base,rtt_sample,rto,cwnd,flight,ssthresh,"
              "q_u16,cc_phase,prob_active,mode_switches,recent_ppm,live_ppm,"
              "tcp_read,tcp_written,udp_tx_bytes,udp_rx_bytes\n", trace_file);
        fflush(trace_file);
    }
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 1;
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    udp = open_socket(SOCK_DGRAM);
    if (!server) listener = open_socket(SOCK_STREAM);
    socket_t bound = server ? udp : listener;
    if (udp == BAD_SOCKET || bound == BAD_SOCKET ||
        bind(bound, (struct sockaddr *)&local, sizeof(local)) || (!server && listen(listener, MAX_FLOWS))) {
        fprintf(stderr, "cannot open relay listener at %s:%s\n", argv[2], argv[3]);
        return 1;
    }
    int buf_sz = UDP_BUF_BYTES;
    setsockopt(udp, SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));
    setsockopt(udp, SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
    /* Winsock requires a bound datagram socket before selecting it for reads. */
    if (!server) {
        struct sockaddr_in ephemeral = {0};
        ephemeral.sin_family = AF_INET;
        if (bind(udp, (struct sockaddr *)&ephemeral, sizeof(ephemeral))) return 1;
    }
    if (sscp_init(MAX_FLOWS)) return 1;
    if (sscp_prob_configure(&ct_calibration, 100, 8000)) return 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    next_id = sscp_now_time() % INT_MAX;
    puts("{\"event\":\"ready\"}");
    return run();
}
