# SSCP (Simple Stream Control Protocol)

[中文说明](docs/中文/README中文.md)

SSCP is a compact, stream-oriented reliable transport protocol implemented over UDP in clean C. It provides reliable delivery, flow control, connection management, congestion control, and pacing without depending on kernel TCP or external libraries.

## Motivation

Why did I start this project? Sometimes it begins with a tiny spark of an idea, and looking back, you've already walked a very long way.

Initially, I just felt that TCP was way too bloated, and mechanisms like AIMD relying purely on packet loss as a congestion signal were very bad. I believed I could do better, so I started my research into network transport protocols, hahaha! Maybe I won't end up designing a better protocol, but the exploration itself is the real fun! Hhha, just for fun!

## Real-World Deployments & Experimental Validation

SSCP is strictly decoupled from underlying packet transports and has been battle-tested across constrained microcontrollers, continuous trans-Pacific daily use, and automated high-intensity stress suites:

- **Microcontrollers**: In an early prototype, I ported the protocol to an STM32F103C8T6 MCU with only 20 KB of SRAM. To be completely candid, running a full streaming protocol with window control and retransmission state machines on an MCU is complete overkill ("using a sledgehammer to crack a nut"). But I just wanted to see if it could even run. Surprisingly, it ran remarkably well—not only could it run, but it could even run the operating system and programming language I wrote. Later, I used it directly for data transfer in another of my microcontroller distributed projects, where it performed smoothly.
- **Continuous Trans-Pacific Daily Dogfooding (`feat/sscp-relay-wan-v2` branch)**: Beyond one-off 100 MB file transfers, SSCP runs continuously as the underlying reliable transport for a long-lived encrypted tunnel between multi-access local networks in China (5G USB, home Wi-Fi, office Wi-Fi, mobile hotspot) and a US public server, **directly carrying the author's daily development, Git sync, interactive terminal, and remote-work traffic**. Across thousands of live concurrent flows and hundreds of megabytes to gigabytes of real traffic, field audits measured downlink wire efficiency down to `1.07×` and live dual-flow goodput exceeding `100 Mbps`.
- **8-Day Multi-Access WAN Measurement Corpus & CI Baseline**: Using custom unattended probes and system-identification tooling, over **`250 MB`** of real trans-Pacific link telemetry was harvested across 8 days and 27 operating regimes (spanning `0.0%`-loss clean paths, `50 ms` wireless ripples and micro-blackouts, `7%–10%` sub-Poisson periodic droppers, `28%–57%` peak slow buckets, `1.0–2.5 s` cellular bufferbloat, and scheduled route steps). Ten compact golden slices are integrated directly into GitHub Actions ([`test/wan_baseline/`](test/wan_baseline/README.md); note that the baseline `prob` controller on `main` was not designed for trans-continental high-loss wireless links, while cross-continental optimizations live on `feat/sscp-relay-wan-v2`).
- **Automated High-Intensity Stress & Multi-Flow Testing**: Continuously validated across Linux `netem` namespaces, a deterministic virtual network, and GitHub Actions CI covering 1 GiB integrity transfers, AddressSanitizer leak checks, zero-buffer token-bucket policers, shallow queues, mixed 8-long + 50-short FCT workloads, and 16–32 staggered concurrent flow convergence tests.

## Features

- Reliable byte stream over unreliable packet transports
- Sequence numbers, cumulative ACKs, and selective ACKs (SACK)
- Out-of-order buffering and retransmission
- Receiver-advertised flow-control window
- Smoothed RTT, RTT variance, and dynamic RTO estimation
- Full CONNECT and FIN connection lifecycle with bidirectional initial RTT, optional 0-RTT cookie fast handshake, and shared retransmission timer
- Pluggable congestion control: `SSCP-PROB`, `CUBIC` (RFC 9438 + HyStart), and `AIMD` baseline
- Sender-side pacing based on `cwnd / RTT`
- Intrusive red-black trees for timers and out-of-order buffers
- Clean C implementation with no external runtime dependencies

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

- **SSCP-PROB**: Combines smoothed loss rate with RTT inflation to produce a continuous congestion signal, driving nonlinear window adjustments.
- **CUBIC**: RFC 9438 cubic window growth with jitter-tolerant HyStart delay-based slow-start exit for high-BDP paths.
- **AIMD**: Standard additive-increase, multiplicative-decrease controller used as a baseline.
- **Pacing**: Dispatches packets admitted by `cwnd` using per-packet intervals derived from RTT and `cwnd`. Batches start at `max(next_slot, now)` and preserve pacing intervals across empty queue states.

## Quick Start

### 1. Build

```sh
cmake -S test -B test/build -DCMAKE_BUILD_TYPE=Release
cmake --build test/build -j
```

### 2. Run Tests

```sh
# Virtual network suite (12/12 tests)
ctest --test-dir test/build -L virtual --output-on-failure

# Paired localhost UDP transfer
python3 test/run.py test/build/sscp_udp --bytes 8388608 --out test/results/udp-test
```

### 3. Linux Namespace Impairment Experiments

```sh
# Setup 5 Mbps, 50 ms delay, 10% loss topology
sudo bash setup_sscp_netns.sh setup 5mbit 50ms 10% 1000

# Terminal 1 (Receiver B):
sudo ip netns exec sscp-s test/build/sscp_udp B 10.0.2.1 104857600 aimd

# Terminal 2 (Sender A):
sudo ip netns exec sscp-c test/build/sscp_udp A 10.0.2.1 104857600 aimd

# Teardown
sudo bash setup_sscp_netns.sh teardown
```

### 4. Trace Visualization with jPlot

jPlot was recommended by Sebastian Moeller and is a fantastic tool. I ran into lots of trouble using classic xplot, so I strongly recommend everyone use jPlot!

```sh
python3 test/sscptrace.py test/results/udp-test -o test/results/udp-test/trace.xpl
java -jar jPlot.jar test/results/udp-test/trace.xpl
```

### 5. Real-WAN Dataset Baseline (CI)

```sh
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline
```

> **Note:** The trans-Pacific real-WAN trace suite under [`test/wan_baseline/`](test/wan_baseline/README.md) was collected for and is actively developed against our cross-continental WAN branch (`feat/sscp-relay-wan-v2`). The baseline `prob` congestion-control algorithm currently on `main` was **not** designed for trans-continental high-loss wireless links; its `main` results are recorded solely as a reference baseline for CI comparison.

## Documentation

- User Guide (English): [docs/English/UserGuide.md](docs/English/UserGuide.md)
- 使用手册 (中文): [docs/中文/使用手册.md](docs/中文/使用手册.md)
- Transport Tuning (English): [docs/English/TransportTuning.md](docs/English/TransportTuning.md)
- 参数调优与传输机制 (中文): [docs/中文/参数调优与传输机制.md](docs/中文/参数调优与传输机制.md)
- Testing & CI/CD Guide (English): [test/README.md](test/README.md)
- 测试与 CI/CD 说明 (中文): [docs/中文/测试说明.md](docs/中文/测试说明.md)
- README (中文): [docs/中文/README中文.md](docs/中文/README中文.md)

## Contributing

Issues and pull requests are welcome for bug reports, questions, and protocol discussions.

## License

SSCP is released under the [MIT License](./LICENSE).
