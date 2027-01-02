# SSCP User Guide

[使用手册 (中文)](../中文/使用手册.md) · [README](../../README.md) · [Transport Tuning](TransportTuning.md) · [Testing Guide](../../test/README.md)

SSCP is a lightweight, stream-oriented reliable transport protocol implemented over UDP. It provides in-order byte stream delivery, flow control, acknowledgments, retransmissions, and congestion control.

## Clock Requirements

SSCP requires a monotonically increasing `uint64_t` clock in ticks. `SSCP_TICK_SCALE` defines ticks per millisecond:
- Default is `1000U` (1 μs per tick).
- Override at compile time via `-DSSCP_TICK_SCALE=<N>` (e.g., `1U` for 1 ms clocks on constrained targets; `1000U` is used across standard and WAN benchmarks).

```c
extern uint64_t sscp_now_time(void);
```

Physical timeout constants scale with the clock:
- Default initial RTO is 500 ms, dynamically clamped within `[200 ms, 120000 ms]` once RTT samples arrive (all tunable in `sscp.h`).
- Initial RTT is measured during the handshake (both endpoints on 1-RTT; client side on 0-RTT). Before an SRTT sample exists, pacing falls back to a 1 ms interval.

## Pacing Policy

Packets admitted by `cwnd` and peer receive window are scheduled with persistent-slot budget pacing:
`gap = payload_bytes * RTT / cwnd`

- Batches start at `max(next_slot, now)`, and each packet advances the persistent `next_slot` by its paced interval even across idle gaps.
- When OS scheduling wakes late by `d = now - next_slot`, scheduler-debt pacing compresses subsequent intervals via `h* = h * R / (R + d)` so pacing recovers smoothly without emitting a burst.
- See [Transport Tuning](TransportTuning.md) for full details on pacing and congestion controllers.

## API Reference

### 1. Engine Initialization & Shutdown

```c
int sscp_init(size_t max_streams);
void sscp_deinit(void);
```
`sscp_init` initializes the global SSCP subsystem; calling it again safely tears down any prior state via `sscp_deinit`. Call `sscp_deinit()` on shutdown to free all remaining streams, timers, and internal hash maps.

### 2. Stream Allocation and Freeing

```c
struct sscp_stream *sscp_stream_alloc(struct sscp_transport_class *st_class,
                                      int src_fd,
                                      int dst_fd);
int sscp_stream_free(struct sscp_stream *ss);
```
Allocates an SSCP stream and binds it to packet I/O callbacks (`send`, `recv`, `close`). `src_fd` is a local protocol identifier, and `dst_fd` is the peer's identifier. Call `sscp_stream_free(ss)` to release a closed or aborted stream individually (any still-live streams are also freed by `sscp_deinit`).

### 3. Controller Selection

```c
int sscp_set_cc(int fd, enum sscp_cc_id cc_id);
```
Selects `SSCP_CC_PROB` (default, tuning-free), `SSCP_CC_AIMD`, or `SSCP_CC_CUBIC` while the stream is in `SSCP_CLOSED`.

### 4. Connection Establishment (1-RTT & 0-RTT Cookie Fast Handshake)

```c
int sscp_connect(int fd, uint32_t cookie, const void *data, size_t len);
int sscp_set_peer(int fd, uint32_t peer);
uint32_t sscp_get_cookie(int fd);
```

- **Standard 1-RTT handshake**: Pass `cookie = 0` (optional initial `data`/`len` is queued and sent as soon as the stream reaches `ESTABLISHED`). Both sides measure initial RTT and synchronize the advertised window `snd_wnd` during the handshake.
- **0-RTT cookie fast handshake**:
  1. On the server side, call `sscp_set_peer(fd, peer_id)` (e.g., a hash of the client endpoint) before feeding packets into `sscp_input`.
  2. After an initial 1-RTT handshake, the client caches the server-issued 32-bit cookie via `sscp_get_cookie(fd)`.
  3. On subsequent connections, pass `cookie` together with early `data`/`len` to `sscp_connect` (up to `SSCP_MSS - 4` bytes are piggybacked inside `CONNECT`; any remainder is sent once `ESTABLISHED`). If cookie validation fails, the server transparently falls back to a standard 1-RTT handshake and issues a fresh cookie.
  - **Security boundary**: The cookie is a lightweight path token, not cryptographic authentication or replay protection. Public-network deployments should rely on an outer encryption/authentication layer.

### 5. Input Packet Processing

```c
int sscp_input(void *ctx, const void *buf, size_t len);
```
Passes an incoming UDP packet into the SSCP engine for parsing, sequencing, ACK generation, and state transitions.

### 6. Sending Data

```c
int sscp_send(int fd, const void *buf, size_t len);
```
Queues user payload data into the transmission buffer.
- Returns `0` on success.
- Returns `SSCP_ERR_NOBUF` (`-2`) if send buffers are full; retry after progress.
- Returns `SSCP_ERR_NOMEM` (`-3`) on memory allocation failure (send queue is rolled back atomically).
- Returns `SSCP_ERR_GENERIC` (`-1`) on invalid stream or invalid state.

### 7. Receiving Data

```c
int sscp_recv(int fd, void *buf, size_t len);
```
Reads sequenced payload data from the receive buffer.
- Returns bytes copied (`> 0`), or `0` if no data is currently available.
- Returns `-1` (`SSCP_ERR_GENERIC`) if the stream does not exist, `buf` is `NULL` with `len > 0`, or the stream has closed and its receive buffer is drained.

### 8. Connection State & Teardown

```c
int sscp_state(int fd);
void sscp_close(int fd);
int sscp_is_closed(int fd);
```
`sscp_state` returns the current connection state (`SSCP_CLOSED`, `SSCP_SYN_SENT`, `SSCP_SYN_RECV`, `SSCP_ESTABLISHED`, `SSCP_FIN_WAIT`, `SSCP_LAST_ACK`), or `SSCP_ERR_GENERIC` if the stream does not exist.
`sscp_close` triggers graceful closure (FIN handshake) after all queued data is delivered.
`sscp_is_closed` checks whether the stream has reached the closed state.

### 9. Timer Processing

```c
uint64_t sscp_timer_next(void);
void sscp_timer_process(void);
```
`sscp_timer_next` returns ticks until the earliest active timer expires (`0` if already due, `UINT64_MAX` if no timer is armed), allowing `poll`/`epoll`/`kqueue` loops to sleep precisely without busy-polling.
`sscp_timer_process` processes expired timers (pacing releases, retransmissions, keepalive). Must be called when `sscp_timer_next()` reaches `0` or periodically by the event loop.

## Threading Model

SSCP is designed for single-threaded event loops. When accessing streams across multiple threads, serialize all API calls (including `sscp_timer_process`) using an external lock.
