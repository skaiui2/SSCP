# SSCP (Simple Stream Control Protocol)

[中文说明](docs/中文/README中文.md)

**SSCP** is a compact, zero-dependency, high-performance TCP-like reliable stream transport stack in clean C. It runs over UDP, wireless, serial, or any unreliable packet link, with pluggable `CUBIC`, `Reno`, and custom `SSCP-PROB` congestion control. Powered by **SSCP-PROB** (which separates random loss from true congestion) and **budget pacing**, it delivers high throughput, low latency, low retransmission overhead, and multi-flow fairness on lossy intercontinental links.

## Motivation

**Packet loss is not congestion. Neither is turning congestion control off.**

On lossy intercontinental links, loss-based TCP (AIMD/CUBIC) mistakes random packet loss for a full queue and collapses. Brute-force UDP protocols go to the opposite extreme — disabling congestion control and flooding the link with retransmissions, wasting bandwidth and blowing up latency.

## Validation & Real-World Use

- **Daily Real-World Use**: Used daily by the author as a long-running intercontinental reliable transport over consumer broadband and multi-access wireless links, carrying tens of thousands of real concurrent streams and multi-gigabyte workloads without crashes or leaks.
- **Real WAN Corpus & CI**: Continuously tested against recorded long-distance WAN and multi-access wireless traces (clean links, wireless jitter, uplink stalls, high random/burst loss, bufferbloat, route changes) in GitHub Actions ([`test/wan_baseline/`](test/wan_baseline/README.md)), diffing `prob`, `cubic`, and `aimd` on every push.
- **Stress & Multi-Flow Suites**: Verified in deterministic virtual networks and Linux `netns`/`netem` across 1 GiB transfers, ASan/UBSan, zero-buffer policers, shallow queues, mixed long/short flows, and up to 256 concurrent flows.
- **Portability Example (MCU)**: Early prototypes also ran on an STM32F103C8T6 (20 KB SRAM) for inter-node data transfer in [skaiui2/lttit](https://github.com/skaiui2/lttit) (a dynamically programmable distributed real-time operating system).

### Real-World Trans-Pacific Benchmark (SSCP-PROB vs mKCP)

Measured over a live trans-Pacific consumer-broadband-to-cloud path (~180 ms base RTT) using daily default authenticated/encrypted UDP configurations on both stacks, with kernel-level UDP byte accounting (`iptables`) for exact wire amplification:

![Trans-Pacific Real-WAN Benchmark: SSCP-PROB vs mKCP](docs/benchmarks/wan-1gib-20270101/fig_wan_1gib_sscp_vs_mkcp.png)

| Workload | Protocol | Goodput (Mbps) | Duration (s) | Jain Fairness | Primary UDP Amp | Bidir Wire Bytes | Raw Time-Series CSV |
|---|---|---:|---:|---:|---:|---:|---|
| **1F Uplink (100 MiB)** | **SSCP-PROB** | **36.28** | **23.1** | 1.000 | **1.14×** | **123.4 MB** (`1.18×`) | [`sscp_1f_ul_100mib.csv`](docs/benchmarks/wan-1gib-20270101/sscp_1f_ul_100mib.csv) |
| **1F Uplink (100 MiB)** | mKCP | 13.63 | 61.5 | 1.000 | 2.47× | 260.5 MB (`2.48×`) | [`mkcp_1f_ul_100mib.csv`](docs/benchmarks/wan-1gib-20270101/mkcp_1f_ul_100mib.csv) |
| **1F Downlink (100 MiB)** | **SSCP-PROB** | **42.41** | **19.8** | 1.000 | 1.49× | 168.0 MB (`1.60×`) | [`sscp_1f_dl_100mib.csv`](docs/benchmarks/wan-1gib-20270101/sscp_1f_dl_100mib.csv) |
| **1F Downlink (100 MiB)** | mKCP | 35.07 | 23.9 | 1.000 | **1.48×** | **157.0 MB** (`1.50×`) | [`mkcp_1f_dl_100mib.csv`](docs/benchmarks/wan-1gib-20270101/mkcp_1f_dl_100mib.csv) |
| **4F Uplink (1 GiB)** | **SSCP-PROB** | **38.19** | **224.9** | **0.9985** | **1.13×** | **1.24 GB** (`1.16×`) | [`sscp_4f_ul_1gib.csv`](docs/benchmarks/wan-1gib-20270101/sscp_4f_ul_1gib.csv) |
| **4F Uplink (1 GiB)** | mKCP | 17.84 | 481.4 | 0.9305 | 2.50× | 2.70 GB (`2.51×`) | [`mkcp_4f_ul_1gib.csv`](docs/benchmarks/wan-1gib-20270101/mkcp_4f_ul_1gib.csv) |
| **4F Downlink (1 GiB)** | **SSCP-PROB** | **131.59** | **65.3** | **1.0000** | **1.52×** | **1.74 GB** (`1.62×`) | [`sscp_4f_dl_1gib.csv`](docs/benchmarks/wan-1gib-20270101/sscp_4f_dl_1gib.csv) |
| **4F Downlink (1 GiB)** | mKCP | 101.01 | 85.0 | 0.9783 | 1.73× | 1.87 GB (`1.75×`) | [`mkcp_4f_dl_1gib.csv`](docs/benchmarks/wan-1gib-20270101/mkcp_4f_dl_1gib.csv) |

Across the combined **2 GiB** 4-flow transfers (1 GiB UL + 1 GiB DL), **SSCP-PROB** finishes **1.95× faster** (`290.2 s` vs `566.5 s`) while consuming **34.7% less bidirectional wire traffic** (`2.98 GB` / `1.39×` vs `4.57 GB` / `2.13×`), with all four 256 MiB downlink flows completing within `0.75 s` of each other (`64.5–65.3 s`, `0 s` stall, `Jain = 1.0000`). Full summary CSV: [`docs/benchmarks/wan-1gib-20270101/summary.csv`](docs/benchmarks/wan-1gib-20270101/summary.csv).

## Features

- Reliable, ordered byte stream over any packet transport (`struct sscp_transport_class`)
- Cumulative ACKs + optional dynamic packet-bitmap SACK (0 B overhead when loss-free)
- RFC 8985 RACK-TLP loss detection, out-of-order reassembly, and unified paced retransmission
- Receiver flow control, dynamic RTT/RTO, 1-RTT & 0-RTT cookie handshake, graceful `FIN` close
- Pluggable congestion control: `SSCP-PROB` (default), `CUBIC` (RFC 9438 + HyStart), and `AIMD`
- `cwnd / RTT` persistent-slot budget pacing and `sscp_timer_next()` for `poll`/`epoll`/`kqueue`
- Clean C/C++ header (`extern "C"`, `SSCP_`-prefixed macros), zero external dependencies, easy to embed and deploy

## Connection State Machine

```mermaid
stateDiagram-v2
    [*] --> CLOSED
    CLOSED --> SYN_SENT: send CONNECT (1-RTT / 0-RTT cookie)
    CLOSED --> SYN_RECV: receive CONNECT / send CONNECT_ACK
    CLOSED --> ESTABLISHED: receive valid-cookie CONNECT / send CONNECT_ACK
    SYN_SENT --> ESTABLISHED: receive CONNECT_ACK / send ACK
    SYN_RECV --> ESTABLISHED: receive ACK or DATA
    ESTABLISHED --> ESTABLISHED: DATA / ACK / SACK
    ESTABLISHED --> FIN_WAIT: active close / send FIN+ACK
    ESTABLISHED --> LAST_ACK: receive FIN+ACK / send ACK+FIN
    FIN_WAIT --> CLOSED: receive FIN+ACK / send ACK
    LAST_ACK --> CLOSED: receive ACK
    FIN_WAIT --> FIN_WAIT: FIN timeout / retransmit
    LAST_ACK --> LAST_ACK: FIN timeout / retransmit
```

## Congestion Control and Pacing

- **SSCP-PROB**: Combines online self-attributed queuing delay (Form B) with a noise-gated marginal loss derivative `K = (W/(1-p))*(dp/dW)` and a 35% extreme-loss backstop — immune to constant random loss while yielding fairly on shallow queues and policers.
- **CUBIC**: RFC 9438 cubic growth with jitter-tolerant HyStart slow-start exit.
- **AIMD**: Classic additive-increase / multiplicative-decrease baseline.
- **Pacing**: Schedules packets at `cwnd / RTT` intervals and preserves the tail pacing slot across idle gaps.

## Quick Start

### 1. Build the Library and Minimal UDP Example

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Try the minimal POSIX `poll()` example ([`examples/udp_echo.c`](examples/udp_echo.c)):

```sh
# Terminal 1 (Server):
./build/sscp_udp_echo server 9000

# Terminal 2 (Client):
./build/sscp_udp_echo client 127.0.0.1 9000 "hello sscp"
```

### 2. Run the Test Suite

```sh
cmake -S test -B test/build -DCMAKE_BUILD_TYPE=Release
cmake --build test/build -j

# Library & virtual network tests
ctest --test-dir test/build -L "lib|virtual" --output-on-failure

# Localhost UDP transfer
python3 test/run.py test/build/sscp_udp --bytes 8388608 --out test/results/udp-test
```

### 3. Linux Namespace Impairment Test

```sh
# 5 Mbps, 50 ms one-way delay (100 ms RTT), 10% random loss
sudo bash setup_sscp_netns.sh setup 5mbit 50ms 10% 1000

# Terminal 1 (Receiver B):
sudo ip netns exec sscp-s test/build/sscp_udp B 10.0.2.1 104857600 prob

# Terminal 2 (Sender A):
sudo ip netns exec sscp-c test/build/sscp_udp A 10.0.2.1 104857600 prob

# Teardown
sudo bash setup_sscp_netns.sh teardown
```

### 4. Trace Visualization with jPlot

jPlot was recommended by Sebastian Moeller and is a fantastic tool. I ran into lots of trouble using classic xplot, so I strongly recommend everyone use jPlot!

```sh
python3 test/sscptrace.py test/results/udp-test -o test/results/udp-test/trace.xpl
java -jar jPlot.jar test/results/udp-test/trace.xpl
```

### 5. Real-WAN CI Baseline

```sh
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline
```

> **Note:** GitHub Actions runs [`test/wan_baseline/`](test/wan_baseline/README.md) with `-O3 -DNDEBUG` and diffs `prob`, `cubic`, and `aimd` against the previous `main` run.

## Documentation

- User Guide (English): [docs/English/UserGuide.md](docs/English/UserGuide.md)
- 使用手册 (中文): [docs/中文/使用手册.md](docs/中文/使用手册.md)
- Transport Tuning (English): [docs/English/TransportTuning.md](docs/English/TransportTuning.md)
- 参数调优与传输机制 (中文): [docs/中文/参数调优与传输机制.md](docs/中文/参数调优与传输机制.md)
- Evaluation Specification (English): [docs/English/EvaluationSpec.md](docs/English/EvaluationSpec.md)
- 稳态评测规范 (中文): [docs/中文/评测规范.md](docs/中文/评测规范.md)
- Simulation Network Model (English): [docs/English/SimulationNetworkModel.md](docs/English/SimulationNetworkModel.md)
- 仿真网络模型 (中文): [docs/中文/仿真网络模型.md](docs/中文/仿真网络模型.md)
- Testing & CI/CD Guide (English): [test/README.md](test/README.md)
- 测试与 CI/CD 说明 (中文): [docs/中文/测试说明.md](docs/中文/测试说明.md)
- README (中文): [docs/中文/README中文.md](docs/中文/README中文.md)

## Contributing

Issues, benchmarks, deployments, and pull requests are welcome.

## License

SSCP is released under the [MIT License](./LICENSE).
