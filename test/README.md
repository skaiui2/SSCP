# SSCP Testing and Reproduction Guide

[测试说明 (中文)](../docs/中文/测试说明.md) · [Evaluation Spec](../docs/English/EvaluationSpec.md) · [Simulation Network Model](../docs/English/SimulationNetworkModel.md) · [User Guide](../docs/English/UserGuide.md) · [Transport Tuning](../docs/English/TransportTuning.md) · [README](../README.md)

This guide covers SSCP's unit tests, white-box virtual network sweeps, `ns-3.45` cross-protocol benchmarks (including optional `kcp-nocc` intercontinental comparison), real UDP / Linux `netns` coexistence, real-WAN trace replay, **pure raw-data curve plots / M7 Bode / M8 Step response**, and GitHub Actions CI/CD. All sweeps follow [`SSCP-SWEEP-v2`](../docs/English/EvaluationSpec.md) via the single declarative configuration [`test/sweep/sweep_spec.json`](sweep/sweep_spec.json) and unified runner [`test/sweep/run_sweep.py`](sweep/run_sweep.py).

## Test Layers & Environments

| Layer / Environment | Purpose | Harness & Backend |
|---|---|---|
| **L1 Mechanism Unit Tests (`Unit`)** | Verify `lib/` primitives and core protocol invariants (RTO head retransmit, RFC 8985 RACK scaling/decay, 16/RTT timestamp sampling, SACK omission, zero-window persist, send rollback, overlap drop, lifecycle, 32-bit wrap & pacing debt) | `test/lib.c` + `test/virtual/case_protocol.c` + `case_recovery.c` + `case_handshake.c` + `case_close.c` |
| **L2a White-Box Virtual Sweeps (`Virtual`)** | High-density `SSCP-SWEEP-v2` sweeps across SSCP's 3 CCs (`prob/cubic/aimd`) on the 1 µs `test/sim/` engine (`0–25.6%` i.i.d./GE loss, `1..1024` flows, jitter/OOO, policer, reverse impairments, M7 sinusoidal Bode, M8 step) with per-case `core_live == 0`, `flight` conservation, and exact RTO checks | `test/virtual/case_transfer.c` (`sscp_virtual`) + `test/sweep/run_sweep.py --backend virtual` + `test/sweep/sweep_spec.json` |
| **L2b `ns-3.45` Cross-Protocol Baseline (`ns-3`)** | Head-to-head evaluation of `sscp-prob/cubic/aimd` vs native `tcp-bbr/cubic/reno` and intercontinental `kcp-nocc`, enforcing Step-0 C1–C5 physical calibration, `FQ-CoDel`/`PIE` AQM, 50/50 coexistence, hetero-RTT, jitter/policer, M7 Bode, and M8 step | `test/ns3/` (`sscp_ns3_bench`) + `test/sweep/run_sweep.py --backend ns3` + `test/sweep/analyze_plot.py` |
| **L3 Real-WAN Trace Replay (`WAN`)** | 48 curated trans-Pacific traces (28 normal-everyday primary + 20 extreme/anomaly reference) + 5 synthetic policer/concurrency scenarios (53 total) on the same 1 µs `test/sim/` engine with side-by-side historical version diff | `test/wan_baseline/` (`wan_bench.c` + `run_wan_baseline.py`) |
| **L4 Real UDP & Linux `netns` (`UDP`)** | Real OS socket I/O, 1 GiB file integrity, and 4-namespace pure leaf-qdisc coexistence across 77 dataset-grounded scenarios against real Linux kernel TCP | `test/common/udp_main.c` (`sscp_udp`) + `test/run.py` + `test/netns/run_arena.py` |

## Building and Running Tests

### 1. Default Build (Zero External Dependencies)

```sh
cmake -S test -B test/build -DCMAKE_BUILD_TYPE=Release
cmake --build test/build -j
```

`-DSSCP_ENABLE_NS3` defaults to `OFF`, so standard builds require neither `ns-3` nor `KCP`. Pass `-DSSCP_TEST_TICK_SCALE=1` to test with a 1 ms clock tick (default `1000`, i.e., 1 µs).

### 2. Optional `ns-3.45` Cross-Protocol Benchmark Build (with optional `kcp-nocc`)

```sh
cmake -S test -B test/build-ns3 -DCMAKE_BUILD_TYPE=Release \
  -DSSCP_ENABLE_NS3=ON \
  -DCMAKE_PREFIX_PATH=/path/to/ns3-3.45-sdk \
  -DSSCP_KCP_DIR=/path/to/kcp
cmake --build test/build-ns3 --target sscp_ns3_bench -j
```

Only 5 minimal `ns-3.45` modules are required (`core`, `network`, `internet`, `point-to-point`, `traffic-control`). Omit `-DSSCP_KCP_DIR` to build without `kcp-nocc`.

### 3. Run CTest Suites (51 Registered Tests)

```sh
# Data-structure & protocol unit tests (6 + 10 = 16 cases)
ctest --test-dir test/build -L "lib|protocol" --output-on-failure

# Multi-flow transfer scenarios only (2..256 flows, 12 cases)
ctest --test-dir test/build -L "multiflow" --output-on-failure

# All deterministic suites (lib + virtual, 45 cases)
ctest --test-dir test/build -L "lib|virtual" --output-on-failure

# Full suite including real UDP transfers (51 cases)
ctest --test-dir test/build --output-on-failure
```

### 4. `SSCP-SWEEP-v2` Unified `log₂` Steady-State Sweeps (`sscp_virtual` & `ns-3`)

```sh
# Inspect expanded profile sizes (quick=192, scenarios=2232, calibration=19, ns3_quick=846, ns3_full=4669)
python3 test/sweep/spec_loader.py --profile ns3_quick --backend ns3
python3 test/sweep/spec_loader.py --profile quick --backend virtual

# White-box virtual sweep (SSCP 3 CCs + steady window + raw-data curves / M7 Bode / M8 Step)
python3 test/sweep/run_sweep.py test/build/sscp_virtual \
  --backend virtual --profile quick --cc all --jobs 4 --out test/results/sweep

# ns-3 Step-0 Physical Calibration Gate (C1-C5, 19 cases)
python3 test/sweep/run_sweep.py test/build-ns3/ns3/sscp_ns3_bench \
  --backend ns3 --profile calibration --check-calibration --jobs 2 --out test/results/ns3-cal

# ns-3 cross-protocol quick matrix (846 cases covering P2/P3/P4 log2 curves + M2-M8 + kcp-nocc)
python3 test/sweep/run_sweep.py test/build-ns3/ns3/sscp_ns3_bench \
  --backend ns3 --profile ns3_quick --jobs 2 --out test/results/ns3-quick

# Single-case micro-debugging (--pcap for Wireshark in ns-3, or --trace-dir for jPlot in sscp_virtual)
./test/build-ns3/ns3/sscp_ns3_bench --mode=sscp-prob --mbps=50 --rtt=180 --loss=14 --duration=30 --steady=10 --pcap=debug
./test/build/sscp_virtual --bytes 2097152 --loss-ppm 5000 --seed 7 --trace-dir test/results/trace
```

### 5. Real-WAN Trace Replay & Linux `netns` Coexistence

```sh
# 53 scenarios x 3 CCs (159 runs) real-WAN benchmark (28 normal primary first)
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline

# Side-by-side comparison against a historical ref (e.g. v4.0)
git worktree add baseline-src v4.0
python3 test/wan_baseline/run_wan_baseline.py --sscp-dir baseline-src --out build-wan-base
python3 test/wan_baseline/run_wan_baseline.py --baseline build-wan-base/results.json --baseline-label v4.0 --out build-wan-cur

# 4-namespace pure leaf-qdisc (fq / tbf|police / netem) real kernel TCP cross-check (77 cases)
sudo python3 test/netns/run_arena.py test/build/sscp_udp --profile full --out test/results/arena
```

## Raw Trace Analysis & Visualization

- **Packet-level jPlot traces**: `sscp_virtual --trace-dir` writes `packets.csv`, `state.csv`, and `delivery.csv`, analyzed and exported to `.xpl` by `test/sscptrace.py` (and optionally sliced by `test/slice_xpl.py` for large traces).
- **Raw-Data Curve Plots, M7 Bode & M8 Step Response**: `test/sweep/analyze_plot.py` processes `summary.csv` / `sweep.csv` / `results.jsonl` to emit pure raw-metric PNG curves (`curve_p1_bw`, `curve_p2_loss`, `curve_p3_queue`, `curve_p4_multiflow`, `curve_m5_coex`, `curve_m7_bode`, `curve_m8_step`), raw operating-limit tables (zero composite scoring), and strictly paired regression tables.

## Automated CI/CD Pipeline (GitHub Actions)

All verification and benchmarks are unified in [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) (**SSCP CI**), giving **1 Commit = 1 Action Run = 1 Unified 90-Day Archive** (`sscp-version-<short_sha>`, tagged with `spec_version: SSCP-SWEEP-v2`). Every `push`/`PR` and daily schedule (`18:00 UTC` / 02:00 CST) runs the complete suite including `ns3_full`:

| Module (`job`) | Trigger | What It Verifies & Publishes |
|---|---|---|
| **`verify`** | Every push / PR / schedule | GCC 1 µs (51), GCC 1 ms (45), ASan+UBSan (48), Clang (22). |
| **`coverage`** | Every push / PR / schedule | 51 CTests + `SSCP-SWEEP-v2` `quick` (192) + 1 ms replays reporting `sscp.c`/`lib/` coverage. |
| **`wan-baseline`** | Every push / PR / schedule | T1–T10 invariants + 53 × 3 (159) real-WAN runs (28 normal primary + 20 extreme + 5 safety), with optional `baseline_ref` side-by-side diff. |
| **`quick-sweep`** | Manual `scope: fast` | `SSCP-SWEEP-v2` `quick` white-box virtual sweep (192 cases, incl. M8 step) when full `sweep` is skipped. |
| **`sweep`** (8 shards) | Every push / PR / schedule (`scope: full`) | `SSCP-SWEEP-v2` `scenarios` full white-box virtual sweep (2,232 cases: `P1–P4` up to `1.28 Gbps` / `1024` flows, 3-seed GE/jitter, policer, M7 Bode, M8 step). |
| **`scale-stress`** | Every push / PR / schedule (`scope: full`) | 1 GiB virtual & real Linux UDP transfers (3 CCs) plus multi-flow/policer/blackout stress checks. |
| **`netns-arena`** | Every push / PR / schedule (`scope: full`) | 4-ns Linux `netns` `--profile full` (77 cases) against real Linux kernel TCP. |
| **`ns3-sdk`** | Every push / PR / schedule | Cached minimal 5-module `ns-3.45` SDK + `KCP`, compiles `sscp_ns3_bench` once for shard reuse, and enforces **Step-0 C1–C5 calibration gate (19 cases)**. |
| **`ns3-sweep`** (12 shards default / 6 quick) | Every push / PR / schedule (`scope: full`) | Complete `SSCP-SWEEP-v2` `ns3_full` half-octave `log₂` matrix (4,669 cases across `P1–P4` and `M1b–M8`, 3 seeds on GE/jitter/M8), or `ns3_quick` (846 cases) when `ns3_profile: quick`. |
| **`summary`** | Final fan-in | Merges all shards, renders raw-data PNG curves / Bode / Step plots, computes strictly paired diffs, and publishes `sscp-version-<short_sha>` (90 days). |

> **Manual controls:** `workflow_dispatch` supports `scope: [full, fast]`, `profile: [scenarios, multiflow, quick]`, `ns3_profile: [auto, full, quick, none]`, `cc`, and `baseline_ref`.
