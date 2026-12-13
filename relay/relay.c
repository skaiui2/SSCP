/* Fixed-destination TCP forwarding over one independent SSCP stream per connection. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#ifdef _WIN32
#define NOMINMAX
#ifndef FD_SETSIZE
#define FD_SETSIZE 512
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mmsystem.h>
typedef SOCKET socket_t;
#define BAD_SOCKET INVALID_SOCKET
#define close_socket closesocket
#define SHUT_WRITE SD_SEND
static int win_timer_active;
static void win_timer_cleanup(void) {
    if (win_timer_active) {
        timeEndPeriod(1);
        win_timer_active = 0;
    }
}
static uint64_t relay_now_us(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER cnt;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&cnt);
    return (uint64_t)((cnt.QuadPart * 1000000LL) / freq.QuadPart);
}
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
#include <time.h>
#include <sys/select.h>
typedef int socket_t;
#define BAD_SOCKET (-1)
#define close_socket close
#define SHUT_WRITE SHUT_WR
static uint64_t relay_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}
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
    BACKLOG = 8 * 1024 * 1024,
    UDP_BUF_BYTES = 4 * 1024 * 1024,
    PSK_TAG_LEN = 4,
    GATED_ENTER_PPM = 5000,
    GATED_FAST_ENTER_PPM = 200000,
    GATED_EXIT_PPM = 2500,
    DUP_QUEUE_CAP = 256,
    DUP_STEP_MS = 8,
    DUP_SMALL_PAYLOAD = 600,
    DUP_EARLY_BYTES = 8192,
    LOTTERY_MAX_CAND = 32,
    LOTTERY_MAX_PROBES = 50,
    LOTTERY_PROBE_INTERVAL_MS = 35,
    LOTTERY_TAIL_DRAIN_MS = 450,
    LOTTERY_MAX_BACKOFF_RETRIES = 3
};
/* 2-byte network order length; zero = TCP EOF, 65535 = peer delivered our EOF. */
enum { END_STREAM = 0, END_DELIVERED = 65535 };

enum relay_cc_mode {
    RELAY_CC_AIMD = 0,
    RELAY_CC_PROB = 1,
    RELAY_CC_CUBIC = 2,
    RELAY_CC_PROB_GATED = 3,
    RELAY_CC_CUBIC_LOSS10 = 4,
    RELAY_CC_PROB_GATED_CUBIC = 5
};

static const char *const relay_cc_names[] = {
    "aimd", "prob", "cubic", "prob-gated", "cubic-loss10", "prob-gated-cubic"
};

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
    uint32_t last_rtx_cnt;
    uint64_t last_trace_from, last_trace_to;
    uint32_t last_trace_sent, last_trace_rtx;
    /* Paper-aligned Gated SCP-PROB per-flow state. */
    void (*native_ack)(struct sscp_stream *, uint32_t);
    uint32_t block_tick, block_segments, block_gaps, recent_ppm, prev_ppm;
    uint32_t block_acked_bytes, prev_rtx_cnt;
    uint32_t pending_hole, qualifying_blocks, low_loss_blocks, admission_ppm;
    uint32_t mode_switches, phase_switches;
    uint32_t cubic_guard_seq;
    int hole_pending, prob_active, high_evidence, queued_in_block, backlog_blocked;
    double max_backlog_packets, live_ppm, raw_srtt;
    /* Smooth multi-signal congestion gate state for prob-gated-cubic. */
    double backlog_ewma;
    uint32_t block_acks, block_queued_acks;
    uint32_t block_unloaded_gaps, block_queued_gaps;
    uint32_t low_loss_since_ms;
    uint32_t queue_kick_until_ms;
};
static struct flow flows[MAX_FLOWS];
static struct sscp_stream ct_calibration;
static struct sockaddr_in target;
static socket_t udp, listener = BAD_SOCKET;
static int server;
static uint32_t next_id;
static uint32_t cached_cookie;
static enum relay_cc_mode cc_mode = RELAY_CC_AIMD;
static uint32_t prob_span_ms = 24U;
static uint32_t prob_loss_q16 = 8000U;
static int psk_enabled;
static unsigned char psk_tag[PSK_TAG_LEN];
static const char *psk_secret;
static enum obfs_mode obfs_mode = OBFS_NONE;
static uint8_t obfs_pad;
static int dup_copies = 1;
static uint32_t dup_step_ms = DUP_STEP_MS;
static struct obfs_ctx obfs;
static struct obfs_ctx probe_obfs;
static int bind_ip_set;
static struct in_addr bind_ip_addr;
static int lottery_cand_count;
static int lottery_probes_per_cand = 15;
static uint32_t lottery_backoff_sec = 20U;
static int lottery_runs;
static int lottery_backoff_retries;
static int lottery_retry_pending;
static uint32_t lottery_retry_due_ms;
static uint16_t active_local_port;
static uint16_t active_pub_port;
static double lottery_best_rtt_ms;
static double lottery_best_loss_pct;
static uint32_t watchdog_sec = 8U;
static uint32_t watchdog_cooldown_sec = 15U;
static uint32_t watchdog_tx_start_ms;
static uint64_t watchdog_tx_at_last_rx;
static uint32_t watchdog_cooldown_until_ms;
static uint32_t watchdog_rebinds;
static uint32_t lane_check_ms;
static uint64_t lane_prev_tx;
static uint64_t lane_prev_rtx;
static int lane_bad_streak;
static uint32_t lane_escape_cooldown_until_ms;
struct dup_slot {
    int active;
    uint32_t due_ms;
    struct sockaddr_in peer;
    int len;
    unsigned char wire[MTU + OBFS_MAX_OVERHEAD];
};
static struct dup_slot dup_queue[DUP_QUEUE_CAP];
static FILE *trace_file;
static const char *trace_path_cfg;
static uint64_t trace_max_bytes;
static uint64_t trace_bytes_written;
static uint32_t trace_interval_ms = 100U;
static int trace_skip_idle;
static const char TRACE_HEADER[] =
    "tick_ms,event,flow_id,cc,srtt,rtt_base,rtt_sample,rto,cwnd,flight,ssthresh,"
    "q_u16,cc_phase,prob_active,mode_switches,recent_ppm,live_ppm,"
    "tcp_read,tcp_written,udp_tx_bytes,udp_rx_bytes,"
    "span_ms,prob_pk,rtt_jitter,sacked,sent_cnt,rtx_cnt,timeouts\n";
static FILE *diag_file;
static const char *diag_path;
static uint64_t diag_max_bytes = 2048ULL * 1024ULL;
static uint64_t diag_bytes_written;
static uint32_t stats_interval_sec = 1U;
static int stats_skip_idle;
static uint64_t tx_bytes, rx_bytes, tx_packets, rx_packets;
static uint64_t rx_dropped_auth, rx_dropped_replay, rx_dropped_late;
static uint64_t dup_tx_packets, dup_queue_drops, probe_rx_packets;
static uint64_t app_read, app_written, flows_closed_total, rtx_closed_total, mode_switches_closed_total;
static uint64_t last_stat_tx_pkts, last_stat_rx_pkts, last_stat_app_read, last_stat_app_written;
static uint64_t last_stat_us;
static double peak_read_mbps, peak_written_mbps;

static void diag_write_line(const char *line) {
    if (!diag_file || !line) return;
    size_t len = strlen(line);
    if (diag_bytes_written + len + 1U > diag_max_bytes && diag_path) {
        fclose(diag_file);
        diag_file = NULL;
        char bak[1024];
        snprintf(bak, sizeof(bak), "%s.1", diag_path);
        remove(bak);
        rename(diag_path, bak);
        diag_file = fopen(diag_path, "wb");
        diag_bytes_written = 0;
        if (!diag_file) return;
    }
    fwrite(line, 1, len, diag_file);
    fputc('\n', diag_file);
    fflush(diag_file);
    diag_bytes_written += len + 1U;
}

static void emit_json_line(const char *line) {
    puts(line);
    diag_write_line(line);
}

static void stats(int periodic) {
    if (periodic && stats_skip_idle &&
        tx_packets == last_stat_tx_pkts && rx_packets == last_stat_rx_pkts) {
        return;
    }
    uint64_t now_u = relay_now_us();
    double dt_s = (last_stat_us && now_u > last_stat_us)
        ? ((double)(now_u - last_stat_us) / 1000000.0) : 0.0;
    double read_mbps = 0.0, written_mbps = 0.0;
    if (dt_s >= 0.05) {
        read_mbps = (double)(app_read - last_stat_app_read) * 8.0 / (dt_s * 1000000.0);
        written_mbps = (double)(app_written - last_stat_app_written) * 8.0 / (dt_s * 1000000.0);
        if (read_mbps > peak_read_mbps) peak_read_mbps = read_mbps;
        if (written_mbps > peak_written_mbps) peak_written_mbps = written_mbps;
    }
    if (periodic || !last_stat_us) {
        last_stat_tx_pkts = tx_packets;
        last_stat_rx_pkts = rx_packets;
        last_stat_app_read = app_read;
        last_stat_app_written = app_written;
        last_stat_us = now_u;
    }

    int active_flows = 0, prob_active_flows = 0;
    uint64_t rtx_total = rtx_closed_total;
    uint64_t mode_switches_total = mode_switches_closed_total;
    uint32_t min_base = 0, srtt_sum = 0, srtt_cnt = 0;
    uint64_t cwnd_sum = 0;
    for (int i = 0; i < MAX_FLOWS; ++i) {
        if (!flows[i].id) continue;
        ++active_flows;
        if (cc_mode == RELAY_CC_PROB || flows[i].prob_active) ++prob_active_flows;
        mode_switches_total += (uint64_t)flows[i].mode_switches;
        const struct sscp_stream *s =
            hashmap_get(&sscp_stream_map, (void *)(uintptr_t)flows[i].id);
        if (!s) {
            rtx_total += (uint64_t)flows[i].last_rtx_cnt;
            continue;
        }
        flows[i].last_rtx_cnt = s->rtx_cnt;
        rtx_total += (uint64_t)s->rtx_cnt;
        cwnd_sum += (uint64_t)s->cwnd;
        if (s->rtt_base && (!min_base || s->rtt_base < min_base)) min_base = s->rtt_base;
        if (s->srtt) { srtt_sum += s->srtt; ++srtt_cnt; }
    }
    double rtt_min_ms = min_base ? ((double)min_base / SSCP_TICK_SCALE) : 0.0;
    double rtt_srtt_ms = srtt_cnt ? ((double)srtt_sum / ((double)srtt_cnt * SSCP_TICK_SCALE)) : 0.0;

    char buf[1024];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"stats\",\"udp_tx_bytes\":%" PRIu64 ",\"udp_rx_bytes\":%" PRIu64
             ",\"udp_tx_packets\":%" PRIu64 ",\"udp_rx_packets\":%" PRIu64
             ",\"udp_dropped_auth\":%" PRIu64 ",\"udp_dropped_replay\":%" PRIu64
             ",\"udp_dropped_late\":%" PRIu64 ",\"udp_dup_tx\":%" PRIu64
             ",\"dup_queue_drops\":%" PRIu64 ",\"tcp_read_bytes\":%" PRIu64
             ",\"tcp_written_bytes\":%" PRIu64 ",\"active_flows\":%d,\"flows_closed\":%" PRIu64
             ",\"prob_active_flows\":%d,\"mode_switches\":%" PRIu64
             ",\"rtx_packets\":%" PRIu64 ",\"rtt_min_ms\":%.1f,\"rtt_srtt_ms\":%.1f"
             ",\"cwnd_kb\":%" PRIu64 ",\"tcp_read_mbps\":%.2f,\"tcp_written_mbps\":%.2f"
             ",\"tcp_read_peak_mbps\":%.2f,\"tcp_written_peak_mbps\":%.2f"
             ",\"local_port\":%u,\"pub_port\":%u,\"lottery_runs\":%d,\"watchdog_rebinds\":%u}",
             tx_bytes, rx_bytes, tx_packets, rx_packets,
             rx_dropped_auth, rx_dropped_replay, rx_dropped_late,
             dup_tx_packets, dup_queue_drops, app_read, app_written,
             active_flows, flows_closed_total, prob_active_flows, mode_switches_total,
             rtx_total, rtt_min_ms, rtt_srtt_ms,
             cwnd_sum / UINT64_C(1024), read_mbps, written_mbps, peak_read_mbps, peak_written_mbps,
             (unsigned)active_local_port, (unsigned)active_pub_port, lottery_runs, watchdog_rebinds);
    emit_json_line(buf);
}

/* Decimate trace log by 2x along tick_ms boundaries (preserving all concurrent flows per kept tick). */
static void trace_compact(void) {
    if (!trace_file || !trace_path_cfg) return;
    fclose(trace_file);
    trace_file = NULL;

    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.tmp", trace_path_cfg);
    uint64_t kept_bytes = 0ULL;

    for (int pass = 0; pass < 2; ++pass) {
        FILE *in = fopen(trace_path_cfg, "rb");
        FILE *out = in ? fopen(tmp, "wb") : NULL;
        if (!in || !out) {
            if (in) fclose(in);
            if (out) fclose(out);
            break;
        }
        char buf[512];
        int first_line = 1;
        int has_tick = 0;
        uint32_t prev_tick = 0U;
        uint64_t tick_idx = 0ULL;
        uint64_t row_idx = 0ULL;
        kept_bytes = 0ULL;
        while (fgets(buf, sizeof(buf), in)) {
            size_t n = strlen(buf);
            if (first_line) {
                fwrite(buf, 1, n, out);
                kept_bytes += n;
                first_line = 0;
                continue;
            }
            int keep;
            if (pass == 0) {
                char *comma = strchr(buf, ',');
                int is_sample = (comma && !strncmp(comma + 1, "sample,", 7));
                if (!is_sample) {
                    keep = 1;
                } else {
                    uint32_t tick = (uint32_t)strtoul(buf, NULL, 10);
                    if (!has_tick || tick != prev_tick) {
                        if (has_tick) ++tick_idx;
                        prev_tick = tick;
                        has_tick = 1;
                    }
                    keep = ((tick_idx & 1ULL) == 0ULL);
                }
            } else {
                keep = ((row_idx & 1ULL) == 0ULL);
            }
            ++row_idx;
            if (keep) {
                fwrite(buf, 1, n, out);
                kept_bytes += n;
            }
        }
        fclose(in);
        fclose(out);
        if (pass == 0 && kept_bytes >= (trace_max_bytes * 3ULL) / 4ULL) {
            continue; /* degenerate single-tick case: fall back to alternating rows */
        }
        remove(trace_path_cfg);
        rename(tmp, trace_path_cfg);
        break;
    }

    trace_file = fopen(trace_path_cfg, "ab");
    trace_bytes_written = kept_bytes;
}

static void trace_row(const char *event, struct flow *f) {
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
    double span_ms = s ? (double)s->prob_span_ms : 0.0;
    double prob_pk = s ? (double)s->prob_last_pk : 0.0;
    uint32_t rtt_jitter = s ? s->rtt_jitter : 0;
    uint32_t sacked = s ? s->sacked_bytes : 0;
    uint32_t sent_cnt = s ? s->packet_count : 0;
    uint32_t rtx_cnt = s ? s->rtx_cnt : f->last_rtx_cnt;
    unsigned timeouts = s ? (unsigned)s->timeout_count : 0U;
    if (trace_skip_idle && !strcmp(event, "sample") &&
        flight == 0U &&
        f->from_tcp == f->last_trace_from &&
        f->to_tcp == f->last_trace_to &&
        sent_cnt == f->last_trace_sent &&
        rtx_cnt == f->last_trace_rtx) {
        return;
    }
    f->last_trace_from = f->from_tcp;
    f->last_trace_to = f->to_tcp;
    f->last_trace_sent = sent_cnt;
    f->last_trace_rtx = rtx_cnt;

    char line[512];
    int n = snprintf(line, sizeof(line),
            "%u,%s,%d,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%.2f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
            ",%.2f,%.4f,%u,%u,%u,%u,%u\n",
            sscp_now_time(), event, f->id, relay_cc_names[cc_mode],
            srtt, rtt_base, rtt_sample, rto, cwnd, flight, ssthresh,
            cong_q, cc_phase,
            cc_mode == RELAY_CC_PROB ? 1 : f->prob_active,
            f->mode_switches, f->recent_ppm, f->live_ppm,
            f->from_tcp, f->to_tcp, tx_bytes, rx_bytes,
            span_ms, prob_pk, rtt_jitter, sacked, sent_cnt, rtx_cnt, timeouts);
    if (n <= 0) return;
    size_t len = (size_t)n >= sizeof(line) ? (sizeof(line) - 1U) : (size_t)n;
    if (trace_max_bytes > 0ULL && trace_bytes_written + len > trace_max_bytes && trace_path_cfg) {
        trace_compact();
        if (!trace_file) return;
    }
    fwrite(line, 1, len, trace_file);
    trace_bytes_written += len;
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
        sscp_prob_configure(stream, prob_span_ms, adm_q16);
        stream->cc_phase = SSCP_CC_PHASE_INC;
        stream->cong_q_ema = 0;
        stream->ssthresh = 0;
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

static void assess_evidence_cubic(struct flow *f, struct sscp_stream *stream, uint32_t acked) {
    uint32_t now = sscp_now_time();
    uint32_t segs, gap;

    if (!f->block_tick) f->block_tick = now;
    if (stream->rtt_sample) {
        double r = (double)stream->rtt_sample / SSCP_TICK_SCALE;
        f->raw_srtt = f->raw_srtt > 0.0 ? (0.875 * f->raw_srtt + 0.125 * r) : r;
    }
    f->block_acked_bytes += acked;
    segs = f->block_acked_bytes / (uint32_t)MSS;
    f->block_acked_bytes %= (uint32_t)MSS;
    f->block_segments += segs;

    /* Signal 1: Scale-invariant standing queue delay + EWMA backlog (immune to 5G jitter at high BDP). */
    double base_ms = stream->rtt_base ? ((double)stream->rtt_base / SSCP_TICK_SCALE) : 0.0;
    double jitter_ms = (double)(stream->rtt_jitter << 1) / SSCP_TICK_SCALE;
    double srtt_ms = f->raw_srtt > 0.0 ? f->raw_srtt : ((double)stream->srtt / SSCP_TICK_SCALE);
    double standing_q_ms = (base_ms > 0.0 && srtt_ms > base_ms + jitter_ms)
        ? (srtt_ms - base_ms - jitter_ms) : 0.0;
    double q_thresh_ms = fmax(2.0, 0.12 * base_ms);
    double inst_bl = observed_backlog_packets(stream);
    if (inst_bl > f->max_backlog_packets) f->max_backlog_packets = inst_bl;
    f->backlog_ewma = f->block_acks ? (0.875 * f->backlog_ewma + 0.125 * inst_bl) : inst_bl;
    int srtt_high = (base_ms > 0.0 && standing_q_ms >= q_thresh_ms);
    int ack_queued = srtt_high && (inst_bl >= 3.0);
    ++f->block_acks;
    if (ack_queued) ++f->block_queued_acks;

    /* Signal 2: Loss-queue coincidence (separate FIFO tail-drop from unloaded random loss). */
    gap = stream->rtx_cnt - f->prev_rtx_cnt;
    f->prev_rtx_cnt = stream->rtx_cnt;
    f->block_gaps += gap;
    if (gap > 0) {
        if (f->backlog_ewma >= 3.0 || inst_bl >= 3.0 || srtt_high)
            f->block_queued_gaps += gap;
        else
            f->block_unloaded_gaps += gap;
    }
    if (f->prob_active && (segs > 0 || gap > 0)) {
        uint32_t tx_segs = segs + gap;
        double win_segs = fmax(64.0, 2.0 * (double)stream->cwnd / MSS);
        double alpha = fmin(1.0, (double)tx_segs / win_segs);
        double step_ppm = ((double)gap * 1000000.0) / (double)tx_segs;
        f->live_ppm = (1.0 - alpha) * f->live_ppm + alpha * step_ppm;
    }

    uint32_t block_tx_now = f->block_segments + f->block_gaps;
    int block_ready = f->prob_active
        ? ((now - f->block_tick >= 1500U * SSCP_TICK_SCALE && block_tx_now >= 16) ||
           block_tx_now >= 64)
        : ((now - f->block_tick >= 600U * SSCP_TICK_SCALE && block_tx_now >= 8) ||
           block_tx_now >= 32);
    double queued_frac = f->block_acks ? ((double)f->block_queued_acks / (double)f->block_acks) : 0.0;
    uint32_t unloaded_ppm = 0U;

    if (block_ready) {
        uint32_t block_tx = block_tx_now;
        f->prev_ppm = f->recent_ppm;
        f->recent_ppm = block_tx
            ? (uint32_t)((uint64_t)f->block_gaps * 1000000U / block_tx) : 0U;
        unloaded_ppm = block_tx
            ? (uint32_t)((uint64_t)f->block_unloaded_gaps * 1000000U / block_tx) : 0U;
        int enough = block_tx >= (f->prob_active ? 16U : 8U);
        int sustained_queue = (f->backlog_ewma >= 3.5) || (queued_frac >= 0.40) || !queue_allows_prob(stream);
        int severe_queue = !queue_allows_prob(stream) &&
            ((f->prob_active ? f->live_ppm : (double)f->recent_ppm) <= (double)GATED_ENTER_PPM);
        int loss_is_congestive = (f->block_queued_gaps > f->block_unloaded_gaps);

        if (enough && !sustained_queue && !loss_is_congestive && unloaded_ppm >= GATED_FAST_ENTER_PPM) {
            /* Fast-path: overwhelming non-congestive loss (>= 3.0%), promote in 1 block (~0.6s). */
            f->qualifying_blocks = 2;
            f->low_loss_blocks = 0;
            f->low_loss_since_ms = 0;
            f->high_evidence = 1;
        } else if (enough && !sustained_queue && !loss_is_congestive && unloaded_ppm >= GATED_ENTER_PPM) {
            ++f->qualifying_blocks;
            f->low_loss_blocks = 0;
            f->low_loss_since_ms = 0;
            if (f->qualifying_blocks >= 2) f->high_evidence = 1;
        } else {
            f->qualifying_blocks = 0;
            if (enough && f->recent_ppm <= GATED_EXIT_PPM) {
                ++f->low_loss_blocks;
                if (!f->low_loss_since_ms) f->low_loss_since_ms = now ? now : 1U;
            } else {
                f->low_loss_blocks = 0;
                f->low_loss_since_ms = 0;
            }
            /* Hysteresis demotion guard: require >= max(4000ms, 8*RTT) of sustained low loss
             * so evening-peak quiet intervals never flap back to CUBIC prematurely. */
            uint32_t demote_ms = 4000U * SSCP_TICK_SCALE;
            if (stream->rtt_base && (stream->rtt_base << 3) > demote_ms)
                demote_ms = stream->rtt_base << 3;
            int sustained_low_loss = (f->low_loss_blocks >= 3 && f->low_loss_since_ms &&
                                      (now - f->low_loss_since_ms) >= demote_ms);
            if (!enough || sustained_low_loss || severe_queue ||
                (!f->prob_active && (sustained_queue || loss_is_congestive)))
                f->high_evidence = 0;
        }

        f->block_tick = now;
        f->block_segments = 0;
        f->block_gaps = 0;
        f->block_acks = 0;
        f->block_queued_acks = 0;
        f->block_unloaded_gaps = 0;
        f->block_queued_gaps = 0;
        f->max_backlog_packets = 0;
    }

    int clean_queue_kick = !queue_allows_prob(stream) &&
        ((f->prob_active ? f->live_ppm : (double)f->recent_ppm) <= (double)GATED_ENTER_PPM);
    if (clean_queue_kick) {
        if (f->prob_active)
            f->queue_kick_until_ms = now + 5000U * SSCP_TICK_SCALE;
        f->high_evidence = 0;
        f->qualifying_blocks = 0;
    }
    int in_cooldown = f->queue_kick_until_ms && SEQ_LT(now, f->queue_kick_until_ms);
    if (in_cooldown) {
        f->high_evidence = 0;
        f->qualifying_blocks = 0;
    }
    int next_mode = f->high_evidence && !clean_queue_kick && !in_cooldown;
    if (next_mode == f->prob_active) return;

    f->prob_active = next_mode;
    ++f->mode_switches;
    stream->cc_id = f->prob_active ? SSCP_CC_PROB : SSCP_CC_CUBIC;
    if (f->prob_active) {
        uint32_t adm = f->recent_ppm > f->prev_ppm ? f->recent_ppm : f->prev_ppm;
        if (adm > 800000U) adm = 800000U;
        f->admission_ppm = adm ? adm : GATED_ENTER_PPM;
        f->live_ppm = (double)f->admission_ppm;
        uint32_t adm_q16 = (uint32_t)(((uint64_t)f->admission_ppm * 65536ULL) / 1000000ULL);
        if (adm_q16 < prob_loss_q16 / 2U) adm_q16 = prob_loss_q16 / 2U;
        if (adm_q16 > 52428U) adm_q16 = 52428U; /* cap 80% */
        sscp_prob_configure(stream, prob_span_ms, adm_q16);
        stream->cc_phase = SSCP_CC_PHASE_INC;
        stream->cong_q_ema = 0;
        stream->fr_active = 0;
        stream->ssthresh = 0;
    } else {
        /* Smooth handoff back to RFC 9438 CUBIC from current cwnd (zero stale-epoch jump). */
        stream->cubic_epoch_start = 0;
        stream->cubic_w_max = stream->cwnd;
        stream->cubic_origin = stream->cwnd;
        stream->cubic_k = 0;
        stream->cubic_tcp_cwnd = stream->cwnd;
        stream->cubic_ack_cnt = 0;
        stream->ssthresh = stream->cwnd;
    }
    char sbuf[256];
    snprintf(sbuf, sizeof(sbuf),
             "{\"event\":\"cc_switch\",\"flow\":%d,\"to\":\"%s\",\"recent_ppm\":%u"
             ",\"unloaded_ppm\":%u,\"backlog_ewma\":%.2f,\"queued_frac\":%.2f,\"cwnd_kb\":%u}",
             f->id, f->prob_active ? "prob" : "cubic",
             f->recent_ppm, unloaded_ppm, f->backlog_ewma, queued_frac,
             (unsigned)(stream->cwnd / 1024U));
    diag_write_line(sbuf);
    if (trace_file) {
        trace_row("switch", f);
        fflush(trace_file);
    }
}

static void gated_cubic_on_sender_ack(struct sscp_stream *stream, uint32_t acked) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (!f) {
        sscp_cubic_on_ack(stream, acked);
        return;
    }
    unsigned phase_before = stream->cc_phase;
    int active_before = f->prob_active;
    assess_evidence_cubic(f, stream, acked);
    if (f->prob_active)
        sscp_prob_on_ack(stream, acked);
    else
        f->native_ack(stream, acked);
    if (active_before && f->prob_active && phase_before != stream->cc_phase)
        ++f->phase_switches;
}

static void gated_cubic_on_loss(struct sscp_stream *stream) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (f && f->prob_active)
        sscp_prob_on_loss(stream);
    else
        sscp_cubic_on_loss(stream);
}

static void gated_cubic_on_timeout(struct sscp_stream *stream) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (f && f->prob_active)
        sscp_prob_on_timeout(stream);
    else
        sscp_cubic_on_timeout(stream);
}

static uint64_t gated_cubic_pacing_work(struct sscp_stream *stream, uint32_t frag_len) {
    struct flow *f = flow_for_fd(stream->src_fd);
    if (f && f->prob_active)
        return sscp_prob_pacing_work(stream, frag_len);
    return sscp_cubic_pacing_work(stream, frag_len);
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
        int placed = 0;
        for (int i = 0; i < DUP_QUEUE_CAP; ++i) {
            if (dup_queue[i].active) continue;
            dup_queue[i].active = 1;
            dup_queue[i].due_ms = now + (uint32_t)copy * dup_step_ms;
            dup_queue[i].peer = *peer;
            dup_queue[i].len = total;
            memcpy(dup_queue[i].wire, wire, (size_t)total);
            placed = 1;
            break;
        }
        if (!placed) ++dup_queue_drops;
    }
}
static void flush_dup_queue(void) {
    if (dup_copies <= 1) return;
    uint32_t now = sscp_now_time();
    for (int i = 0; i < DUP_QUEUE_CAP; ++i) {
        if (!dup_queue[i].active || SEQ_GT(dup_queue[i].due_ms, now)) continue;
        int n = sendto(udp, (const char *)dup_queue[i].wire, dup_queue[i].len, 0,
                       (struct sockaddr *)&dup_queue[i].peer, sizeof(dup_queue[i].peer));
        if (n > 0) { tx_bytes += n; ++tx_packets; ++dup_tx_packets; }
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
        if (server) sscp_set_peer(id, (uint32_t)peer.sin_addr.s_addr);
        enum sscp_cc_id base_cc = SSCP_CC_AIMD;
        if (cc_mode == RELAY_CC_PROB) base_cc = SSCP_CC_PROB;
        else if (cc_mode == RELAY_CC_CUBIC || cc_mode == RELAY_CC_CUBIC_LOSS10 ||
                 cc_mode == RELAY_CC_PROB_GATED_CUBIC) base_cc = SSCP_CC_CUBIC;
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
            f->stream->cc_on_rtt      = sscp_prob_on_rtt;
            f->stream->cc_on_loss     = gated_on_loss;
            f->stream->cc_on_timeout  = gated_on_timeout;
            f->stream->cc_pacing_work = gated_pacing_work;
        } else if (cc_mode == RELAY_CC_PROB_GATED_CUBIC) {
            if (!ct_calibration.prob_beta_q16)
                sscp_prob_configure(&ct_calibration, prob_span_ms, prob_loss_q16);
            f->native_ack = f->stream->cc_on_ack;
            f->stream->cc_on_ack      = gated_cubic_on_sender_ack;
            f->stream->cc_on_rtt      = sscp_prob_on_rtt;
            f->stream->cc_on_loss     = gated_cubic_on_loss;
            f->stream->cc_on_timeout  = gated_cubic_on_timeout;
            f->stream->cc_pacing_work = gated_cubic_pacing_work;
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
    int conn_rc;
    if (cached_cookie) {
        size_t max_early = (MSS > 6U) ? (MSS - 6U) : 0U;
        int n = max_early ? recv(s, (char *)f->outgoing + 2, (int)max_early, 0) : -1;
        if (n > 0) {
            f->outgoing[0] = (unsigned char)((unsigned)n >> 8);
            f->outgoing[1] = (unsigned char)n;
            f->from_tcp += (uint64_t)n;
            app_read += (uint64_t)n;
            conn_rc = sscp_connect(f->id, cached_cookie, f->outgoing, (size_t)n + 2U);
        } else {
            conn_rc = sscp_connect(f->id, cached_cookie, NULL, 0U);
        }
    } else {
        conn_rc = sscp_connect(f->id, 0U, NULL, 0U);
    }
    if (conn_rc) start_close(f);
}
static uint16_t socket_local_port(socket_t s) {
    struct sockaddr_in sa = {0};
    socklen_t slen = sizeof(sa);
    if (getsockname(s, (struct sockaddr *)&sa, &slen) == 0)
        return ntohs(sa.sin_port);
    return 0;
}

static int send_probe_frame(socket_t s, const struct sockaddr_in *dst,
                            const uint8_t payload[OBFS_PROBE_LEN]) {
    unsigned char wire[OBFS_PROBE_LEN + OBFS_MAX_OVERHEAD + PSK_TAG_LEN];
    int total = 0;
    if (obfs_mode != OBFS_NONE) {
        total = obfs_wrap(&probe_obfs, payload, OBFS_PROBE_LEN, wire, sizeof(wire));
        if (total < 0) return -1;
    } else if (psk_enabled) {
        memcpy(wire, psk_tag, PSK_TAG_LEN);
        memcpy(wire + PSK_TAG_LEN, payload, OBFS_PROBE_LEN);
        total = PSK_TAG_LEN + OBFS_PROBE_LEN;
    } else {
        memcpy(wire, payload, OBFS_PROBE_LEN);
        total = OBFS_PROBE_LEN;
    }
    int n = sendto(s, (const char *)wire, total, 0,
                   (const struct sockaddr *)dst, sizeof(*dst));
    return n == total ? 0 : -1;
}

static int unwrap_probe_frame(const unsigned char *pkt, int n, uint8_t out[OBFS_PROBE_LEN]) {
    unsigned char plain[MTU + OBFS_MAX_OVERHEAD + 1];
    const unsigned char *payload = pkt;
    int plen = n;
    if (obfs_mode != OBFS_NONE) {
        plen = obfs_unwrap(&probe_obfs, pkt, (size_t)n, plain, sizeof(plain));
        if (plen < OBFS_PROBE_LEN) return -1;
        payload = plain;
    } else if (psk_enabled) {
        if (n < PSK_TAG_LEN + OBFS_PROBE_LEN || memcmp(pkt, psk_tag, PSK_TAG_LEN) != 0)
            return -1;
        payload = pkt + PSK_TAG_LEN;
        plen = n - PSK_TAG_LEN;
    }
    if (!obfs_is_probe_payload(payload, (size_t)plen)) return -1;
    memcpy(out, payload, OBFS_PROBE_LEN);
    return 0;
}

static void handle_server_probe(const struct sockaddr_in *peer, const unsigned char *payload) {
    if (!server || payload[8] != 1) return; /* Only respond to PING (kind=1). */
    uint8_t rsp[OBFS_PROBE_LEN];
    memcpy(rsp, payload, OBFS_PROBE_LEN);
    rsp[8] = 2; /* PONG */
    uint16_t pub_port = ntohs(peer->sin_port);
    rsp[20] = (uint8_t)(pub_port >> 8);
    rsp[21] = (uint8_t)(pub_port & 0xffU);
    rsp[22] = 0; rsp[23] = 0;
    ++probe_rx_packets;
    send_probe_frame(udp, peer, rsp);
}

static int run_port_lottery(int n_cand, int n_probes, socket_t *out_sock,
                            uint16_t *out_local_port, uint16_t *out_pub_port,
                            double *out_loss_pct, double *out_min_rtt_ms, int *out_all_slow) {
    if (n_cand < 1) n_cand = 1;
    if (n_cand > LOTTERY_MAX_CAND) n_cand = LOTTERY_MAX_CAND;
    if (n_probes < 5) n_probes = 5;
    if (n_probes > LOTTERY_MAX_PROBES) n_probes = LOTTERY_MAX_PROBES;

    socket_t socks[LOTTERY_MAX_CAND];
    uint16_t lports[LOTTERY_MAX_CAND];
    uint16_t pports[LOTTERY_MAX_CAND];
    int rx_cnt[LOTTERY_MAX_CAND];
    double min_rtt[LOTTERY_MAX_CAND];
    uint64_t seen_mask[LOTTERY_MAX_CAND];
    int opened = 0;

    for (int i = 0; i < n_cand; ++i) {
        socks[i] = open_socket(SOCK_DGRAM);
        lports[i] = 0; pports[i] = 0; rx_cnt[i] = 0;
        min_rtt[i] = 1e9; seen_mask[i] = 0ULL;
        if (socks[i] == BAD_SOCKET) continue;
        int buf_sz = UDP_BUF_BYTES;
        setsockopt(socks[i], SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));
        setsockopt(socks[i], SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
        struct sockaddr_in bind_sa = {0};
        bind_sa.sin_family = AF_INET;
        bind_sa.sin_addr.s_addr = bind_ip_set ? bind_ip_addr.s_addr : htonl(INADDR_ANY);
        bind_sa.sin_port = 0;
        if (bind(socks[i], (struct sockaddr *)&bind_sa, sizeof(bind_sa)) != 0) {
            close_socket(socks[i]);
            socks[i] = BAD_SOCKET;
            continue;
        }
        lports[i] = socket_local_port(socks[i]);
        ++opened;
    }
    if (opened == 0) return -1;

    uint64_t t_start = relay_now_us();
    uint64_t end_send = t_start + (uint64_t)n_probes * (uint64_t)LOTTERY_PROBE_INTERVAL_MS * 1000ULL;
    uint64_t t_end = end_send + (uint64_t)LOTTERY_TAIL_DRAIN_MS * 1000ULL;
    int next_round = 0;
    uint64_t next_tx_us = t_start;

    for (;;) {
        uint64_t now_u = relay_now_us();
        if (next_round < n_probes && now_u >= next_tx_us) {
            for (int c = 0; c < n_cand; ++c) {
                if (socks[c] == BAD_SOCKET) continue;
                uint8_t req[OBFS_PROBE_LEN] = {0};
                req[4] = 'S'; req[5] = 'P'; req[6] = 'L'; req[7] = 'T';
                req[8] = 1; /* PING */
                req[9] = (uint8_t)c;
                req[10] = (uint8_t)((next_round >> 8) & 0xff);
                req[11] = (uint8_t)(next_round & 0xff);
                uint64_t tx_ts = relay_now_us();
                for (int b = 0; b < 8; ++b)
                    req[12 + b] = (uint8_t)((tx_ts >> (56 - b * 8)) & 0xffU);
                send_probe_frame(socks[c], &target, req);
            }
            ++next_round;
            next_tx_us = t_start + (uint64_t)next_round * (uint64_t)LOTTERY_PROBE_INTERVAL_MS * 1000ULL;
        }
        now_u = relay_now_us();
        if (now_u >= t_end) break;

        uint64_t wake_u = (next_round < n_probes && next_tx_us < t_end) ? next_tx_us : t_end;
        uint64_t wait_u = (wake_u > now_u) ? (wake_u - now_u) : 0ULL;
        if (wait_u > 10000ULL) wait_u = 10000ULL;

        fd_set rset;
        FD_ZERO(&rset);
        socket_t maxfd = 0;
        for (int c = 0; c < n_cand; ++c) {
            if (socks[c] == BAD_SOCKET) continue;
            FD_SET(socks[c], &rset);
            if (socks[c] > maxfd) maxfd = socks[c];
        }
        struct timeval tv;
        tv.tv_sec = (long)(wait_u / 1000000ULL);
        tv.tv_usec = (long)(wait_u % 1000000ULL);
        int rv = select((int)maxfd + 1, &rset, NULL, NULL, &tv);
        if (rv <= 0) continue;

        uint64_t rx_ts = relay_now_us();
        unsigned char pkt[MTU + OBFS_MAX_OVERHEAD + 1];
        for (int c = 0; c < n_cand; ++c) {
            if (socks[c] == BAD_SOCKET || !FD_ISSET(socks[c], &rset)) continue;
            for (;;) {
                struct sockaddr_in from = {0};
                socklen_t flen = sizeof(from);
                int rn = recvfrom(socks[c], (char *)pkt, sizeof(pkt), 0,
                                  (struct sockaddr *)&from, &flen);
                if (rn <= 0) break;
                uint8_t rsp[OBFS_PROBE_LEN];
                if (unwrap_probe_frame(pkt, rn, rsp) != 0) continue;
                if (rsp[8] != 2 || rsp[9] != (uint8_t)c) continue;
                unsigned seq = ((unsigned)rsp[10] << 8) | (unsigned)rsp[11];
                if (seq >= (unsigned)n_probes) continue;
                if (seen_mask[c] & (UINT64_C(1) << seq)) continue;
                seen_mask[c] |= (UINT64_C(1) << seq);
                uint64_t tx_ts = 0;
                for (int b = 0; b < 8; ++b) tx_ts = (tx_ts << 8) | (uint64_t)rsp[12 + b];
                double rtt_ms = (rx_ts >= tx_ts) ? ((double)(rx_ts - tx_ts) / 1000.0) : 0.0;
                if (rtt_ms < min_rtt[c]) min_rtt[c] = rtt_ms;
                pports[c] = (uint16_t)(((uint16_t)rsp[20] << 8) | (uint16_t)rsp[21]);
                ++rx_cnt[c];
            }
        }
    }

    int best = -1;
    double best_score = 1e18;
    int fast_cnt = 0;
    for (int c = 0; c < n_cand; ++c) {
        if (socks[c] == BAD_SOCKET) continue;
        double loss = 100.0 * (double)(n_probes - rx_cnt[c]) / (double)n_probes;
        if (rx_cnt[c] > 0 && loss < 15.0) ++fast_cnt;
        double score = (rx_cnt[c] > 0) ? (loss * 4.0 + min_rtt[c]) : 1e12;
        if (best < 0 || score < best_score) {
            best = c;
            best_score = score;
        }
    }
    if (best < 0) return -1;

    double best_loss = 100.0 * (double)(n_probes - rx_cnt[best]) / (double)n_probes;
    double best_rtt = rx_cnt[best] > 0 ? min_rtt[best] : 0.0;
    int all_slow = (rx_cnt[best] == 0 || best_loss >= 15.0) ? 1 : 0;
    uint64_t elapsed_ms = (relay_now_us() - t_start) / 1000ULL;
    ++lottery_runs;

    /* Emit compact structured telemetry event for all candidates. */
    char jbuf[2048];
    int pos = snprintf(jbuf, sizeof(jbuf),
                       "{\"event\":\"lottery\",\"run\":%d,\"candidates\":%d,\"probes\":%d"
                       ",\"winner_idx\":%d,\"local_port\":%u,\"pub_port\":%u"
                       ",\"loss_pct\":%.1f,\"min_rtt_ms\":%.1f,\"fast_ports\":%d"
                       ",\"all_slow\":%s,\"elapsed_ms\":%" PRIu64 ",\"ports\":[",
                       lottery_runs, opened, n_probes, best,
                       (unsigned)lports[best], (unsigned)pports[best],
                       best_loss, best_rtt, fast_cnt,
                       all_slow ? "true" : "false", elapsed_ms);
    for (int c = 0; c < n_cand && pos < (int)sizeof(jbuf) - 80; ++c) {
        if (socks[c] == BAD_SOCKET) continue;
        double loss = 100.0 * (double)(n_probes - rx_cnt[c]) / (double)n_probes;
        double mr = rx_cnt[c] > 0 ? min_rtt[c] : 0.0;
        pos += snprintf(jbuf + pos, sizeof(jbuf) - (size_t)pos,
                        "%s{\"lp\":%u,\"pp\":%u,\"loss\":%.1f,\"rtt\":%.1f}",
                        (c == 0 ? "" : ","), (unsigned)lports[c], (unsigned)pports[c], loss, mr);
    }
    snprintf(jbuf + pos, sizeof(jbuf) - (size_t)pos, "]}");
    emit_json_line(jbuf);

    for (int c = 0; c < n_cand; ++c) {
        if (c != best && socks[c] != BAD_SOCKET) close_socket(socks[c]);
    }
    *out_sock = socks[best];
    *out_local_port = lports[best];
    *out_pub_port = pports[best];
    *out_loss_pct = best_loss;
    *out_min_rtt_ms = best_rtt;
    *out_all_slow = all_slow;
    return 0;
}

static void collect_lane_health(uint64_t *rtx_out, double *min_ms_out, double *srtt_ms_out) {
    uint64_t rtx_total = rtx_closed_total;
    uint32_t min_base = 0, srtt_sum = 0, srtt_cnt = 0;
    for (int i = 0; i < MAX_FLOWS; ++i) {
        if (!flows[i].id) continue;
        const struct sscp_stream *s =
            hashmap_get(&sscp_stream_map, (void *)(uintptr_t)flows[i].id);
        if (!s) {
            rtx_total += (uint64_t)flows[i].last_rtx_cnt;
            continue;
        }
        flows[i].last_rtx_cnt = s->rtx_cnt;
        rtx_total += (uint64_t)s->rtx_cnt;
        if (s->rtt_base && (!min_base || s->rtt_base < min_base)) min_base = s->rtt_base;
        if (s->srtt) { srtt_sum += s->srtt; ++srtt_cnt; }
    }
    *rtx_out = rtx_total;
    *min_ms_out = min_base ? ((double)min_base / (double)SSCP_TICK_SCALE) : 0.0;
    *srtt_ms_out = srtt_cnt ? (((double)srtt_sum / (double)srtt_cnt) / (double)SSCP_TICK_SCALE) : 0.0;
}

static int rebind_client_udp_socket(const char *reason, uint64_t tx_unanswered,
                                    uint32_t silent_ms, int require_better) {
    socket_t nsock = BAD_SOCKET;
    uint16_t old_lp = active_local_port, nlp = 0, npp = 0;
    double nloss = 100.0, nrtt = 0.0;
    int nall_slow = 0;
    uint32_t now = sscp_now_time();
    if (lottery_cand_count > 0) {
        if (run_port_lottery(lottery_cand_count, lottery_probes_per_cand, &nsock,
                             &nlp, &npp, &nloss, &nrtt, &nall_slow) != 0)
            return -1;
        now = sscp_now_time();
        if (require_better) {
            int better = (!nall_slow) ||
                         (nloss + 5.0 < lottery_best_loss_pct) ||
                         (nloss <= lottery_best_loss_pct + 2.0 && nrtt > 0.0 &&
                          (lottery_best_rtt_ms <= 0.0 || nrtt + 15.0 < lottery_best_rtt_ms));
            if (!better) {
                close_socket(nsock);
                lane_bad_streak = 0;
                lane_escape_cooldown_until_ms = now + 30000U;
                return 1;
            }
        }
        lottery_best_loss_pct = nloss;
        lottery_best_rtt_ms = nrtt;
        if (nall_slow) {
            lottery_retry_pending = 1;
            lottery_retry_due_ms = now + lottery_backoff_sec * 1000U;
        } else {
            lottery_retry_pending = 0;
            lottery_backoff_retries = 0;
        }
    } else {
        nsock = open_socket(SOCK_DGRAM);
        if (nsock == BAD_SOCKET) return -1;
        int buf_sz = UDP_BUF_BYTES;
        setsockopt(nsock, SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));
        setsockopt(nsock, SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
        struct sockaddr_in ephemeral = {0};
        ephemeral.sin_family = AF_INET;
        ephemeral.sin_addr.s_addr = bind_ip_set ? bind_ip_addr.s_addr : htonl(INADDR_ANY);
        if (bind(nsock, (struct sockaddr *)&ephemeral, sizeof(ephemeral)) != 0) {
            close_socket(nsock);
            return -1;
        }
        nlp = socket_local_port(nsock);
    }
    if (udp != BAD_SOCKET) close_socket(udp);
    udp = nsock;
    active_local_port = nlp;
    active_pub_port = npp;
    memset(dup_queue, 0, sizeof(dup_queue));
    watchdog_tx_start_ms = 0U;
    watchdog_tx_at_last_rx = tx_packets;
    watchdog_cooldown_until_ms = now + watchdog_cooldown_sec * 1000U;
    uint64_t rtx_now = 0; double m_rtt = 0.0, s_rtt = 0.0;
    collect_lane_health(&rtx_now, &m_rtt, &s_rtt);
    lane_check_ms = now;
    lane_prev_tx = tx_packets;
    lane_prev_rtx = rtx_now;
    lane_bad_streak = 0;
    lane_escape_cooldown_until_ms = now + 30000U;
    ++watchdog_rebinds;
    char ebuf[320];
    snprintf(ebuf, sizeof(ebuf),
             "{\"event\":\"udp_rebind\",\"reason\":\"%s\",\"rebind\":%u"
             ",\"old_local_port\":%u,\"new_local_port\":%u,\"pub_port\":%u"
             ",\"tx_unanswered\":%" PRIu64 ",\"silent_ms\":%u,\"loss_pct\":%.1f,\"rtt_ms\":%.1f}",
             reason, watchdog_rebinds, (unsigned)old_lp, (unsigned)nlp,
             (unsigned)npp, tx_unanswered, silent_ms, nloss, nrtt);
    emit_json_line(ebuf);
    return 0;
}

static void receive_datagrams(void) {
    unsigned char packet[MTU + OBFS_MAX_OVERHEAD + 1];
    unsigned char plain[MTU + OBFS_MAX_OVERHEAD + 1];
    for (int count = 0; count < 256; ++count) {
        struct sockaddr_in peer = {0};
        socklen_t size = sizeof(peer);
        int n = recvfrom(udp, (char *)packet, sizeof(packet), 0, (struct sockaddr *)&peer, &size);
        if (n < 0) return;
        rx_bytes += n; ++rx_packets;
        unsigned char *payload = packet;
        int plen = n;
        if (obfs_mode != OBFS_NONE) {
            int dlen = obfs_unwrap(&obfs, packet, (size_t)n, plain, sizeof(plain));
            if (dlen < 0) {
                if (dlen == OBFS_ERR_REPLAY_DUP) ++rx_dropped_replay;
                else if (dlen == OBFS_ERR_REPLAY_LATE) ++rx_dropped_late;
                else ++rx_dropped_auth;
                continue;
            }
            if (obfs_is_probe_payload(plain, (size_t)dlen)) {
                handle_server_probe(&peer, plain);
                continue;
            }
            if (dlen < (int)sizeof(struct sscp_hdr) || dlen > MTU) {
                ++rx_dropped_auth;
                continue;
            }
            payload = plain;
            plen = dlen;
        } else if (psk_enabled) {
            if (n < PSK_TAG_LEN || memcmp(packet, psk_tag, PSK_TAG_LEN) != 0) {
                ++rx_dropped_auth;
                continue;
            }
            payload = packet + PSK_TAG_LEN;
            plen = n - PSK_TAG_LEN;
            if (obfs_is_probe_payload(payload, (size_t)plen)) {
                handle_server_probe(&peer, payload);
                continue;
            }
            if (plen < (int)sizeof(struct sscp_hdr) || plen > MTU) {
                ++rx_dropped_auth;
                continue;
            }
        } else {
            if (obfs_is_probe_payload(packet, (size_t)n)) {
                handle_server_probe(&peer, packet);
                continue;
            }
            if (n < (int)sizeof(struct sscp_hdr) || n > MTU) {
                continue;
            }
        }
        struct sscp_hdr hdr;
        memcpy(&hdr, payload, sizeof(hdr));
        if (!hdr.fd || hdr.fd > INT_MAX) continue;
        if (!server) {
            watchdog_tx_start_ms = 0U;
            watchdog_tx_at_last_rx = tx_packets;
        }
        struct flow *f = flow_for_fd(hdr.fd);
        if (!f && server && hdr.flags == SSCP_FLAG_CONNECT
            && plen >= (int)(sizeof(hdr) + sizeof(uint32_t))
            && ntohs(hdr.len) == (uint16_t)(plen - (int)sizeof(hdr))
            && !in_checksum(payload, (size_t)plen))
            f = new_flow((int)hdr.fd, peer);
        if (!f) continue;
        if (f->peer.sin_addr.s_addr != peer.sin_addr.s_addr || f->peer.sin_port != peer.sin_port) {
            if (server && obfs_mode != OBFS_NONE && !in_checksum(payload, (size_t)plen)) {
                f->peer = peer;
            } else {
                continue;
            }
        }
        sscp_input(NULL, payload, (size_t)plen);
        if ((cc_mode == RELAY_CC_PROB_GATED || cc_mode == RELAY_CC_PROB_GATED_CUBIC) &&
            (hdr.flags & SSCP_FLAG_ACK)) {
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
    for (int i = 0; i < 16; ++i) {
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
    uint32_t prev_loop_ms = last;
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
        {
            uint32_t loop_now = sscp_now_time();
            uint32_t loop_gap = loop_now - prev_loop_ms;
            prev_loop_ms = loop_now;
            if (!server && loop_gap >= 10000U) {
                /*
                 * OS sleep/suspend jump detected (>= 10 s on a 1 ms select loop).
                 * Pre-sleep flows have already expired on the server and would
                 * otherwise flood retransmits, poison SRTT, and trigger a
                 * lane_degraded/rx_blackout rebind storm. Reclaim them cleanly
                 * and rebind once.
                 */
                int purged = 0;
                for (int i = 0; i < MAX_FLOWS; ++i) {
                    struct flow *f = &flows[i];
                    if (!f->id) continue;
                    struct sscp_stream *cs =
                        hashmap_get(&sscp_stream_map, (void *)(uintptr_t)f->id);
                    rtx_closed_total += (uint64_t)(cs ? cs->rtx_cnt : f->last_rtx_cnt);
                    mode_switches_closed_total += (uint64_t)f->mode_switches;
                    if (cs) sscp_stream_free(cs);
                    if (f->tcp != BAD_SOCKET) { close_socket(f->tcp); f->tcp = BAD_SOCKET; }
                    ++flows_closed_total;
                    f->id = 0;
                    f->stream = NULL;
                    ++purged;
                }
                memset(dup_queue, 0, sizeof(dup_queue));
                {
                    char wbuf[192];
                    snprintf(wbuf, sizeof(wbuf),
                             "{\"event\":\"sleep_wake\",\"gap_ms\":%u,\"purged_flows\":%d}",
                             loop_gap, purged);
                    emit_json_line(wbuf);
                }
                if (rebind_client_udp_socket("sleep_wake", 0ULL, loop_gap, 0) != 0 &&
                    lottery_cand_count > 0) {
                    /* Wi-Fi may still be re-associating right after wake; retry in 3 s */
                    lottery_retry_pending = 1;
                    lottery_retry_due_ms = sscp_now_time() + 3000U;
                }
                last = sscp_now_time();
                last_trace = last;
                prev_loop_ms = last;
                continue;
            }
        }
        if (!server && FD_ISSET(listener, &reads)) accept_client();
        if (FD_ISSET(udp, &reads)) receive_datagrams();
        flush_dup_queue();
        sscp_timer_process();
        for (int i = 0; i < MAX_FLOWS; ++i) {
            struct flow *f = &flows[i];
            if (!f->id) continue;
            if (sscp_is_closed(f->id)) {
                const struct sscp_stream *cs =
                    hashmap_get(&sscp_stream_map, (void *)(uintptr_t)f->id);
                rtx_closed_total += (uint64_t)(cs ? cs->rtx_cnt : f->last_rtx_cnt);
                mode_switches_closed_total += (uint64_t)f->mode_switches;
                if (trace_file) {
                    trace_row("close", f);
                    fflush(trace_file);
                }
                if (f->tcp != BAD_SOCKET) close_socket(f->tcp);
                ++flows_closed_total;
                char cbuf[256];
                snprintf(cbuf, sizeof(cbuf),
                         "{\"event\":\"closed\",\"flow\":%d,\"tcp_read\":%" PRIu64 ",\"tcp_written\":%" PRIu64 "}",
                         f->id, f->from_tcp, f->to_tcp);
                emit_json_line(cbuf);
                f->id = 0;
                f->stream = NULL;
                stats(0);
                continue;
            }
            if (f->closing || f->stream->state != SSCP_ESTABLISHED) continue;
            if (!server) {
                uint32_t ck = sscp_get_cookie(f->id);
                if (ck) cached_cookie = ck;
            }
            f->last_rtx_cnt = f->stream->rtx_cnt;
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
        if (!server && watchdog_sec > 0U) {
            uint64_t tx_unanswered = tx_packets - watchdog_tx_at_last_rx;
            if (tx_unanswered > 0ULL) {
                if (watchdog_tx_start_ms == 0U) watchdog_tx_start_ms = now ? now : 1U;
                uint32_t silent_ms = (uint32_t)(now - watchdog_tx_start_ms);
                if (tx_unanswered >= 20ULL && silent_ms >= watchdog_sec * 1000U &&
                    !SEQ_GT(watchdog_cooldown_until_ms, now)) {
                    rebind_client_udp_socket("rx_blackout", tx_unanswered, silent_ms, 0);
                }
            }
        }
        if (!server && lottery_cand_count > 0 && lottery_retry_pending &&
            !SEQ_GT(lottery_retry_due_ms, now)) {
            int rc = rebind_client_udp_socket("lottery_upgrade", 0ULL, 0U, 1);
            if (rc != 0 || lottery_retry_pending) {
                ++lottery_backoff_retries;
                uint32_t wait_s = lottery_backoff_sec;
                if (lottery_backoff_retries >= 3 && wait_s < 30U) wait_s = 30U;
                lottery_retry_pending = 1;
                lottery_retry_due_ms = sscp_now_time() + wait_s * 1000U;
            }
        }
        if (!server && lottery_cand_count > 0 && (now - lane_check_ms) >= 5000U) {
            uint64_t rtx_now = 0;
            double min_ms = 0.0, srtt_ms = 0.0;
            collect_lane_health(&rtx_now, &min_ms, &srtt_ms);
            uint64_t dtx = (tx_packets >= lane_prev_tx) ? (tx_packets - lane_prev_tx) : 0ULL;
            uint64_t drtx = (rtx_now >= lane_prev_rtx) ? (rtx_now - lane_prev_rtx) : 0ULL;
            lane_check_ms = now;
            lane_prev_tx = tx_packets;
            lane_prev_rtx = rtx_now;
            if (!SEQ_GT(lane_escape_cooldown_until_ms, now)) {
                int high_loss = (dtx >= 40ULL && drtx >= 10ULL && drtx * 100ULL >= dtx * 18ULL);
                int slow_bucket = (dtx >= 20ULL && min_ms > 0.0 && (srtt_ms - min_ms) >= 100.0 &&
                                   drtx >= 4ULL && drtx * 100ULL >= dtx * 8ULL);
                if (high_loss || slow_bucket) {
                    if (++lane_bad_streak >= 2) {
                        rebind_client_udp_socket("lane_degraded", drtx, 10000U, 1);
                    }
                } else {
                    lane_bad_streak = 0;
                }
            }
        }
        if (trace_file && now - last_trace >= trace_interval_ms) {
            for (int i = 0; i < MAX_FLOWS; ++i) {
                struct flow *f = &flows[i];
                if (f->id && f->stream && f->stream->state == SSCP_ESTABLISHED)
                    trace_row("sample", f);
            }
            last_trace = now;
        }
        if (stats_interval_sec > 0U && now - last >= stats_interval_sec * 1000U) {
            stats(1);
            if (trace_file) fflush(trace_file);
            last = now;
        }
        prev_loop_ms = sscp_now_time();
    }
}
static void usage(void) {
    fprintf(stderr,
            "usage: sscp-relay client|server listen-ip port destination-ip port "
            "[aimd|prob|prob-gated|prob-gated-cubic|cubic|cubic-loss10] [--psk KEY] [--obfs dtls|tls] "
            "[--pad 0..64] [--dup 1..3] [--dup-step 1..500] "
            "[--port-lottery 0..32] [--lottery-probes 5..50] [--lottery-backoff SEC] [--watchdog 0..600] [--bind-ip IP] "
            "[--stats-interval SEC] [--stats-skip-idle] [--diag-log FILE] [--diag-max-kb N] "
            "[--prob-span MS] [--prob-loss Q16] "
            "[--trace FILE] [--trace-interval MS] [--trace-max-kb N] [--trace-skip-idle]\n");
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
        } else if (!strcmp(argv[i], "--dup-step")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 1 || v > 500) { usage(); return 2; }
            dup_step_ms = (uint32_t)v;
        } else if (!strcmp(argv[i], "--port-lottery")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 0 || v > LOTTERY_MAX_CAND) { usage(); return 2; }
            lottery_cand_count = (int)v;
        } else if (!strcmp(argv[i], "--lottery-probes")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 5 || v > LOTTERY_MAX_PROBES) { usage(); return 2; }
            lottery_probes_per_cand = (int)v;
        } else if (!strcmp(argv[i], "--lottery-backoff")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 5 || v > 600) { usage(); return 2; }
            lottery_backoff_sec = (uint32_t)v;
        } else if (!strcmp(argv[i], "--watchdog")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 0 || v > 600) { usage(); return 2; }
            watchdog_sec = (uint32_t)v;
            watchdog_cooldown_sec = (watchdog_sec >= 5U) ? 15U : (watchdog_sec > 0U ? watchdog_sec * 2U : 15U);
        } else if (!strcmp(argv[i], "--bind-ip")) {
            if (i + 1 >= argc || inet_pton(AF_INET, argv[i + 1], &bind_ip_addr) != 1) {
                usage(); return 2;
            }
            ++i;
            bind_ip_set = 1;
        } else if (!strcmp(argv[i], "--stats-interval")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 0 || v > 3600) { usage(); return 2; }
            stats_interval_sec = (uint32_t)v;
        } else if (!strcmp(argv[i], "--stats-skip-idle")) {
            stats_skip_idle = 1;
        } else if (!strcmp(argv[i], "--diag-log")) {
            if (i + 1 >= argc || !argv[i + 1][0]) { usage(); return 2; }
            diag_path = argv[++i];
        } else if (!strcmp(argv[i], "--diag-max-kb")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 16 || v > 102400) { usage(); return 2; }
            diag_max_bytes = (uint64_t)v * 1024ULL;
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
        } else if (!strcmp(argv[i], "--trace-interval")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 50 || v > 60000) { usage(); return 2; }
            trace_interval_ms = (uint32_t)v;
        } else if (!strcmp(argv[i], "--trace-max-kb")) {
            if (i + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long v = strtol(argv[++i], &end, 10);
            if (!*argv[i] || *end || v < 16 || v > 1048576) { usage(); return 2; }
            trace_max_bytes = (uint64_t)v * 1024ULL;
        } else if (!strcmp(argv[i], "--trace-skip-idle")) {
            trace_skip_idle = 1;
        } else if (!cc_seen && argv[i][0] != '-') {
            if (!strcmp(argv[i], "aimd")) cc_mode = RELAY_CC_AIMD;
            else if (!strcmp(argv[i], "prob")) cc_mode = RELAY_CC_PROB;
            else if (!strcmp(argv[i], "prob-gated")) cc_mode = RELAY_CC_PROB_GATED;
            else if (!strcmp(argv[i], "prob-gated-cubic")) cc_mode = RELAY_CC_PROB_GATED_CUBIC;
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
        if (obfs_ctx_init(&obfs, obfs_mode, server, psk_secret, obfs_pad) != 0 ||
            obfs_ctx_init(&probe_obfs, obfs_mode, server, psk_secret, obfs_pad) != 0) {
            fprintf(stderr, "failed to initialize AEAD obfs context\n");
            return 1;
        }
    }
    if (diag_path) {
        diag_file = fopen(diag_path, "wb");
        if (!diag_file) {
            fprintf(stderr, "cannot open diag log file: %s\n", diag_path);
            return 1;
        }
    }
    if (trace_path) {
        trace_path_cfg = trace_path;
        trace_file = fopen(trace_path, "wb");
        if (!trace_file) {
            fprintf(stderr, "cannot open trace file: %s\n", trace_path);
            return 1;
        }
        size_t hlen = sizeof(TRACE_HEADER) - 1U;
        fwrite(TRACE_HEADER, 1, hlen, trace_file);
        trace_bytes_written = hlen;
        fflush(trace_file);
    }
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 1;
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        win_timer_active = 1;
        atexit(win_timer_cleanup);
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    if (server) {
        udp = open_socket(SOCK_DGRAM);
        if (udp == BAD_SOCKET || bind(udp, (struct sockaddr *)&local, sizeof(local))) {
            fprintf(stderr, "cannot open relay listener at %s:%s\n", argv[2], argv[3]);
            return 1;
        }
        int buf_sz = UDP_BUF_BYTES;
        setsockopt(udp, SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));
        setsockopt(udp, SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
        active_local_port = socket_local_port(udp);
    } else {
        listener = open_socket(SOCK_STREAM);
        if (listener == BAD_SOCKET ||
            bind(listener, (struct sockaddr *)&local, sizeof(local)) ||
            listen(listener, MAX_FLOWS)) {
            fprintf(stderr, "cannot open relay listener at %s:%s\n", argv[2], argv[3]);
            return 1;
        }
        if (lottery_cand_count > 0) {
            int all_slow = 0;
            if (run_port_lottery(lottery_cand_count, lottery_probes_per_cand, &udp,
                                 &active_local_port, &active_pub_port,
                                 &lottery_best_loss_pct, &lottery_best_rtt_ms,
                                 &all_slow) != 0) {
                fprintf(stderr, "port lottery failed to open UDP sockets\n");
                return 1;
            }
            if (all_slow) {
                lottery_retry_pending = 1;
                lottery_retry_due_ms = sscp_now_time() + lottery_backoff_sec * 1000U;
            }
        } else {
            udp = open_socket(SOCK_DGRAM);
            if (udp == BAD_SOCKET) return 1;
            int buf_sz = UDP_BUF_BYTES;
            setsockopt(udp, SOL_SOCKET, SO_RCVBUF, (const char *)&buf_sz, sizeof(buf_sz));
            setsockopt(udp, SOL_SOCKET, SO_SNDBUF, (const char *)&buf_sz, sizeof(buf_sz));
            struct sockaddr_in ephemeral = {0};
            ephemeral.sin_family = AF_INET;
            ephemeral.sin_addr.s_addr = bind_ip_set ? bind_ip_addr.s_addr : htonl(INADDR_ANY);
            if (bind(udp, (struct sockaddr *)&ephemeral, sizeof(ephemeral))) return 1;
            active_local_port = socket_local_port(udp);
        }
    }
    if (sscp_init(MAX_FLOWS)) return 1;
    if (sscp_prob_configure(&ct_calibration, 100, 8000)) return 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    next_id = sscp_now_time() % INT_MAX;
    last_stat_us = relay_now_us();
    char rbuf[256];
    snprintf(rbuf, sizeof(rbuf),
             "{\"event\":\"ready\",\"role\":\"%s\",\"cc\":\"%s\",\"dup\":%d,\"dup_step_ms\":%u"
             ",\"local_port\":%u,\"pub_port\":%u,\"replay_bits\":%d,\"stats_interval\":%u}",
             server ? "server" : "client", relay_cc_names[cc_mode], dup_copies, dup_step_ms,
             (unsigned)active_local_port, (unsigned)active_pub_port, OBFS_REPLAY_BITS, stats_interval_sec);
    emit_json_line(rbuf);
    return run();
}
