/*
 * wan_probe.c — Standalone Cross-Platform WAN Link Characterization Probe
 *
 * Measures physical link behavior independently of congestion control:
 *   1. Continuous light bidirectional UDP probing (RTT, relative uplink/downlink
 *      one-way delay jitter, exact uplink vs downlink loss separation, packet
 *      reordering, burst run-lengths, Gilbert-Elliott Markov parameters, and
 *      diurnal routing/baseline RTT shifts).
 *   2. Periodic constant-rate downlink burst trains (available bandwidth,
 *      queue-buildup vs token-bucket policing separation via OWD slope + loss knee).
 *   3. Optional DTLS 1.2 outer framing (--obfs dtls) to match production UDP overlays.
 *   4. Optional server-side impairment injector (--sim-*) for localhost verification.
 *
 * Build (Linux / CentOS 7+):
 *   gcc -O2 -std=c99 -Wall -Wextra wan_probe.c -lm -o wan_probe
 *
 * Build (Windows MinGW):
 *   gcc -O2 -std=c99 -Wall -Wextra wan_probe.c -lws2_32 -lwinmm -lm -o wan_probe.exe
 */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
#endif

enum {
    HDR_LEN       = 48,
    DTLS_HDR_LEN  = 13,
    MAX_UDP_BYTES = 1472,
    MSG_PING_UP   = 1,
    MSG_PONG_DN   = 2,
    MSG_BURST_REQ = 3,
    MSG_BURST_DN  = 4
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

/* ---------- High-resolution monotonic & wall-clock time ---------- */

#ifdef _WIN32
static LARGE_INTEGER g_qpc_freq;
static void time_init(void) {
    QueryPerformanceFrequency(&g_qpc_freq);
    timeBeginPeriod(1);
}
static void time_cleanup(void) {
    timeEndPeriod(1);
}
static uint64_t now_mono_us(void) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1000000.0 / (double)g_qpc_freq.QuadPart);
}
static uint64_t now_utc_ms(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (u.QuadPart - 116444736000000000ULL) / 10000ULL;
}
static void sleep_us_short(uint64_t us) {
    if (us >= 2000) {
        Sleep((DWORD)(us / 1000));
    } else if (us >= 1000) {
        Sleep(1);
    }
}
#else
static void time_init(void) {}
static void time_cleanup(void) {}
static uint64_t now_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}
static uint64_t now_utc_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}
static void sleep_us_short(uint64_t us) {
    if (us >= 200) {
        struct timespec ts;
        ts.tv_sec = (time_t)(us / 1000000ULL);
        ts.tv_nsec = (long)((us % 1000000ULL) * 1000ULL);
        nanosleep(&ts, NULL);
    }
}
#endif

static int set_nonblock(sock_t s) {
#ifdef _WIN32
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0 ? 0 : -1;
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(s, F_SETFL, flags | O_NONBLOCK);
#endif
}

/* ---------- Big-endian wire encoding ---------- */

static void put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xff);
}
static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static void put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xff);
    p[2] = (uint8_t)((v >> 8) & 0xff);
    p[3] = (uint8_t)(v & 0xff);
}
static uint32_t get_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static void put_u64(uint8_t *p, uint64_t v) {
    put_u32(p, (uint32_t)(v >> 32));
    put_u32(p + 4, (uint32_t)(v & 0xffffffffULL));
}
static uint64_t get_u64(const uint8_t *p) {
    return ((uint64_t)get_u32(p) << 32) | (uint64_t)get_u32(p + 4);
}

struct probe_hdr {
    uint8_t  type;
    uint8_t  flags;
    uint16_t pkt_len;
    uint32_t session_id;
    uint32_t cli_seq;
    uint32_t srv_seq;
    uint32_t aux0;
    uint32_t aux1;
    uint32_t aux2;
    uint64_t t_cli_us;
    uint64_t t_srv_us;
};

static int encode_pkt(uint8_t *out, int obfs_dtls, uint64_t *dtls_seq,
                      const struct probe_hdr *h, uint16_t payload_len) {
    if (payload_len < HDR_LEN) payload_len = HDR_LEN;
    if (payload_len > MAX_UDP_BYTES - DTLS_HDR_LEN)
        payload_len = MAX_UDP_BYTES - DTLS_HDR_LEN;

    int off = 0;
    if (obfs_dtls) {
        uint64_t s = (*dtls_seq)++;
        out[0] = 0x17; /* DTLS 1.2 Application Data */
        out[1] = 0xfe;
        out[2] = 0xfd;
        out[3] = 0x00;
        out[4] = 0x01; /* Epoch 1 */
        out[5] = (uint8_t)((s >> 40) & 0xff);
        out[6] = (uint8_t)((s >> 32) & 0xff);
        out[7] = (uint8_t)((s >> 24) & 0xff);
        out[8] = (uint8_t)((s >> 16) & 0xff);
        out[9] = (uint8_t)((s >> 8) & 0xff);
        out[10] = (uint8_t)(s & 0xff);
        put_u16(out + 11, payload_len);
        off = DTLS_HDR_LEN;
    }

    uint8_t *p = out + off;
    p[0] = 'W'; p[1] = 'P'; p[2] = 'R'; p[3] = '1';
    p[4] = h->type;
    p[5] = h->flags;
    put_u16(p + 6, payload_len);
    put_u32(p + 8, h->session_id);
    put_u32(p + 12, h->cli_seq);
    put_u32(p + 16, h->srv_seq);
    put_u32(p + 20, h->aux0);
    put_u32(p + 24, h->aux1);
    put_u32(p + 28, h->aux2);
    put_u64(p + 32, h->t_cli_us);
    put_u64(p + 40, h->t_srv_us);

    if (payload_len > HDR_LEN) {
        memset(p + HDR_LEN, 0xA5, (size_t)(payload_len - HDR_LEN));
    }
    return off + (int)payload_len;
}

static int decode_pkt(const uint8_t *in, int n, int obfs_dtls, struct probe_hdr *h) {
    int off = obfs_dtls ? DTLS_HDR_LEN : 0;
    if (n < off + HDR_LEN) return -1;
    if (obfs_dtls && (in[0] != 0x17 || in[1] != 0xfe || in[2] != 0xfd)) return -1;
    const uint8_t *p = in + off;
    if (p[0] != 'W' || p[1] != 'P' || p[2] != 'R' || p[3] != '1') return -1;

    h->type       = p[4];
    h->flags      = p[5];
    h->pkt_len    = get_u16(p + 6);
    h->session_id = get_u32(p + 8);
    h->cli_seq    = get_u32(p + 12);
    h->srv_seq    = get_u32(p + 16);
    h->aux0       = get_u32(p + 20);
    h->aux1       = get_u32(p + 24);
    h->aux2       = get_u32(p + 28);
    h->t_cli_us   = get_u64(p + 32);
    h->t_srv_us   = get_u64(p + 40);
    return 0;
}

/* ---------- Deterministic PRNG for optional localhost impairment tests ---------- */

static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;
static double rand_u01(void) {
    uint64_t x = g_rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    g_rng = x;
    return (double)((x * 2685821657736338717ULL) >> 11) * (1.0 / 9007199254740992.0);
}

/* ---------- Server Mode ---------- */

struct sim_impair {
    double up_loss_prob;       /* steady-state uplink loss */
    double dn_loss_prob;       /* steady-state downlink loss */
    double burst_mean_len;     /* mean bad-state burst length (>= 1.0) */
    int    up_bad;
    int    dn_bad;
    double policer_kbps;       /* 0 = disabled */
    double policer_burst_bytes;
    double policer_tokens;
    uint64_t policer_last_us;
};

static int ge_drop(double steady_p, double mean_burst, int *in_bad) {
    if (steady_p <= 0.0) return 0;
    if (mean_burst <= 1.0001) return rand_u01() < steady_p;
    double r = 1.0 / mean_burst;
    double p = (steady_p * r) / (1.0 - steady_p);
    if (p > 1.0) p = 1.0;
    if (*in_bad) {
        if (rand_u01() < r) *in_bad = 0;
    } else {
        if (rand_u01() < p) *in_bad = 1;
    }
    return *in_bad;
}

static int policer_drop(struct sim_impair *sim, uint64_t now_us, int pkt_bytes) {
    if (sim->policer_kbps <= 0.0) return 0;
    if (sim->policer_last_us == 0) {
        sim->policer_last_us = now_us;
        sim->policer_tokens = sim->policer_burst_bytes;
    }
    double dt_s = (double)(now_us - sim->policer_last_us) / 1000000.0;
    sim->policer_last_us = now_us;
    double add = dt_s * (sim->policer_kbps * 1000.0 / 8.0);
    sim->policer_tokens += add;
    if (sim->policer_tokens > sim->policer_burst_bytes)
        sim->policer_tokens = sim->policer_burst_bytes;
    if (sim->policer_tokens >= (double)pkt_bytes) {
        sim->policer_tokens -= (double)pkt_bytes;
        return 0;
    }
    return 1;
}

struct srv_session {
    uint32_t session_id;
    uint32_t srv_seq;
    uint32_t max_cli_seq;
    uint32_t rx_count;
    uint32_t up_drops;
    uint32_t last_train_id;
};

struct active_burst {
    int active;
    struct sockaddr_in peer;
    uint32_t session_id;
    uint32_t train_id;
    uint32_t rate_kbps;
    uint32_t total_pkts;
    uint32_t sent_pkts;
    uint16_t pkt_bytes;
    uint64_t start_us;
    double   interval_us;
};

static int run_server(const char *bind_ip, uint16_t port, int obfs_dtls,
                      struct sim_impair *sim) {
    sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) { perror("socket"); return 1; }
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
    int rcvbuf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&rcvbuf, sizeof(rcvbuf));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, bind_ip, &addr.sin_addr) != 1) {
        fprintf(stderr, "Invalid bind IP: %s\n", bind_ip);
        close_sock(s);
        return 1;
    }
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close_sock(s);
        return 1;
    }
    set_nonblock(s);

    printf("wan_probe server listening on %s:%u (obfs=%s)\n",
           bind_ip, port, obfs_dtls ? "dtls" : "none");
    if (sim->up_loss_prob > 0 || sim->dn_loss_prob > 0 || sim->policer_kbps > 0) {
        printf("  [SIM IMPAIRMENT ENABLED] up_loss=%.2f%% dn_loss=%.2f%% burst=%.2f policer=%.0f kbps / %.0f KB\n",
               sim->up_loss_prob * 100.0, sim->dn_loss_prob * 100.0,
               sim->burst_mean_len, sim->policer_kbps, sim->policer_burst_bytes / 1024.0);
    }
    fflush(stdout);

    struct srv_session sess;
    memset(&sess, 0, sizeof(sess));
    struct active_burst burst;
    memset(&burst, 0, sizeof(burst));
    uint64_t dtls_seq = 1;
    uint8_t rxbuf[2048], txbuf[2048];

    while (!g_stop) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        struct timeval tv;
        if (burst.active) {
            tv.tv_sec = 0;
            tv.tv_usec = 200;
        } else {
            tv.tv_sec = 0;
            tv.tv_usec = 5000;
        }
        int ready = select((int)s + 1, &rfds, NULL, NULL, &tv);
        if (ready > 0 && FD_ISSET(s, &rfds)) {
            for (;;) {
                struct sockaddr_in peer;
                socklen_t plen = sizeof(peer);
                int n = (int)recvfrom(s, (char *)rxbuf, sizeof(rxbuf), 0,
                                      (struct sockaddr *)&peer, &plen);
                if (n <= 0) break;
                uint64_t rx_us = now_mono_us();

                struct probe_hdr h;
                if (decode_pkt(rxbuf, n, obfs_dtls, &h) != 0) continue;

                if (h.session_id != sess.session_id) {
                    memset(&sess, 0, sizeof(sess));
                    sess.session_id = h.session_id;
                }

                if (h.type == MSG_PING_UP) {
                    if (ge_drop(sim->up_loss_prob, sim->burst_mean_len, &sim->up_bad)) {
                        continue;
                    }
                    sess.rx_count++;
                    if (h.cli_seq > sess.max_cli_seq) {
                        if (sess.max_cli_seq > 0 && h.cli_seq > sess.max_cli_seq + 1) {
                            sess.up_drops += (h.cli_seq - sess.max_cli_seq - 1);
                        }
                        sess.max_cli_seq = h.cli_seq;
                    }
                    sess.srv_seq++;

                    struct probe_hdr reply = h;
                    reply.type     = MSG_PONG_DN;
                    reply.srv_seq  = sess.srv_seq;
                    reply.aux0     = sess.rx_count;
                    reply.aux1     = sess.up_drops;
                    reply.t_srv_us = rx_us;

                    if (ge_drop(sim->dn_loss_prob, sim->burst_mean_len, &sim->dn_bad)) {
                        continue;
                    }
                    int out_len = encode_pkt(txbuf, obfs_dtls, &dtls_seq, &reply, h.pkt_len);
                    sendto(s, (const char *)txbuf, out_len, 0,
                           (const struct sockaddr *)&peer, plen);
                } else if (h.type == MSG_BURST_REQ) {
                    if (h.srv_seq == sess.last_train_id) continue; /* deduplicate staggered REQ */
                    sess.last_train_id = h.srv_seq;
                    uint32_t rate_kbps  = h.aux0 > 0 ? h.aux0 : 10000;
                    uint32_t count      = h.aux1 > 0 ? h.aux1 : 500;
                    uint16_t pkt_bytes  = (uint16_t)(h.aux2 >= HDR_LEN ? h.aux2 : 1200);
                    if (count > 20000) count = 20000;
                    if (pkt_bytes > MAX_UDP_BYTES - DTLS_HDR_LEN)
                        pkt_bytes = MAX_UDP_BYTES - DTLS_HDR_LEN;

                    burst.active      = 1;
                    burst.peer        = peer;
                    burst.session_id  = h.session_id;
                    burst.train_id    = h.srv_seq;
                    burst.rate_kbps   = rate_kbps;
                    burst.total_pkts  = count;
                    burst.sent_pkts   = 0;
                    burst.pkt_bytes   = pkt_bytes;
                    burst.start_us    = now_mono_us();
                    double wire_bits  = (double)(pkt_bytes + (obfs_dtls ? DTLS_HDR_LEN : 0) + 28) * 8.0;
                    burst.interval_us = (wire_bits * 1000.0) / (double)rate_kbps;
                    /* Refill policer bucket between trains so each train probes cleanly */
                    sim->policer_tokens = sim->policer_burst_bytes;
                    sim->policer_last_us = burst.start_us;
                }
            }
        }

        if (burst.active) {
            uint64_t now = now_mono_us();
            while (burst.active) {
                uint64_t due = burst.start_us + (uint64_t)((double)burst.sent_pkts * burst.interval_us);
                if (now < due) {
                    uint64_t rem = due - now;
                    if (rem > 500) sleep_us_short(rem / 2);
                    break;
                }
                struct probe_hdr bh;
                memset(&bh, 0, sizeof(bh));
                bh.type       = MSG_BURST_DN;
                bh.session_id = burst.session_id;
                bh.cli_seq    = burst.sent_pkts;
                bh.srv_seq    = burst.train_id;
                bh.aux0       = burst.rate_kbps;
                bh.aux1       = burst.total_pkts;
                bh.aux2       = burst.pkt_bytes;
                bh.t_srv_us   = now;

                int drop = policer_drop(sim, now, (int)burst.pkt_bytes) ||
                           ge_drop(sim->dn_loss_prob, sim->burst_mean_len, &sim->dn_bad);
                if (!drop) {
                    int out_len = encode_pkt(txbuf, obfs_dtls, &dtls_seq, &bh, burst.pkt_bytes);
                    sendto(s, (const char *)txbuf, out_len, 0,
                           (const struct sockaddr *)&burst.peer, sizeof(burst.peer));
                }
                burst.sent_pkts++;
                if (burst.sent_pkts >= burst.total_pkts) {
                    burst.active = 0;
                    break;
                }
                now = now_mono_us();
            }
        }
    }

    close_sock(s);
    return 0;
}

/* ---------- Client Mode ---------- */

static uint64_t bipkt_rng_next(uint64_t *st) {
    uint64_t z = (*st += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static double bipkt_rng_u01(uint64_t *st) {
    return ((double)(bipkt_rng_next(st) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
}

static int run_client(const char *srv_ip, uint16_t srv_port, int obfs_dtls,
                      double pps, uint16_t pkt_bytes, uint32_t duration_s,
                      uint32_t burst_every_s, const char *rates_csv,
                      double burst_dur_s, uint16_t burst_bytes,
                      const char *bipkt_gaps_csv,
                      const char *out_prefix) {
    sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) { perror("socket"); return 1; }
    int rcvbuf = 4 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&rcvbuf, sizeof(rcvbuf));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    bind_addr.sin_port = 0;
    if (bind(s, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        perror("bind");
        close_sock(s);
        return 1;
    }
    set_nonblock(s);

    struct sockaddr_in srv;
    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(srv_port);
    if (inet_pton(AF_INET, srv_ip, &srv.sin_addr) != 1) {
        fprintf(stderr, "Invalid server IP: %s\n", srv_ip);
        close_sock(s);
        return 1;
    }

    /* Parse burst rates (kbps) */
    uint32_t burst_rates[16];
    int n_rates = 0;
    if (burst_every_s > 0 && rates_csv && rates_csv[0]) {
        char tmp[256];
        strncpy(tmp, rates_csv, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
        char *tok = strtok(tmp, ",");
        while (tok && n_rates < 16) {
            double mbps = atof(tok);
            if (mbps > 0.1) burst_rates[n_rates++] = (uint32_t)(mbps * 1000.0 + 0.5);
            tok = strtok(NULL, ",");
        }
    }

    /* Parse RFC 6534 bi-packet intra-pair gaps (ms -> us) */
    uint64_t bipkt_gaps_us[16];
    int n_bipkt_gaps = 0;
    if (bipkt_gaps_csv && bipkt_gaps_csv[0]) {
        char tmp[256];
        strncpy(tmp, bipkt_gaps_csv, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
        char *tok = strtok(tmp, ",");
        while (tok && n_bipkt_gaps < 16) {
            double ms = atof(tok);
            if (ms >= 0.2)
                bipkt_gaps_us[n_bipkt_gaps++] = (uint64_t)(ms * 1000.0 + 0.5);
            tok = strtok(NULL, ",");
        }
    }

    char ping_path[512], burst_path[512], bipkt_path[512];
    snprintf(ping_path, sizeof(ping_path), "%s_ping.csv", out_prefix);
    snprintf(burst_path, sizeof(burst_path), "%s_burst.csv", out_prefix);
    snprintf(bipkt_path, sizeof(bipkt_path), "%s_bipkt.csv", out_prefix);

    FILE *f_ping = fopen(ping_path, "w");
    if (!f_ping) { perror("fopen ping csv"); close_sock(s); return 1; }
    fprintf(f_ping, "utc_ms,mono_us,cli_seq,srv_seq,rtt_us,up_raw_us,dn_raw_us,pkt_bytes,srv_rx_cnt,srv_up_drops\n");

    FILE *f_burst = NULL;
    if (n_rates > 0) {
        f_burst = fopen(burst_path, "w");
        if (!f_burst) { perror("fopen burst csv"); fclose(f_ping); close_sock(s); return 1; }
        fprintf(f_burst, "utc_ms,train_id,target_kbps,pkt_bytes,total_pkts,idx,t_srv_tx_us,t_cli_rx_us\n");
    }

    FILE *f_bipkt = NULL;
    if (n_bipkt_gaps > 0) {
        f_bipkt = fopen(bipkt_path, "w");
        if (!f_bipkt) { perror("fopen bipkt csv"); fclose(f_ping); if (f_burst) fclose(f_burst); close_sock(s); return 1; }
        fprintf(f_bipkt, "utc_ms,pair_id,gap_target_us,seq1,seq2,t1_us,t2_us\n");
    }

    uint32_t session_id = (uint32_t)(now_utc_ms() ^ 0x5a3c19f7U);
    uint64_t dtls_seq = 1;
    uint64_t t_start = now_mono_us();
    uint64_t t_end = duration_s > 0 ? t_start + (uint64_t)duration_s * 1000000ULL : UINT64_MAX;
    double ping_interval_us = 1000000.0 / (pps > 0.5 ? pps : 20.0);

    /* RFC 6534 bi-packet scheduler state (same average pps = pps/2 pairs/s, Poisson inter-pair) */
    uint64_t bp_rng = ((uint64_t)session_id << 32) ^ t_start ^ 0x9E3779B97F4A7C15ULL;
    double mean_gap_us = 0.0;
    if (n_bipkt_gaps > 0) {
        for (int i = 0; i < n_bipkt_gaps; ++i)
            mean_gap_us += (double)bipkt_gaps_us[i];
        mean_gap_us /= (double)n_bipkt_gaps;
    }
    double pair_mean_us = 2.0 * ping_interval_us - mean_gap_us;
    if (pair_mean_us < 5000.0) pair_mean_us = 5000.0;
    uint32_t pair_id = 0;
    int bp_in_pair = 0;
    uint64_t bp_next_tx_us = t_start;
    uint64_t bp_cur_gap_us = 0;
    uint32_t bp_seq1 = 0;
    uint64_t bp_t1_us = 0;

    uint32_t cli_seq = 0;
    uint64_t pongs_rx = 0;
    uint64_t burst_rx = 0;
    uint32_t next_train_id = 1;
    int next_rate_idx = 0;
    uint64_t next_burst_us = (burst_every_s > 0 && n_rates > 0)
        ? t_start + 3000000ULL  /* run first train after 3 s warm-up */
        : UINT64_MAX;
    uint64_t last_status_us = t_start;

    printf("wan_probe client -> %s:%u | session=%u | obfs=%s | pps=%.1f | pkt=%u B | dur=%us\n",
           srv_ip, srv_port, session_id, obfs_dtls ? "dtls" : "none", pps, pkt_bytes, duration_s);
    if (n_bipkt_gaps > 0) {
        printf("  RFC 6534 bi-packet mode: gaps=%s ms (mean pair interval=%.1f ms) -> %s\n",
               bipkt_gaps_csv, pair_mean_us / 1000.0, bipkt_path);
    }
    if (n_rates > 0) {
        printf("  burst trains every %us (rates=%s Mbps, dur=%.2fs, pkt=%u B) -> %s\n",
               burst_every_s, rates_csv, burst_dur_s, burst_bytes, burst_path);
    }
    printf("  ping log -> %s\n", ping_path);
    fflush(stdout);

    uint8_t txbuf[2048], rxbuf[2048];
    uint64_t drain_until = 0;

    while (!g_stop) {
        uint64_t now = now_mono_us();
        if (now >= t_end) {
            if (drain_until == 0) drain_until = now + 1500000ULL; /* 1.5s drain for in-flight pongs */
            if (now >= drain_until) break;
        }

        /* 1. Send scheduled PING_UP (either RFC 6534 bi-packet or legacy uniform pps) */
        if (drain_until == 0) {
            uint64_t next_ping_us = (n_bipkt_gaps > 0)
                ? bp_next_tx_us
                : (t_start + (uint64_t)((double)cli_seq * ping_interval_us));

            /* Short spin-wait for sub-ms precision when 2nd packet of bi-packet pair is imminent */
            if (n_bipkt_gaps > 0 && bp_in_pair && next_ping_us > now && (next_ping_us - now) <= 1500ULL) {
                while ((now = now_mono_us()) < next_ping_us) {
                    /* busy wait <= 1.5ms for accurate RFC 6534 intra-pair spacing */
                }
            }

            if (now >= next_ping_us) {
                cli_seq++;
                struct probe_hdr h;
                memset(&h, 0, sizeof(h));
                h.type       = MSG_PING_UP;
                h.session_id = session_id;
                h.cli_seq    = cli_seq;
                h.t_cli_us   = now;
                int out_len = encode_pkt(txbuf, obfs_dtls, &dtls_seq, &h, pkt_bytes);
                sendto(s, (const char *)txbuf, out_len, 0, (const struct sockaddr *)&srv, sizeof(srv));

                if (n_bipkt_gaps > 0) {
                    if (!bp_in_pair) {
                        bp_cur_gap_us = bipkt_gaps_us[bipkt_rng_next(&bp_rng) % (uint64_t)n_bipkt_gaps];
                        bp_seq1 = cli_seq;
                        bp_t1_us = now - t_start;
                        bp_in_pair = 1;
                        bp_next_tx_us = now + bp_cur_gap_us;
                    } else {
                        pair_id++;
                        if (f_bipkt) {
                            fprintf(f_bipkt, "%llu,%u,%llu,%u,%u,%llu,%llu\n",
                                    (unsigned long long)now_utc_ms(), pair_id,
                                    (unsigned long long)bp_cur_gap_us,
                                    bp_seq1, cli_seq,
                                    (unsigned long long)bp_t1_us,
                                    (unsigned long long)(now - t_start));
                        }
                        bp_in_pair = 0;
                        /* Poisson (exponential) inter-pair delay preserving average pps */
                        double wait_us = -pair_mean_us * log(bipkt_rng_u01(&bp_rng));
                        if (wait_us < 3000.0) wait_us = 3000.0;
                        if (wait_us > pair_mean_us * 5.0) wait_us = pair_mean_us * 5.0;
                        bp_next_tx_us = now + (uint64_t)wait_us;
                    }
                }
            }

            /* 2. Trigger periodic downlink BURST_REQ (3 redundant copies spaced 10 ms) */
            if (n_rates > 0 && now >= next_burst_us) {
                uint32_t rate_kbps = burst_rates[next_rate_idx];
                double wire_bits = (double)(burst_bytes + (obfs_dtls ? DTLS_HDR_LEN : 0) + 28) * 8.0;
                uint32_t count = (uint32_t)((rate_kbps * 1000.0 * burst_dur_s) / wire_bits);
                if (count < 20) count = 20;
                if (count > 20000) count = 20000;

                struct probe_hdr req;
                memset(&req, 0, sizeof(req));
                req.type       = MSG_BURST_REQ;
                req.session_id = session_id;
                req.srv_seq    = next_train_id;
                req.aux0       = rate_kbps;
                req.aux1       = count;
                req.aux2       = burst_bytes;
                req.t_cli_us   = now;
                int out_len = encode_pkt(txbuf, obfs_dtls, &dtls_seq, &req, HDR_LEN);
                for (int c = 0; c < 3; ++c) {
                    sendto(s, (const char *)txbuf, out_len, 0, (const struct sockaddr *)&srv, sizeof(srv));
                    if (c < 2) sleep_us_short(8000);
                }
                printf("  [t=%.1fs] triggered burst train #%u: %.1f Mbps (%u pkts x %u B)\n",
                       (double)(now - t_start) / 1e6, next_train_id,
                       (double)rate_kbps / 1000.0, count, burst_bytes);
                fflush(stdout);

                next_train_id++;
                next_rate_idx++;
                if (next_rate_idx < n_rates) {
                    /* Space rates within one sweep by burst_dur + 3s cooldown */
                    next_burst_us = now + (uint64_t)((burst_dur_s + 3.0) * 1000000.0);
                } else {
                    next_rate_idx = 0;
                    next_burst_us = now + (uint64_t)burst_every_s * 1000000ULL;
                }
            }
        }

        /* 3. Receive incoming PONG_DN and BURST_DN */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        long sel_us = 1000;
        if (n_bipkt_gaps > 0 && bp_in_pair && drain_until == 0) {
            uint64_t t_now2 = now_mono_us();
            if (bp_next_tx_us <= t_now2 + 1500ULL)
                sel_us = 0;
            else if (bp_next_tx_us - t_now2 < 2500ULL)
                sel_us = 200;
        }
        struct timeval tv = {0, sel_us};
        if (select((int)s + 1, &rfds, NULL, NULL, &tv) > 0 && FD_ISSET(s, &rfds)) {
            for (;;) {
                int n = (int)recvfrom(s, (char *)rxbuf, sizeof(rxbuf), 0, NULL, NULL);
                if (n <= 0) break;
                uint64_t rx_us = now_mono_us();
                uint64_t utc = now_utc_ms();

                struct probe_hdr h;
                if (decode_pkt(rxbuf, n, obfs_dtls, &h) != 0) continue;
                if (h.session_id != session_id) continue;

                if (h.type == MSG_PONG_DN) {
                    pongs_rx++;
                    int64_t rtt_us    = (int64_t)(rx_us - h.t_cli_us);
                    int64_t up_raw_us = (int64_t)h.t_srv_us - (int64_t)h.t_cli_us;
                    int64_t dn_raw_us = (int64_t)rx_us - (int64_t)h.t_srv_us;
                    fprintf(f_ping, "%llu,%llu,%u,%u,%lld,%lld,%lld,%u,%u,%u\n",
                            (unsigned long long)utc,
                            (unsigned long long)(rx_us - t_start),
                            h.cli_seq, h.srv_seq,
                            (long long)rtt_us,
                            (long long)up_raw_us,
                            (long long)dn_raw_us,
                            h.pkt_len, h.aux0, h.aux1);
                } else if (h.type == MSG_BURST_DN && f_burst) {
                    burst_rx++;
                    fprintf(f_burst, "%llu,%u,%u,%u,%u,%u,%llu,%llu\n",
                            (unsigned long long)utc,
                            h.srv_seq, h.aux0, h.aux2, h.aux1, h.cli_seq,
                            (unsigned long long)h.t_srv_us,
                            (unsigned long long)rx_us);
                }
            }
        }

        if (now - last_status_us >= 10000000ULL) {
            fflush(f_ping);
            if (f_burst) fflush(f_burst);
            if (f_bipkt) fflush(f_bipkt);
            double loss_est = cli_seq > 0 ? (1.0 - (double)pongs_rx / (double)cli_seq) * 100.0 : 0.0;
            printf("  [t=%.1fs] pings=%u pongs=%llu (e2e_loss~%.2f%%) burst_rx=%llu\n",
                   (double)(now - t_start) / 1e6, cli_seq,
                   (unsigned long long)pongs_rx, loss_est,
                   (unsigned long long)burst_rx);
            fflush(stdout);
            last_status_us = now;
        }
    }

    fflush(f_ping);
    fclose(f_ping);
    if (f_burst) {
        fflush(f_burst);
        fclose(f_burst);
    }
    if (f_bipkt) {
        fflush(f_bipkt);
        fclose(f_bipkt);
    }
    close_sock(s);

    printf("DONE: sent=%u pings, received=%llu pongs (e2e_loss=%.2f%%), burst_pkts=%llu\n",
           cli_seq, (unsigned long long)pongs_rx,
           cli_seq > 0 ? (1.0 - (double)pongs_rx / (double)cli_seq) * 100.0 : 0.0,
           (unsigned long long)burst_rx);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  Server: %s server <bind_ip> <port> [--obfs dtls]\n"
            "             [--sim-up-loss P] [--sim-dn-loss P] [--sim-burst-len B]\n"
            "             [--sim-policer-kbps R] [--sim-policer-burst-kb KB]\n"
            "  Client: %s client <srv_ip> <port> [--obfs dtls] [--pps 50] [--bytes 64]\n"
            "             [--bipkt-gaps 1,2,5,10,20,50] [--dur SEC (0=forever)]\n"
            "             [--burst-every SEC] [--burst-rates 10,20,40]\n"
            "             [--burst-dur SEC] [--burst-bytes 1200] [--out PREFIX]\n",
            prog, prog);
}

int main(int argc, char **argv) {
    if (argc < 4) { usage(argv[0]); return 1; }

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }
#endif
    signal(SIGINT, on_signal);
#ifndef _WIN32
    signal(SIGTERM, on_signal);
#endif
    time_init();

    int rc = 1;
    if (strcmp(argv[1], "server") == 0) {
        const char *bind_ip = argv[2];
        uint16_t port = (uint16_t)atoi(argv[3]);
        int obfs_dtls = 0;
        struct sim_impair sim;
        memset(&sim, 0, sizeof(sim));
        sim.burst_mean_len = 1.0;

        for (int i = 4; i < argc; ++i) {
            if (strcmp(argv[i], "--obfs") == 0 && i + 1 < argc) {
                obfs_dtls = (strcmp(argv[++i], "dtls") == 0);
            } else if (strcmp(argv[i], "--sim-up-loss") == 0 && i + 1 < argc) {
                sim.up_loss_prob = atof(argv[++i]);
            } else if (strcmp(argv[i], "--sim-dn-loss") == 0 && i + 1 < argc) {
                sim.dn_loss_prob = atof(argv[++i]);
            } else if (strcmp(argv[i], "--sim-burst-len") == 0 && i + 1 < argc) {
                sim.burst_mean_len = atof(argv[++i]);
            } else if (strcmp(argv[i], "--sim-policer-kbps") == 0 && i + 1 < argc) {
                sim.policer_kbps = atof(argv[++i]);
            } else if (strcmp(argv[i], "--sim-policer-burst-kb") == 0 && i + 1 < argc) {
                sim.policer_burst_bytes = atof(argv[++i]) * 1024.0;
            }
        }
        rc = run_server(bind_ip, port, obfs_dtls, &sim);
    } else if (strcmp(argv[1], "client") == 0) {
        const char *srv_ip = argv[2];
        uint16_t port = (uint16_t)atoi(argv[3]);
        int obfs_dtls = 0;
        double pps = 50.0;
        uint16_t pkt_bytes = 64;
        uint32_t dur_s = 0;
        uint32_t burst_every_s = 600;
        const char *rates_csv = "10,20,40";
        double burst_dur_s = 1.5;
        uint16_t burst_bytes = 1200;
        const char *bipkt_gaps_csv = "";
        const char *out_prefix = "wan_probe";

        for (int i = 4; i < argc; ++i) {
            if (strcmp(argv[i], "--obfs") == 0 && i + 1 < argc) {
                obfs_dtls = (strcmp(argv[++i], "dtls") == 0);
            } else if (strcmp(argv[i], "--pps") == 0 && i + 1 < argc) {
                pps = atof(argv[++i]);
            } else if (strcmp(argv[i], "--bytes") == 0 && i + 1 < argc) {
                pkt_bytes = (uint16_t)atoi(argv[++i]);
            } else if (strcmp(argv[i], "--dur") == 0 && i + 1 < argc) {
                dur_s = (uint32_t)atoi(argv[++i]);
            } else if (strcmp(argv[i], "--burst-every") == 0 && i + 1 < argc) {
                burst_every_s = (uint32_t)atoi(argv[++i]);
            } else if (strcmp(argv[i], "--burst-rates") == 0 && i + 1 < argc) {
                rates_csv = argv[++i];
            } else if (strcmp(argv[i], "--burst-dur") == 0 && i + 1 < argc) {
                burst_dur_s = atof(argv[++i]);
            } else if (strcmp(argv[i], "--burst-bytes") == 0 && i + 1 < argc) {
                burst_bytes = (uint16_t)atoi(argv[++i]);
            } else if (strcmp(argv[i], "--bipkt-gaps") == 0 && i + 1 < argc) {
                bipkt_gaps_csv = argv[++i];
            } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
                out_prefix = argv[++i];
            }
        }
        rc = run_client(srv_ip, port, obfs_dtls, pps, pkt_bytes, dur_s,
                        burst_every_s, rates_csv, burst_dur_s, burst_bytes,
                        bipkt_gaps_csv, out_prefix);
    } else {
        usage(argv[0]);
    }

    time_cleanup();
#ifdef _WIN32
    WSACleanup();
#endif
    return rc;
}
