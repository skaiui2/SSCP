# SSCP (Simple Stream Control Protocol)

[中文说明](docs/中文/README中文.md)

**SSCP** is a compact, zero-dependency, high-performance TCP-like reliable stream transport stack in clean C. It runs over UDP, wireless, serial, or any unreliable packet link, with pluggable `CUBIC`, `Reno`, and custom `SSCP-PROB` congestion control. Powered by **SSCP-PROB** (which separates random loss from true congestion) and **budget pacing**, it delivers high throughput, low latency, low retransmission overhead, and multi-flow fairness on lossy intercontinental links.

## Motivation

**Packet loss is not congestion. Neither is turning congestion control off.**

On lossy intercontinental links, loss-based TCP (AIMD/CUBIC) mistakes random packet loss for a full queue and collapses. Brute-force UDP protocols go to the opposite extreme — disabling congestion control and flooding the link with retransmissions, wasting bandwidth and blowing up latency.

## Where `SSCP-PROB` Excels

- **Lossy, high-RTT WAN & wireless links**: Separates exogenous random/burst loss from true queue buildup, maintaining high utilization where loss-based TCP collapses.
- **Low latency & anti-bufferbloat**: Uses online self-attributed queuing delay (Form B) rather than filling bottleneck buffers, keeping queuing delay bounded even behind deep DropTail queues.
- **Wire efficiency without blind flooding**: Preserves true congestion control with paced, selective RACK-TLP recovery—avoiding the bandwidth waste and queue blowup of no-CC UDP stacks.
- **Policer safety & multi-flow fairness**: A noise-gated marginal loss derivative (`K = (W/(1-p))·(dp/dW)`) yields cleanly on zero-buffer policers and shallow queues while budget pacing keeps concurrent flows balanced.
- **Zero tuning, zero dependencies**: One parameter set across LAN, cellular, and intercontinental paths in pure C (tested from daily production Linux deployments down to an STM32F103C8T6 MCU in [skaiui2/lttit](https://github.com/skaiui2/lttit)).

## Benchmarks & Verification

Rather than embedding point-in-time numbers here, every push runs an automated evaluation suite in GitHub Actions (`.github/workflows/ci.yml`) and archives full reports and raw curves:

- **Cross-Protocol `ns-3.45` & Virtual Sweeps (`SSCP-SWEEP-v2`)**: Unified `log₂` steady-state curves, AQM/policer tests, multi-flow scaling, coexistence, sinusoidal Bode tracking, and step-response benchmarks comparing `SSCP-PROB/CUBIC/AIMD` against `TCP BBR/CUBIC/Reno` — see [Evaluation Specification](docs/English/EvaluationSpec.md) and [Testing & CI/CD Guide](test/README.md).
- **Real-WAN Trace Replay**: Deterministic replay over curated trans-Pacific broadband and multi-access wireless traces with automatic commit-to-commit regression diffs — see [`test/wan_baseline/`](test/wan_baseline/README.md) and [Simulation Network Model](docs/English/SimulationNetworkModel.md).
- **Real OS & Live Network Validation**: End-to-end Linux `netns` (`fq` / `tbf` / `netem`) coexistence against kernel TCP, ASan/UBSan + coverage checks, and archived live trans-Pacific comparisons against KCP ([`docs/benchmarks/`](docs/benchmarks/wan-1gib-20270101/summary.csv)).

## Features

- Reliable, ordered byte stream over any packet transport (`struct sscp_transport_class`)
- Cumulative ACKs + optional dynamic packet-bitmap SACK (0 B overhead when loss-free)
- RFC 8985 RACK-TLP loss detection, out-of-order reassembly, and unified paced retransmission
- Receiver flow control, dynamic RTT/RTO, 1-RTT & 0-RTT cookie handshake, graceful `FIN` close
- Pluggable congestion control: `SSCP-PROB` (default), `CUBIC` (RFC 9438 + HyStart), and `AIMD`
- `cwnd / RTT` persistent-slot budget pacing with scheduler-debt smoothing, plus `sscp_timer_next()` for `poll`/`epoll`/`kqueue`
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
- **Pacing**: Schedules packets at `cwnd / RTT` intervals, preserves the tail pacing slot across idle gaps, and smoothly amortizes OS wake-up lateness via scheduler-debt compression (`h* = h · R / (R + d)`).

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
