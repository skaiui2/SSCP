# SSCP Testing and Reproduction Guide

[测试说明 (中文)](../docs/中文/测试说明.md) · [User Guide](../docs/English/UserGuide.md) · [Transport Tuning](../docs/English/TransportTuning.md) · [README](../README.md)

This guide covers SSCP's automated tests, network impairment benchmarks, real-WAN dataset suite, GitHub Actions CI/CD pipelines, and jPlot trace visualization.

## Test Environments

| Environment | Purpose | Harness & Backend |
|---|---|---|
| **Deterministic Virtual Network** | Fast functional checks, recovery, pacing, and multi-environment sweeps without wall-clock wait | `sscp_virtual` + `vnet.c` + `sweep.py` |
| **Real Localhost UDP** | OS socket I/O, real-time scheduling, and bulk file integrity | `sscp_udp` + `run.py` |
| **Linux Network Namespaces** | Real kernel stack under `netem` rate/delay/loss impairments | `setup_sscp_netns.sh` + `ip netns` |
| **Real-WAN Trace Replay** | Replay of 10 curated trans-Pacific WAN traces + policer / FCT / 16-flow stress | `test/wan_baseline/` (`wan_bench.c`) |

## Building and Running Tests

### 1. Build Test Targets

```sh
cmake -S test -B test/build -DCMAKE_BUILD_TYPE=Release
cmake --build test/build -j
```

### 2. Run CTest Suites

19 registered CTest cases cover `virtual` (12) and `real` localhost UDP (7) tests across `AIMD`, `PROB`, and `CUBIC` (handshake loss/rescue, 0-RTT cookie fast handshake, lifecycle/close, OOO wrap, recovery, pacing, and integrity):

```sh
# Fast deterministic virtual suite (12 cases)
ctest --test-dir test/build -L virtual --output-on-failure

# Full suite including real UDP transfers (19 cases)
ctest --test-dir test/build --output-on-failure
```

### 3. Run Real UDP Transfers & Multi-Scenario Sweeps

```sh
# Paired 8 MiB localhost UDP transfer with checksum verification
python3 test/run.py test/build/sscp_udp --bytes 8388608 --out test/results/udp-test

# Virtual network scenario sweep (see test/virtual/network_sweep.json)
python3 test/virtual/sweep.py test/build/sscp_virtual \
  --config test/virtual/network_sweep.json --profile quick --cc both --out test/results/sweep
```

### 4. Run Real-WAN Dataset Baseline

```sh
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline
```

> **Note:** The 10 trans-Pacific traces in [`test/wan_baseline/`](wan_baseline/README.md) were harvested for the cross-continental WAN branch (`feat/sscp-relay-wan-v2`). The baseline `prob` controller on `main` was not designed for trans-continental high-loss wireless links; its `main` results serve purely as a neutral CI reference baseline.

### 5. Linux Netem Impairment Experiments

Set up client (`sscp-c`), router (`sscp-r`), and server (`sscp-s`) network namespaces:

```sh
# Configure: 5 Mbps rate, 50 ms one-way delay (100 ms RTT), 10% loss, 1000-packet queue limit
sudo bash setup_sscp_netns.sh setup 5mbit 50ms 10% 1000

# Terminal 1: Receiver (B)
sudo ip netns exec sscp-s test/build/sscp_udp B 10.0.2.1 104857600 aimd

# Terminal 2: Sender (A)
sudo ip netns exec sscp-c test/build/sscp_udp A 10.0.2.1 104857600 aimd

# Clean up topology
sudo bash setup_sscp_netns.sh teardown
```

## Trace Visualization with jPlot

SSCP transfers produce runtime event logs. Convert them into `.xpl` / `.tsg` files for interactive analysis:

```sh
python3 test/sscptrace.py test/results/udp-test -o test/results/udp-test/trace.xpl
java -jar jPlot.jar test/results/udp-test/trace.xpl
```

jPlot provides:
- Seamless timeline zooming and panning
- Visual separation of original sends and retransmissions
- Real-time tracking of `cwnd` growth and SRTT evolution

## Automated CI/CD Pipelines (GitHub Actions)

Two workflows run automatically on pushes and pull requests to `main` (and support manual `workflow_dispatch`):

| Workflow | Trigger / Scope | What It Verifies & Publishes |
|---|---|---|
| **SSCP transfer curves and network sweep** ([`.github/workflows/virtual-network.yml`](../.github/workflows/virtual-network.yml)) | `push` / `PR` (`main`), manual profile & CC selection | 1. Full CTest suite + **AddressSanitizer** virtual leak/memory checks.<br>2. **1 GiB** virtual & real Linux UDP transfers (`PROB`, `AIMD` & `CUBIC`).<br>3. 8-shard parallel `sweep.py` network matrix (`PROB`, `AIMD`, `CUBIC`) with automatic regression diff against the previous `main` workflow artifact (`network-report/sweep.csv`), published to Job Summary & downloadable artifacts (30-day retention). |
| **Real-WAN Dataset Baseline** ([`.github/workflows/wan-baseline.yml`](../.github/workflows/wan-baseline.yml)) | `push` / `PR` (`main`), manual CC / `strict_gate` | Builds at `-O3 -DNDEBUG`, runs the 22-case real trans-Pacific WAN + zero-buffer policer + mixed FCT + 16-flow convergence suite (`prob`, `cubic`, `aimd`) in `< 1 min`, automatically diffs all CCs against the previous `main` workflow artifact (`wan-baseline-report/results.json`), and publishes the Markdown scorecard & CSV/JSON artifacts (30-day retention). |
