# SSCP Transport Tuning & Mechanisms

[参数调优与传输机制说明 (中文)](../中文/参数调优与传输机制.md) · [User Guide](UserGuide.md) · [README](../../README.md)

This document summarizes SSCP's compile-time tuning parameters, recommended profiles for different network environments, and the design of optional dynamic packet-bitmap SACK, delayed ACK, and congestion control.

---

## 1. Compile-Time Tuning Macros (`sscp.h`)

All macros below are guarded by `#ifndef` and can be overridden via `-D<NAME>=<VALUE>` for specific environments or test matrices without editing source code:

| Macro | Default | Purpose |
|---|---|---|
| `SSCP_ACK_BATCH_MAX` | `2U` | Delayed/batched ACK threshold (RFC 5681: ACK at least every 2 full-sized segments). |
| `SSCP_ACK_DELAY_MS` | `4U * SSCP_TICK_SCALE` | Upper bound for delayed ACK timer (`4 ms`); effective delay is `min(srtt >> 2, SSCP_ACK_DELAY_MS)` with a `1 ms` floor. |
| `SSCP_MTU` | `1460` | Max SSCP packet size on wire; `SSCP_MSS = SSCP_MTU - sizeof(struct sscp_hdr)` (`30 B` header, default `SSCP_MSS = 1430`). |
| `SSCP_IW_SEGS` | `10U` | Initial congestion window in segments (RFC 6928 IW10, initial `cwnd = 10 * SSCP_MSS`). |
| `SSCP_RTO_INIT` / `SSCP_RTO_MIN` / `SSCP_RTO_MAX` | `500 ms` / `200 ms` / `120000 ms` (scaled by `SSCP_TICK_SCALE`) | Initial RTO and dynamic clamping bounds once RTT samples arrive. |
| `SSCP_RETRANS_COUNT_MAX` / `SSCP_CTRL_RETRANS_COUNT_MAX` | `15` / `5` | Consecutive timeout retry limits for DATA and control (handshake/FIN) packets. |
| `SSCP_RTT_BASE_EXPIRE_MS` | `10000U * SSCP_TICK_SCALE` | Sliding baseline min-RTT window (`10 s`). |
| `SSCP_CWND_WIN_MAX` | `1 << 20` (1 MiB) | Maximum congestion window. Raise for high-BDP long fat pipes. |
| `SSCP_SEND_WIN_INIT` / `SSCP_RECV_WIN_INIT` / `SSCP_RECV_LIMIT` | `1 << 24` (16 MiB) | Initial flow-control windows and receive buffer ceiling. |
| `SSCP_TICK_SCALE` | `1000U` | Ticks per millisecond (default `1000U` = 1 μs with `uint64_t sscp_now_time()`; override with e.g. `1U` for 1 ms clocks). |

---

## 2. Recommended Profiles by Environment

> **Guideline**: The defaults on `main` target general-purpose links (short-RTT WiFi, finite-queue WAN, and intercontinental paths), preserving clean ACK clocking, HyStart delay sensitivity, and unbiased SRTT estimation. Override macros at compile time when tuning for specialized links (replace `-B build` with `-S test -B test/build` when building the test suite).

### 2.1 General / LAN / WiFi (5–50 ms RTT)

Use the built-in defaults:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

- `SSCP_ACK_BATCH_MAX=2U` and `<= 4 ms` dynamic delay (`min(srtt >> 2, 4 ms)`) keep short-RTT ACK clocking responsive and prevent HyStart slow-start overshoot.

### 2.2 Intercontinental / Encapsulated UDP / Asymmetric Uplink (150–250 ms RTT)

When running over outer encapsulation (UDP overlay, AEAD/DTLS framing, PPPoE/IPv6) or high-BDP intercontinental links:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS="-DSSCP_MTU=1200 -DSSCP_ACK_BATCH_MAX=4U -DSSCP_ACK_DELAY_MS='(8U*(SSCP_TICK_SCALE))' -DSSCP_CWND_WIN_MAX='(4U<<20)'"
```

- **Lower `SSCP_MTU`** (`1200`–`1360`): leaves headroom for outer framing/crypto padding and avoids path fragmentation.
- **Moderate `SSCP_ACK_BATCH_MAX`** (`4U`): reduces reverse-path ACK packet rate on long RTT paths without causing the severe short-RTT / small-cwnd regressions observed with overly aggressive batching (e.g., `8:1 / 15 ms`).
- **Larger `SSCP_CWND_WIN_MAX`**: a `100 Mbps × 200 ms` path has a `2.5 MB` BDP; raising `SSCP_CWND_WIN_MAX` from `1 MiB` to `4 MiB` removes the ~`40 Mbps` single-flow cap.

### 2.3 Immediate 1:1 ACK Baseline

Useful for A/B regression benchmarks or ultra-low-latency local links:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_FLAGS="-DSSCP_ACK_BATCH_MAX=1U"
```

### 2.4 Embedded / Constrained SRAM

Shrink windows and MTU to fit available RAM (keep `SSCP_MTU >= 320` so the maximum optional SACK bitmap fits):

```sh
-DSSCP_MTU=576 -DSSCP_CWND_WIN_MAX=32768 -DSSCP_RECV_LIMIT=32768 -DSSCP_SEND_WIN_INIT=32768 -DSSCP_RECV_WIN_INIT=32768
```

---

## 3. Delayed ACK Rules

To reduce ACK volume without hurting loss recovery, `sscp_schedule_ack()` transmits an **immediate ACK** whenever any of the following holds:

1. An out-of-order or duplicate DATA packet arrives;
2. An in-order packet fills an OOO hole (`filled_hole`), or `rcv_buf_q` still holds remaining OOO segments;
3. A short segment arrives (`payload_len < MSS`);
4. The stream is in fast recovery (`fr_active`);
5. Pending unacknowledged in-order packets reach `SSCP_ACK_BATCH_MAX`.

Otherwise, `t_ack` is armed with `clamp(srtt >> 2, 1 ms, SSCP_ACK_DELAY_MS)` (falling back to `SSCP_ACK_DELAY_MS` when `srtt == 0`). When transmitting a delayed ACK, the receiver deducts its local hold time from the echoed `time_val` so delayed ACKs never inflate sender RTT or `rtt_base`.

---

## 4. Optional Dynamic Packet-Bitmap SACK

SSCP sends discrete packets enqueued in `sscp_send()` without ever re-segmenting or coalescing them, while maintaining a byte-stream sequence space. Each DATA buffer is assigned a monotonic 32-bit `pkt_id` preserved across retransmissions.

### 4.1 Wire Format (Zero Overhead in Loss-Free Operation)

- **Fixed `struct sscp_hdr` remains exactly `30 B`** (`seq`, `ack`, `pkt_id`, `fd`, `wnd`, `len`, `cksum`, `flags`, `time_val`).
- **DATA packets and loss-free ACKs**: `SSCP_FLAG_SACK` is clear; **0 B SACK overhead**.
- **OOO ACKs (`SSCP_FLAG_SACK = 0x100`)**: only when `rcv_buf_q` is non-empty, pure ACKs append a dynamically trimmed bitmap extension and set `sh->len` to the extension length (validated and checksummed automatically by `sscp_input()`):

```text
+--------------------+---------------+-----------------+------------------------+
| sscp_hdr (30 B)    | base_id (4 B) | map_words (2 B) | map[0..map_words-1]    |
| flags |= FLAG_SACK | = rcv_pkt_nxt |   (1 .. 64)     | (4 B .. 256 B, big-end)|
+--------------------+---------------+-----------------+------------------------+
```

- Bit `i` represents packet `base_id + i` (bit `0` is the first missing packet, always `0`; received OOO packets are `1`).
- Trimmed to the highest non-zero 32-bit word: only **`10 B`** for 1–32 OOO packets, scaling up to `64` words (`2048` packets ≈ `2.8 MiB` span).

### 4.2 Sender Recovery, Unified Pacing & Pipe Accounting

1. **Immediate SACK deletion (`sscp_sack_delete`)**:
   - The receiver anchors `base_id` so the trimmed bitmap always covers the triggering (or latest) OOO packet.
   - Confirmed SACK bits immediately update RACK delivery state and delete/free the corresponding buffer from `snd_q`, eliminating reneging-induced re-marking and shrinking subsequent queue scans.
2. **Dynamic RACK reordering window & unified paced output**:
   - RFC 8985 RACK dynamically scales its reordering window (`rack_reo_wnd_mult` in `1..4×` `min_rtt / 4`, decaying back after persistent clean rounds), avoiding spurious retransmissions on reordered wireless/ECMP paths.
   - RACK loss detection, TLP tail probes, and RTO all mark unacknowledged segments ready (`in_flight = 0`) instead of bypassing pacing with ad-hoc sends.
   - `sscp_output()` is the single transmission path for both new data and retransmissions, advancing `tx_next` and scheduling every packet through persistent-slot budget pacing with **scheduler-debt smoothing** (`h* = h · R / (R + d)` so OS timer lateness recovers smoothly without bursts).
3. **Explicit flight accounting**:
   - Actual bytes in flight are tracked explicitly in `ss->flight` (incremented on transmit, decremented on ACK/SACK deletion or loss marking).
   - New transmissions are gated by both `snd_wnd` and `cwnd`; previously transmitted packets marked for retransmission remain paced without being deadlocked by `cwnd`.
4. **Unified 16/RTT timestamp sampling & portable checksum**:
   - Both cumulative ACKs and SACK ACKs echo DATA timestamps on a unified 16/RTT cadence for unbiased `srtt` / `rtt_base` / `rto` updates.
   - Checksumming uses the portable, strict-aliasing-safe `in_checksum()` (`lib/include/in_cksum.h`) with byte-wise 16-bit accumulation, avoiding unaligned accesses and `-O3` packed-header reordering issues.

---

## 5. Handshake, 0-RTT Cookie & Shared Retransmission Timer

- **Bidirectional initial RTT & window sync**: `CONNECT` and `CONNECT_ACK` carry timestamps and advertised `wnd`, allowing both endpoints in a 1-RTT handshake to initialize RTT and `snd_wnd` immediately before the first DATA ACK arrives.
- **0-RTT cookie wire format**: `CONNECT` and `CONNECT_ACK` begin with a 4-byte big-endian cookie (in 0-RTT mode, `CONNECT` may append up to `MSS - 4` bytes of early data). A valid cookie transitions the server directly to `ESTABLISHED` and delivers the early payload; an invalid cookie transparently falls back to `SYN_RECV` (standard 1-RTT). If the final handshake ACK is lost, arriving `DATA` in `SYN_RECV` also completes establishment.
- **Unified retransmission timer (`t_retrans`)**: Handshake (`SYN_SENT` / `SYN_RECV`), DATA (`ESTABLISHED`), and teardown (`FIN_WAIT` / `LAST_ACK`) share a single retransmission timer while keeping control retries separate from DATA loss recovery.

---

## 6. Congestion Control Summary

| Controller | Best Suited For | Key Behavior |
|---|---|---|
| `SSCP_CC_PROB` (default) | General WAN, high-loss wireless, shallow-buffer & zero-buffer policers (zero manual tuning) | Dual-window min-RTT envelope + online Form B delay-span self-attribution + symmetric marginal loss derivative `K = (W/(1-p))*(dp/dW)` gated by `max(i.i.d. binomial, von Neumann successive-diff)` noise + fixed 35% extreme-loss backstop (`SSCP_PROB_BETA_P = 5.38`); Schmitt hysteresis with decoupled loss-DEC exit, sublinear growth, and exact multiplicative decay. |
| `SSCP_CC_AIMD` | Conservative baseline / Reno-style fairness | Classic additive increase, multiplicative decrease. |
| `SSCP_CC_CUBIC` | High-BDP / high-bandwidth links | RFC 9438 cubic growth with jitter-tolerant HyStart delay-based slow-start exit. |
