# SSCP Testing and Reproduction Guide

[测试说明 (中文)](../docs/中文/测试说明.md) · [Evaluation Spec](../docs/English/EvaluationSpec.md) · [Simulation Network Model](../docs/English/SimulationNetworkModel.md) · [User Guide](../docs/English/UserGuide.md) · [Transport Tuning](../docs/English/TransportTuning.md) · [README](../README.md)

This guide covers SSCP's unit tests, unified deterministic virtual network experiments, real UDP / Linux `netns` cross-protocol coexistence, real-WAN dataset benchmarks, raw trace analysis, and GitHub Actions CI/CD pipelines.

## Test Layers & Environments

| Layer / Environment | Purpose | Harness & Backend |
|---|---|---|
| **Data-Structure & Protocol Unit Tests (`Unit`)** | Directly verify `lib/` primitives and core protocol mechanisms (RTO head retransmit under `flight > cwnd`, RFC 8985 RACK scaling/ceiling/decay, 16/RTT timestamp sampling, SACK omission, zero-window persist, send rollback, overlap drop, lifecycle & 32-bit wrap) | `test/lib.c` + `test/virtual/case_protocol.c` + `case_recovery.c` + `case_handshake.c` + `case_close.c` |
| **Unified Deterministic Virtual Network (`Virtual`)** | Single real transfer driver on the unified 1 µs `test/sim/` engine supporting single & `1..256` homogeneous-RTT multi-flow, byte/duration modes, loss, continuous uniform/exponential jitter, piecewise time-varying bandwidth (`--bw-schedule`), reordering, token-bucket policer, blackout, deterministic event record/replay (`fail.repro`), and opt-in raw CSV traces | `test/virtual/case_transfer.c` (`sscp_virtual`) + `test/sim/` (`trace.c`, `netlink.c`, `vnet.c`) + `sweep.py` + `sscptrace.py` |
| **Real UDP & Linux `netns` Arena (`UDP`)** | Real OS socket I/O, bulk file integrity, and 4-namespace pure leaf-qdisc coexistence across 77 dataset-grounded scenarios (`--profile full`) comparing `sscp:prob/cubic/aimd` against Linux TCP `cubic/bbr/reno` (1–8 flows) | `test/common/udp_main.c` (`sscp_udp`) + `run.py` + `test/netns/run_arena.py` |
| **Real-WAN Trace Replay (`WAN`)** | 33 curated trans-Pacific traces + 5 synthetic policer / shallow-buffer / mixed-FCT / 16-flow stress scenarios (38 total) on the same unified 1 µs `test/sim/` engine, with side-by-side historical version diff | `test/wan_baseline/` (`wan_bench.c` + `run_wan_baseline.py`) + `test/sim/` |

## Building and Running Tests

### 1. Build Test Targets

```sh
cmake -S test -B test/build -DCMAKE_BUILD_TYPE=Release
cmake --build test/build -j
```

Pass `-DSSCP_TEST_TICK_SCALE=1` to build with a 1 ms clock tick (default `1000`, i.e., 1 µs resolution).

### 2. Run CTest Suites (52 Registered Tests)

CTest registers **52 tests**: `lib` (6) + `virtual` (39: 9 `proto_*` unit tests, 4 handshake tests, close, recovery, deterministic replay verification, 11 single-flow transfer scenarios including continuous jitter & step-bandwidth, and 12 homogeneous-RTT multi-flow scenarios `transfer_mf_*` covering `2..256` flows) + `real` localhost UDP (7):

```sh
# Data-structure & protocol unit tests (15 cases)
ctest --test-dir test/build -L "lib|protocol" --output-on-failure

# Multi-flow transfer scenarios only (2..256 flows, 12 cases)
ctest --test-dir test/build -L "multiflow" --output-on-failure

# All deterministic suites (lib + virtual, 45 cases)
ctest --test-dir test/build -L "lib|virtual" --output-on-failure

# Full suite including real UDP transfers (52 cases)
ctest --test-dir test/build --output-on-failure
```

### 3. Unified Virtual Network Experiments & Sweeps

```sh
# Deduplicated network sweeps (quick = 102 cases [50.0% multi-flow], multiflow = 123 cases [87.8%],
# scenarios = 939 cases [56.2%], covering 1..256 homogeneous-RTT flows + jitter + step bandwidth)
python3 test/virtual/sweep.py test/build/sscp_virtual \
  --config test/virtual/network_sweep.json --profile quick --cc all --out test/results/sweep

# Heterogeneous multi-flow + zero-buffer policer + opt-in raw CSV trace
./test/build/sscp_virtual --flows 2 --cc-list prob,cubic --seconds 5 \
  --mbps 50 --delay-ms 20 --policer-burst 32768 --trace-dir test/results/trace

# Deterministic event recording & replay (failures automatically write fail.repro)
./test/build/sscp_virtual --bytes 2097152 --loss-ppm 5000 --seed 7 --record-events run.repro
./test/build/sscp_virtual --replay-events run.repro
```

### 4. Run Real-WAN Dataset Baseline & Cross-Version Comparison

```sh
# Default 38 scenarios x 3 CCs (114 runs) on current checkout
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline

# Side-by-side comparison against a historical ref (e.g. v4.0) using the same harness
git worktree add baseline-src v4.0
python3 test/wan_baseline/run_wan_baseline.py --sscp-dir baseline-src --out build-wan-base
python3 test/wan_baseline/run_wan_baseline.py --baseline build-wan-base/results.json --baseline-label v4.0 --out build-wan-cur
```

> **Note:** The 33 curated intercontinental traces plus 5 synthetic policer/concurrency checks (38 scenarios total) in [`test/wan_baseline/`](wan_baseline/README.md) serve as a deterministic real-WAN CI reference benchmark across `prob`, `cubic`, and `aimd`.

### 5. Real UDP & Linux `netns` Coexistence Arena

```sh
# Paired 8 MiB localhost UDP transfer with checksum verification
python3 test/run.py test/build/sscp_udp --bytes 8388608 --out test/results/udp-test

# List Linux netns scenarios (core = 10 smoke cases; full = 77 dataset-grounded cases across 10 groups)
python3 test/netns/run_arena.py test/build/sscp_udp --profile full --list

# 4-namespace pure leaf-qdisc (fq / tbf|police / netem) coexistence:
# sscp:prob/cubic/aimd vs Linux kernel tcp:cubic/bbr/reno (1..8 flows; LAN/WAN/R01/R14/R08/R44/R40/P1/S1/R25)
sudo python3 test/netns/run_arena.py test/build/sscp_udp --profile full --out test/results/arena
```

## Raw Trace Analysis & jPlot Visualization

When `--trace-dir` is enabled on `sscp_virtual`, it emits three raw fact tables (`packets.csv`, `state.csv`, `delivery.csv`). `sscptrace.py` computes unified metrics matching C output and exports per-flow sender-perspective `.xpl` traces (DATA tx + ACK rx):

```sh
# Compute Goodput, Jain, Wire Amplification, SRTT percentiles, and Max Stall
python3 test/sscptrace.py test/results/trace --analyze

# Export per-flow .xpl trace and inspect interactively in jPlot
python3 test/sscptrace.py test/results/trace --flow 0 -o test/results/trace/flow0.xpl
java -jar jPlot.jar test/results/trace/flow0.xpl
```

## Automated CI/CD Pipeline (GitHub Actions)

All verification suites and benchmarks are unified into a **single workflow**, [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) (**SSCP CI**), giving **1 Commit = 1 Action Run = 1 Unified Version Archive** (`sscp-version-<short_sha>`, retained for 90 days). Every `push` to `main`, `PR`, daily 02:00 UTC schedule, and manual run executes the full pipeline without cancelling prior commits. Performance changes are strictly observational; only protocol correctness, memory safety, or invalid test environments fail CI:

| Module (`job`) | What It Verifies & Publishes |
|---|---|
| **`verify`** | GCC 1 µs full CTest (52), GCC 1 ms clock suite (45), **ASan + UBSan** across `lib`, `virtual`, and real UDP (`udp_transfer`, `udp_prob`, `udp_prob-prob`, 48), and **Clang** compatibility build & protocol suite (21); all four checks run to completion before gating. |
| **`coverage`** | Full CTest (52) + 102-case Quick sweep + 1 ms replays reporting line, function, and branch coverage for `sscp.c` and `lib/` (≥90% core line target). |
| **`wan-baseline`** | 11 simulator invariant checks (T1–T11) + 38-scenario × 3-CC (114 runs) WAN benchmark with automatic diff; manual `baseline_ref` (e.g. `v4.0`) runs same-harness side-by-side version comparison. |
| **`quick-sweep`** | Deduplicated 102-case Quick virtual network sweep (single + `1..256` multi-flow + jitter + step bandwidth) with previous-run diff. |
| **`sweep`** (8 shards) | Parallel 939-case full virtual network sweep (`scenarios`; configurable `profile` including `multiflow`, and `cc`), merged and diffed against history in `summary`. |
| **`scale-stress`** | **1 GiB** virtual & real Linux UDP transfers (`PROB`, `AIMD`, `CUBIC`) plus `8/16/64/128/256`-flow fairness, mixed `prob/cubic` 4-flow, 8-flow 1% loss, 4-flow policer, high reorder/loss, and 3 s blackout checks. |
| **`netns-arena`** | 4-ns Linux `netns` `--profile full` (77 dataset-grounded scenarios across 10 groups) comparing `sscp:prob/cubic/aimd` against kernel TCP `cubic/bbr/reno` (1–8 flows). |
| **`summary`** (final fan-in) | Merges all module outputs and 8 sweep shards into one 90-day version archive `sscp-version-<short_sha>` (with `manifest.json` and all reports/CSV/JSON) and publishes one consolidated Step Summary. |

> **Manual fast mode:** Dispatching `ci.yml` with `scope: fast` runs `verify`, `coverage`, `wan-baseline`, `quick-sweep`, and `summary`; the default `scope: full` runs all 7 parallel modules.
