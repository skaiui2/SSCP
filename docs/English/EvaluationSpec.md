# SSCP Transport & Congestion Control Steady-State Evaluation Specification

[评测规范 (中文)](../中文/评测规范.md) · [Simulation Network Model](SimulationNetworkModel.md) · [Testing Guide](../../test/README.md) · [Transport Tuning](TransportTuning.md) · [README](../../README.md)

This document defines the unified evaluation specification for SSCP (version `SSCP-SWEEP-v2`), shared across GitHub CI/CD (`sscp_virtual`, `wan_baseline`, `netns-arena`) and `ns-3.45` cross-protocol baseline evaluations (including intercontinental `kcp-nocc`).

It is organized in two parts: **Part 1** defines the evaluation principles, anti-distortion prerequisites, Step-0 calibration gate, two-layer orthogonal vectors on **unified `log₂` uniform grids**, `P1–P4` steady-state sweeps + `M1b–M8` matrices (including M7 sinusoidal Bode and M8 step response), unified steady-state metrics, and **pure raw-data curve plots (no composite scoring) + Bode + Step curves**; **Part 2** maps each execution platform to Part 1.

**Normative & Informative References**: RFC 2914, RFC 5166, RFC 7928, RFC 8985, RFC 9002, RFC 9438, RFC 9743; plus `packetdrill`, `quic-interop-runner`, `Flent`, `Pantheon`, Ware et al. (IMC 2019), and Zeynali et al. (PAM 2024).

---

# Part 1 — Evaluation Specification & Mathematical Definitions

## 1. Core Principles & Four-Layer Hierarchy

### 1.1 Fundamental Principles

Congestion control is a closed-loop feedback control system. Primary benchmarks evaluate steady-state operating points, stability boundaries, convergence equilibria, and concurrency scaling (`1..256` flows in `ns-3`, up to `1024` flows in virtual sweeps) over fixed-link parameter sweeps.

1. **Steady-State Sweeps + Dual Dynamic Evaluation (Frequency & Step)**: Primary grids are measured strictly inside the post-warmup steady window `[T_steady, T_total]` (including steady-state `WireAmp / OfferAmp`). Dynamic tracking combines **periodic sinusoidal Bode sweeps (`M7`)** with **RFC 9743 §7.8–7.9 step/transient responses (`M8`: bandwidth step-down/step-up and staggered flow join)**.
2. **Raw Metrics Only (No Ad-Hoc Composite Scores)**: Every figure and table reports raw physical metrics directly—utilization, `QDelay p95`, `OfferAmp`, `Jain` fairness, Bode magnitude/phase, and step recovery time `T80`—without arbitrary weighted scoring formulas.
3. **Orthogonal Environment vs. Workload Decomposition**: Link physics is represented by two independent directional vectors `(v_fwd, v_rev)` with no symmetry assumption. Protocols, concurrency, coexistence ratios, and heterogeneous access RTTs belong exclusively to the workload space `W`.
4. **Tuning-Free Discipline**: Each protocol under test must use one identical set of compile-time macros and algorithm constants across the entire sweep matrix; per-link hand-tuning is prohibited.

### 1.2 Four-Layer Evaluation Architecture

| Layer | Scope | Entry Points | Verdict Rule |
|---|---|---|---|
| **L1 Unit & Mechanism** | Data structures and protocol state-machine invariants (RTO, RACK, 16/RTT sampling, SACK, zero-window, wraparound, lifecycle; cf. `packetdrill`) | `test/lib.c`, `case_protocol.c`, `case_recovery.c`, `case_handshake.c`, `case_close.c` | Strict assertions + ASan/UBSan clean; no throughput ranking |
| **L2 Steady-State Sweep** | Primary benchmark: 6 protocols across `(v_fwd, v_rev) × W` on a dumbbell bottleneck (RFC 5166 / 7928 / 9743) | CI: `sscp_virtual`; Cross-stack: `ns-3.45` + `sweep_spec.json` | Integrity/crash = `FAIL`; performance recorded objectively with paired regression |
| **L3 Measured WAN Replay** | Real measured trans-Pacific WAN traces (cf. `Pantheon`) | `test/wan_baseline/` | Simulator invariants T1–T10 mandatory; side-by-side `baseline_ref` comparison |
| **L4 Real OS & `netns`** | Live UDP sockets and 4-ns Linux `netns` leaf-qdisc coexistence against Linux kernel TCP (cf. `Flent` / `quic-interop-runner`) | `sscp_udp` + `test/netns/run_arena.py` | Data corruption/crash = `FAIL`; missing samples or premature peer exit = `INVALID` |

---

## 2. Protocol Set & Anti-Distortion Prerequisites

### 2.1 Standard Protocol Set (6 Core Controllers + Intercontinental `kcp-nocc`)

All cross-protocol steady-state sweeps cover the 6 core congestion controllers below, with fast no-CC `kcp-nocc` included on selected matrices (`P2`, `M1b`, `M5`) as an objective no-CC comparison:

| Family | Identifier | Description |
|---|---|---|
| SSCP | `sscp-prob` | Unmodified `sscp.c` PROB congestion control |
| SSCP | `sscp-cubic` | Unmodified `sscp.c` CUBIC (same-CC cross-stack reference vs. `tcp-cubic`) |
| SSCP | `sscp-aimd` | Unmodified `sscp.c` AIMD (same-CC cross-stack reference vs. `tcp-reno`) |
| TCP | `tcp-bbr` | Native TCP BBR (pacing enabled: `fq` or `SetPacingStatus(true)`) |
| TCP | `tcp-cubic` | Native TCP CUBIC (RFC 9438, SACK + PRR) |
| TCP | `tcp-reno` | Native TCP NewReno / LinuxReno (RFC 5681, SACK + PRR) |
| KCP | `kcp-nocc` | `skywind3000/kcp` fast no-CC mode (`nodelay=1, interval=10, resend=2, nc=1, wnd=2048`) |

### 2.2 Mandatory Prerequisites

Violating any item below marks the entire batch `INVALID`:

1. **Uncapped Buffers & Windows (RFC 7928 §5.1 / RFC 9438)**:
   - SSCP macros: `SSCP_CWND_WIN_MAX ≥ 64 MiB`, `SSCP_RECV_LIMIT ≥ 128 MiB`, `SSCP_SEND_WIN_INIT ≥ 128 MiB`, `SSCP_RECV_WIN_INIT ≥ 128 MiB`, application backlog `send_backlog_bytes ≥ 4 MiB`.
   - TCP sockets: `SndBufSize ≥ 64 MiB`, `RcvBufSize ≥ 64 MiB`, `Sack=true`, `Timestamp=true`, `WindowScaling=true`, `SegmentSize = SSCP_MSS` (`1430 B`).
   - Sender application pump remains strictly non-application-limited (queued unreceived backlog `≥ max(2 MiB, 2×cwnd)`).
2. **Linux-Aligned ns-3 TCP Timers**:
   - ns-3.45 `TcpSocketBase` settings: `MinRto = 200 ms`, `ClockGranularity = 200 ms`, `DelAckCount = 2`, `DelAckTimeout = 40 ms`, `DataRetries = 15`, reproducing Linux `tcp_set_rto()`:

```math
\mathrm{RTO} = \max\Bigl(\mathrm{SRTT} + \max\bigl(200\text{ ms},\; 4 \cdot \mathrm{RTTVAR}\bigr),\; 200\text{ ms}\Bigr)
```

   - **Simulator Stack Caveat**: ns-3.45 `TcpSocketBase` implements SACK (RFC 6675) and PRR (RFC 6937), but not RACK-TLP (RFC 8985). Under severe random loss (`≥ 10%`), lost retransmissions fall back to RTO; reports must state this explicitly and cross-check against L4 Linux `netns`.
3. **Distortion-Free Queueing & Loss Observation**:
   - Fault/loss injection occurs strictly after the sender-side transmit observer.
   - DropTail bottlenecks disable implicit root qdiscs (`DisableFlowControl()` with a startup assertion).
   - ns-3 queueing delay pairs enqueue/dequeue timestamps by `const Packet *` pointer (never `Packet::GetUid()`, because `TcpTxBuffer::CreateFragment()` shares one UID across segments).
   - ns-3 AQM (`FQ-CoDel` / `PIE`) drop accounting extracts source IP via `Ipv4QueueDiscItem::GetHeader()`.
   - L3 discrete trace replay enforces per-flow in-order delivery (see [Simulation Network Model](SimulationNetworkModel.md) Section 3).

---

## 3. Step-0 Physics Calibration Gate

Before running `SSCP-SWEEP-v2`, the harness must pass all 5 physics checks (C1–C5):

| Check | Fixed Link | Pass Criterion |
|---|---|---|
| **C1 Uncapped Window** | `100M / 180ms / 1×BDP / 0% / 1F` (`BDP = 2.25 MiB`) | `sscp-prob`, `sscp-cubic`, `tcp-bbr`, `tcp-cubic` all `≥ 80 Mbps` |
| **C2 Bufferbloat** | `50M / 100ms / 4×BDP (400 ms) / 0% / 1F` DropTail | `tcp-cubic` `≥ 42M` & `QDelay p95 ≥ 250 ms`; `tcp-bbr` & `sscp-prob` `≥ 40M` & `QDelay p95 ≤ 60 ms` |
| **C3 Loss Separation** | `50M / 180ms / 1×BDP / 1F` (`2%` & `14%` i.i.d.) | `2%`: `tcp-bbr ≥ 20M` & `> 3× tcp-cubic`; `14%`: `tcp-cubic/reno < 5M`, `sscp-prob ≥ 30M`, `tcp-bbr ≥ 2M` |
| **C4 256-Flow Smoke** | `200M / 50ms / queue=1024 / 0% / 256F` | `sscp-prob` & `tcp-cubic`: 0 crashes, 0 corruption, all flows active; log wall time & peak RSS |
| **C5 AQM Sanity** | `50M / 100ms / 4×BDP / 0% / 1F` `tcp-cubic` on `FQ-CoDel` | `QDelay p95 < 25% × DropTail(C2)` and `qdrops > 0` |

---

## 4. Two-Layer Orthogonal Vectors (`E = V × V` and `W`)

The experiment space is the Cartesian product `E × W` of the **link environment space `E`** and the **workload/protocol space `W`**.

### 4.1 Single-Direction Link Vector `v` (Unified `log₂` Uniform Grids, `(v_fwd, v_rev) ∈ V × V`)

Forward (`A → B`) and reverse (`B → A`) channels share one identical physical vector `v = (B, d, Q, J, L/G, Policer, F_sin)`. All continuous sweep axes (`B`, `d`, `Q/BDP`, `L`, `F_sin`, and concurrency `N`) use **strictly uniform `log₂` spacing** (`Δlog₂ = 1.0` octave or `Δlog₂ = 0.5` half-octave), simultaneously capturing both the `0.1%–0.8%` loss-based collapse regime and the `10%–25.6%` high-loss frontier on clean log-scale curves.

| Component | Single-Direction Meaning | `full` `log₂` Grid | `quick` Octave Subset | Anchor `v₀` |
|---|---|---|---|---|
| `B` | Egress bandwidth (Mbps, `Δlog₂ B = 1.0`) | `{10, 20, 40, 80, 160, 320}` (6 pts) | `{50, 80}` | `50` |
| `d` | One-way delay (ms; `RTT = 2d`, `Δlog₂ RTT = 0.5`) | `{5, 7, 10, 14, 20, 28, 40, 57, 80, 113, 160}` (RTT `{10..320} ms`, 11 pts) | `{5, 10, 20, 40, 80, 160}` (RTT `{10..320} ms`, 6 pts) | `40` (`80 ms`) |
| `Q` | Queue discipline & buffer depth (`Δlog₂ Q = 1.0`) | DropTail `{0.125, 0.25, 0.5, 1, 2, 4, 8, 16}×BDP` (8 pts), `FQ-CoDel (4×BDP)`, `PIE (4×BDP)` | DropTail `{0.125, 0.25, 0.5, 1, 4, 16}×BDP`, `FQ-CoDel`, `PIE` | `DropTail 1×BDP` |
| `J` | Stationary random jitter & ordering | `0`; `Exp(15 ms)` × `{in-order, reorder}` | `0`, `Exp(15 ms)` reorder | `0` |
| `L / G` | Exogenous loss (%, `Δlog₂ L = 0.5`) | `L`: `0%` anchor + `0.10% × 2^{k/2}` (`0.10, 0.14, 0.20, 0.28, 0.40, 0.57, 0.80, 1.13, 1.60, 2.26, 3.20, 4.53, 6.40, 9.05, 12.80, 18.10, 25.60%`, 17+1 pts)<br>`G` (GE 20 ms): `{0.80, 1.60, 3.20, 6.40, 12.80, 25.60%}` | `L`: `0%` + `{0.10, 0.20, 0.40, 0.80, 1.60, 3.20, 6.40, 12.80, 25.60%}` (9+1 pts) | `0` |
| `Policer` | Zero-buffer token-bucket burst (`Δlog₂ = 1.0`) | `off`; `{16, 32, 64, 128} kB` | `off`, `32 kB` | `off` |
| `F_sin` | Sinusoidal capacity period `T_p` (`Δlog₂ = 1.0`) | `off`; `T_p ∈ {2, 4, 8, 16, 32, 64} s` (`α = 0.5`) | `off`; `{4, 16, 64} s` | `off` |

- **Standard Reverse Slices `v_rev` (elements of `V`)**:
  - `rev_clean`: propagation delay `d_rev = d_fwd` only, uncongested and lossless (default baseline);
  - `rev_sym`: `v_rev = v_fwd` (symmetric reverse loss/jitter);
  - `rev_narrow`: `B_rev = 5 Mbps, d_rev = d_fwd` (reverse ACK queueing/compression).

### 4.2 Workload & Protocol Vector `W`

`W = (P/M, N, H, Stagger)` describes protocols and flow populations running above the link:

| Component | Meaning | `full` Set | `quick` Subset | Anchor `W₀` |
|---|---|---|---|---|
| `P` | Single-protocol set | `{sscp-prob, sscp-cubic, sscp-aimd, tcp-bbr, tcp-cubic, tcp-reno}` (+ `kcp-nocc` intercontinental) | Same | — |
| `M` | 50/50 coexistence pairs | `{prob+cubic, prob+bbr, prob+reno, sscp-cubic+tcp-cubic, bbr+cubic}` (+ `prob+kcp-nocc`) | `{prob+cubic, prob+bbr, bbr+cubic}` (3) | none |
| `N` | Concurrent long-lived flows (`Δlog₂ N = 1.0`) | `{1, 2, 4, 8, 16, 32, 64, 128, 256}` (9 pts) | `{1, 4, 16}` (`virtual` includes `64/128/256`) | `1` |
| `H` | Access heterogeneous RTT ratios (ms) | `{1:1, 20:60 (3:1), 20:160 (8:1), 10:200 (20:1)}` | `{1:1, 20:160 (8:1)}` | `1:1` |
| `Stagger` | Flow start pattern | `{sync, 4F@15s}` | `{sync}` | `sync` |

---

## 5. Standard `log₂` Phase Diagrams & Targeted Matrices (`SSCP-SWEEP-v2`)

The benchmark consists of **4 primary `log₂` sweep grids (`P1–P4`)** plus **7 targeted physics matrices (`M1b, M2, M3, M5, M6, M7, M8`)**, declared once in [`test/sweep/sweep_spec.json`](../../test/sweep/sweep_spec.json):

| Matrix | Cartesian Product (`v_fwd × v_rev × W`) | Fixed / Notes | Objective |
|---|---|---|---|
| **P1 Bandwidth / BDP Scaling** | `P × B_log × d_log × L{0, 3.2%}` | `Q₀, rev_clean, N₀` (virtual scales to `1.28 Gbps`, `24s/10s` window) | Scale invariance & high-BDP check (RFC 9743 §7.5) |
| **P2 Loss × Delay** | `P_intercont × d_log × L_log` | `B = 50M, Q₀` (incl. `kcp-nocc`, `0%` anchor + `0.10%–25.6%`) | Loss robustness curves (Util% / `QDelay p95` / `OfferAmp`) |
| **P3 Buffer × Loss** | `P × Q_log × L_log` | `B = 50M, d = 40 ms` (`0.125×–16×BDP` × `0%–25.6%`) | Buffer-depth sensitivity & anti-bufferbloat (RFC 7928 §3.1/§3.2) |
| **P4 Flows × Loss** | `P × N_log × L_oct` | `1..32F @ 80M/q256`, `64..256F @ 160M/q1024` (virtual to `1024F @ 640M/q2048`) | Multi-flow utilization & `Jain` fairness curves (RFC 2914) |
| **M1b Burst Loss** | `P_intercont × d{80} × G_log × S(3)` | `B = 50M, τ_b = 20 ms` (GE burst `0.80%–25.6%`, 3 seeds) | Wireless / intercontinental burst loss limit |
| **M2 AQM × High Loss** | `P × {FQ-CoDel, PIE}(4×BDP) × L_oct` | `B = 50M, d = 40 ms` | High-loss AQM interaction |
| **M3 Jitter/Reorder & Policer** | `P × Exp(15ms)×{0,1} × N{1,4,16} × S(3)`<br>`P × Policer{16..128kB} × N{1,4}` | `B = 80M` (`Q = 0` for Policer; 3 seeds on jitter) | Multi-flow reordering coupling & zero-buffer Policer (RFC 8985) |
| **M5 Coexistence** | `M × Q{0.25×, 1×, 4×, FQ-CoDel} × N{2, 8} × L{0..12.8%}` | 50/50 mix (plus intercontinental `prob + kcp-nocc`) | Cross-stack share crossover curves (RFC 9743 §5.2.1) |
| **M6 Hetero-RTT & Reverse Stress** | `P × H × Q{1×, 4×, FQ-CoDel} × N{2, 8} × L{0..12.8%}`<br>`P × d{20, 80} × rev_narrow × N{1, 8}` | Reverse bottleneck `B_fwd = 80M, B_rev = 5M` | RTT bias & ACK-path bottleneck (RFC 5166 §2.3.3) |
| **M7 Bode Frequency Sweep** | `P × F_sin × d{40, 80} × Q{1×, 4×} × L{0, 3.2%}` | `B₀ = 50M, α = 0.5`; `8` cycles (2 warmup + 6 lock-in) | Loss-split magnitude `\|H(jω)\|`, complex-mean phase lag & `QDelay p95` |
| **M8 Step Transient Response** | `P × bw_schedule(100→20→100M) × L{0, 3.2%} × S(3)`<br>`P × 2F(stagger=10s) × L{0, 3.2%} × S(3)` | `RTT = 80 ms, Q = 1×BDP` (3 seeds, 0.5s trace bins) | Step-down drain, step-up `T80` recovery & newcomer convergence (RFC 9743 §7.8–7.9) |

---

## 6. Steady-State Windows, Metrics & Visual Outputs

### 6.1 Measurement Windows

Total duration `T_total` splits into warmup `[0, T_steady)` and steady window `[T_steady, T_total]` of length `ΔT = T_total - T_steady`:

- `1..32F`: `T_total ≥ max(45 s, 250 × RTT_max)`, `T_steady ≥ max(15 s, T_total / 3)`.
- `64..256F`: fixed uniformly in `sweep_spec.json` with `T_steady ≥ 40 × RTT_max`; all 6 protocols share the exact same `[T_steady, T_total]`.
- Staggered arrival: with last flow starting at `T_last_join`, `T_steady ≥ T_last_join + 15 s` and `T_total ≥ T_steady + 30 s`.
- Every flow uses the exact same denominator `ΔT`; truncated local sample windows for stalled/dropped flows are prohibited.

### 6.2 Unified Metrics (C / Python / ns-3 / CI)

For `N` started long flows with verified steady-window application bytes `ΔB_i` over bottleneck rate `C_mbps` (Mbps):

1. **Per-flow goodput, aggregate goodput, and utilization** (RFC 5166 §2.1.1, RFC 7928 §2.5, RFC 9743 §5.1.1):

```math
R_i = \frac{8 \cdot \Delta B_i}{\Delta T \cdot 10^6}, \qquad
R_{\text{tot}} = \sum_{i=1}^{N} R_i, \qquad
U = 100 \cdot \frac{R_{\text{tot}}}{C_{\text{mbps}}}
```

2. **Jain fairness index and min/max ratio** (RFC 5166 §2.3.1, RFC 9743 §5.1.4):

```math
J = \frac{\left(\sum_{i=1}^{N} R_i\right)^2}{N \sum_{i=1}^{N} R_i^2}, \qquad
\epsilon = \frac{\min_{1 \le i \le N} R_i}{\max_{1 \le i \le N} R_i}
```

   - `N` includes all started flows (including `R_i = 0` starved flows); if `R_tot = 0`, emit `null` (`N/A` in tables).
   - Report **starved flow count `zero_flows`**: count of flows with `R_i ≤ 1e-6 Mbps` (RFC 2914 §3.2).

3. **Wire amplification, offered amplification, and queue drop rate** (RFC 5166 §2.1.3, RFC 2914 §5):

```math
\mathrm{WireAmp} = \frac{\mathrm{TxBytes}_{\text{wire}}}{\mathrm{AppBytes}_{\text{delivered}}}, \qquad
\mathrm{OfferAmp} = \frac{\mathrm{TxBytes}_{\text{wire}} + \mathrm{QDropBytes}}{\mathrm{AppBytes}_{\text{delivered}}}
```

```math
\mathrm{QDrop\%} = 100 \cdot \frac{\mathrm{QDrops}}{\mathrm{TxPkts} + \mathrm{QDrops}}
```

   - Emit `null` when `AppBytes_delivered = 0`.

4. **Steady-state queueing delay & rate oscillation** (RFC 5166 §2.1.2 / §2.2.2, RFC 7928 §2.6):
   - `qdelay_p50 / p95 / p99` (ms): percentiles over packets dequeued at `t_deq ≥ T_steady`.
   - `mean_cov`: mean across flows of periodic steady-state throughput CoV (`std / mean`) sampled at `dt = clamp(10 × RTT_min, 100 ms, 1000 ms)`.

5. **Frequency-response transfer function (`M7` sinusoidal sweep)**:
   - Over the final `M ≥ 6` complete steady cycles, demodulate delivered rate `y(t)` against excitation `u(t) = B₀(1 + α sin(ωt))` (`ω = 2π / T_p`):

```math
H(j\omega) = \frac{\int_{T_{\text{steady}}}^{T_{\text{total}}} \bigl(y(t) - \bar{y}\bigr) e^{-j\omega t} \, dt}{\int_{T_{\text{steady}}}^{T_{\text{total}}} \bigl(u(t) - B_0\bigr) e^{-j\omega t} \, dt}
```

   - Report magnitude `|H(jω)|` (dB), phase lag `∠H(jω)` (deg), resonant peak `M_r = max |H(jω)|`, `-3 dB` tracking bandwidth `f_bw`, and steady-cycle `QDelay p95`.

### 6.3 Raw-Data Curve Plots, Bode & Step Response Outputs

Post-sweep analysis (`test/sweep/analyze_plot.py`) generates 7 raw-metric PNG curve figures and an Operating Limits table with zero composite scoring:

1. **Loss Robustness (`curve_p2_loss`)**: `0%` anchor + `0.10%–25.6%` log₂ loss axis showing side-by-side raw `Util%` (`160 ms` solid + full-RTT band), `QDelay p95 (ms)`, and `OfferAmp (x)`.
2. **Buffer Depth Sensitivity (`curve_p3_queue`)**: `0.125×–16×BDP` log₂ axis split by `0%` and `3.2%` loss for raw `Util%` and `QDelay p95 (ms)`.
3. **Bandwidth / BDP Scaling (`curve_p1_bw`)**: `10M–320M` (virtual up to `1.28 Gbps`), split by `0%` and `3.2%` loss.
4. **Multi-Flow Scaling & Fairness (`curve_p4_multiflow`)**: `1..256` flows (virtual up to `1024`), plotting aggregate `Util%` and `Jain` fairness index.
5. **Cross-Protocol Coexistence (`curve_m5_coex`)**: protocol share (%) vs. loss across `0.25× / 1× / 4× DropTail` and `FQ-CoDel`.
6. **Fourier Lock-In Bode Response (`curve_m7_bode`)**: split cleanly by `0%` vs. `3.2%` loss on a single `(RTT=80 ms, Q=1×BDP)` slice, reporting `|H(jω)| (dB)`, complex-mean phase lag (masked below `-20 dB`), and `QDelay p95 (ms)`.
7. **Step Transient Response (`curve_m8_step`) & Operating Limits**: `100M → 20M → 100M` delivery-rate traces vs. capacity, plus raw Operating Limits (`160 ms` loss where `Util < 50%`, peak `OfferAmp`, min `Jain`, split `M7 Bode`, and split `M8 Step-Up T80`).

---

## 7. Declarative Schema, Verdicts & Archival

### 7.1 `sweep_spec.json` Schema

CI/CD and `ns-3` share one declarative JSON schema separating `V` and `W` axes and generating `n^a` products automatically:

```json
{
  "spec_version": "SSCP-SWEEP-v2",
  "defaults": {
    "queue_unit_bytes": 1500,
    "simulated_timeout_ms": 36000000,
    "wall_timeout_s": 1200,
    "ns3_wall_timeout_s": 7200,
    "dedup_zero_loss_seed": true
  },
  "V": {
    "B_log": [10, 20, 40, 80, 160, 320],
    "d_log": [5, 7, 10, 14, 20, 28, 40, 57, 80, 113, 160],
    "Q_log": ["dt:0.125", "dt:0.25", "dt:0.5", "dt:1.0", "dt:2.0", "dt:4.0", "dt:8.0", "dt:16.0"],
    "L_log": [0, 0.1, 0.14, 0.2, 0.28, 0.4, 0.57, 0.8, 1.13, 1.6, 2.26, 3.2, 4.53, 6.4, 9.05, 12.8, 18.1, 25.6],
    "G_log": [0.8, 1.6, 3.2, 6.4, 12.8, 25.6],
    "F_sin": [2, 4, 8, 16, 32, 64]
  },
  "W": {
    "P": ["sscp-prob", "sscp-cubic", "sscp-aimd", "tcp-bbr", "tcp-cubic", "tcp-reno"],
    "P_intercont": ["sscp-prob", "sscp-cubic", "sscp-aimd", "tcp-bbr", "tcp-cubic", "tcp-reno", "kcp-nocc"],
    "S": [1, 7, 42]
  },
  "profiles": {
    "calibration": [],
    "quick": [],
    "scenarios": [],
    "ns3_quick": [],
    "ns3_full": [
      { "matrix": "P1", "scenario": "p1-bw-rtt", "protocols": "@W.P", "mbps": "@V.B_log", "delay_ms": "@V.d_oct", "loss_pct": [0, 3.2] },
      { "matrix": "P2", "scenario": "p2-loss-rtt", "protocols": "@W.P_intercont", "delay_ms": "@V.d_log", "loss_pct": "@V.L_log" }
    ]
  }
}
```

### 7.2 Five-State Verdicts, Paired Regression & Archives

| Verdict | Definition | Fails Pipeline |
|---|---|---|
| `PASS` | Clean exit, byte-verified payload, full steady window, zero resource leaks | No |
| `FAIL` | Payload corruption, assertion failure, crash, ASan/UBSan error, leak | Yes |
| `TIMEOUT` | Killed after `wall_timeout_s`; missing checks marked `UNKNOWN` (never misreported as checksum failure) | Yes |
| `INVALID` | Missing/malformed summary, incomplete window samples, premature peer disconnect, failed preflight | Yes |
| `SKIP` | Host lacks optional capability (e.g., non-root netns) | No |

- Performance changes are recorded objectively and never trigger correctness failures.
- Version/protocol deltas pair strictly by `(matrix, v_fwd, v_rev, W, seed)`; missing or timed-out cases are listed separately rather than subtracting medians across mismatched subsets.
- Every archive includes `manifest.json` (`spec_version`, `commit`, `parent_sha`, baselines, job status), `results.jsonl`, `summary.csv` / `sweep.csv`, `report.md` (P1–P4 & M1b–M8 tables + paired diffs + raw operating-limit tables), raw-data PNG curve / Bode / Step plots, and `repro_command` + logs for any non-PASS case.
- Any modification to `SSCP-SWEEP-v2` axes, windows, or metric formulas must bump `spec_version`.

---

# Part 2 — Platform Mapping

| Part 1 Specification | CI Virtual (`sscp_virtual`) | `ns-3.45` Cross-Protocol Lab | WAN Replay (`wan_baseline`) | Linux `netns` (`run_arena.py`) |
|---|---|---|---|---|
| **Protocol Set `W.P`** | `sscp-prob/cubic/aimd` | All 6 core + `kcp-nocc` | `sscp-prob/cubic/aimd` | All 6 core protocols |
| **L1 / Calibration** | 51 CTests + T1–T10 probes | C1–C5 physics gate | T1–T10 probes | `preflight()` + ping/ARP |
| **P1–P2 / M1b Scale & Loss** | `P1` up to `1.28 Gbps`, `P2` + `M1b` (`0–25.6%`) | Full `P1`, `P2`, `M1b` (`0–25.6%` i.i.d. & GE) | 48 real trans-Pacific traces (28 normal + 20 extreme) | LAN / WAN / R01 / R14 / R08 / R44 / R40 |
| **P3 / M2 Buffer & AQM** | `0.125×–16×BDP` DropTail | `0.125×–16×BDP` DropTail + lossy FQ-CoDel / PIE | S1 shallow / R25 deep | S1 shallow / R25 deep |
| **M3 Jitter & Policer** | Multi-flow jitter/reorder + Policer | `1..16F` stationary jitter/reorder + Policer | Measured wireless jitter + P1/P2 | R14 jitter + P1/P2 Policer |
| **P4 Concurrency Scaling** | `1..1024` flows (FIFO) | `1..256` flows (`0–12.8%`) | 16-flow benchmark (`M2_16f`) | `1..8` live flows |
| **M5 Coexistence** | Intra-SSCP mixed CC (`ctest`) | All 50/50 cross-stack pairs (`0–12.8%`, incl. `kcp-nocc`) | Same-CC reference | Live `prob vs cubic/bbr`, `sscp-cubic vs tcp-cubic` |
| **M6 Hetero-RTT & Reverse** | Independent `v_rev`; homo-RTT | `H × L(0–12.8%)` + independent `v_rev` | Independent measured traces | Bidirectional TBF/netem |
| **M7 Bode & M8 Step** | Continuous sinusoidal `B(t)` + `--bw-schedule` | Continuous sinusoidal `B(t)` + step/stagger (6 protocols) | — | — |
