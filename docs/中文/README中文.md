# SSCP（Simple Stream Control Protocol）

[English README](../../README.md)

**SSCP** 是一个纯 C、零依赖的高性能类 TCP 可靠流传输协议栈，可运行在 UDP、无线、串口或任意不可靠分组链路之上，支持 `CUBIC`、`Reno` 与自研的 `SSCP-PROB` 可插拔拥塞控制。依靠区分随机丢包与真实拥塞的 **SSCP-PROB** 算法和**预算 Pacing 调度算法**，它在跨洲弱网与高丢包链路上同时兼顾高吞吐、低延迟、低重传与多流公平。

## 动机

**丢包不等于拥塞，关掉拥塞控制更不是解法。**

在跨洲高丢包链路上，基于丢包的 TCP（AIMD/CUBIC）把随机丢包当成队列打满，吞吐直接崩溃；而跨洲链路上的各种粗暴 UDP 协议走向另一个极端——关掉拥塞控制、靠疯狂重传硬灌带宽，结果是成倍的带宽浪费与队列爆炸。

## `SSCP-PROB` 的核心优势

- **高丢包、长时延跨洲与无线链路**：把外生随机/突发丢包与真实队列拥塞解耦，在基于丢包的 TCP 吞吐崩盘的高损长链路上依然保持高带宽利用率。
- **低延迟与抗缓冲膨胀**：依托在线自归因排队时延（Form B）主动控制排队，而不像传统算法靠塞满深队列探测带宽，深缓冲下排队时延依然保持克制。
- **低重传开销，拒绝暴力灌包**：保持完整拥塞控制与 Pacing + RACK-TLP 精准恢复，避免无拥塞控制 UDP 方案的带宽浪费与队列爆炸。
- **限速器友好与多流公平**：通过带噪声门控的边际丢包导数 `K = (W/(1-p))·(dp/dW)` 在零缓冲限速器和浅缓冲上及时退让，并借助预算 Pacing 保持多流并发公平。
- **免逐链路调参、零依赖可移植**：同一套默认参数覆盖局域网、无线蜂窝与跨洲广域网；纯 C 零外部依赖，既在 Linux 公网长期日常运行，早期原型亦曾运行在 STM32F103C8T6 单片机上（[skaiui2/lttit](https://github.com/skaiui2/lttit)）。

## 评测与验证体系

主页不再维护静态跑分数字；所有完整数据、原始曲线与回归对比均由 GitHub Actions（`.github/workflows/ci.yml`）随提交持续产出并归档，详见对应文档：

- **跨协议 `ns-3.45` 与虚拟网络稳态扫参（`SSCP-SWEEP-v2`）**：覆盖全轴 `log₂` 稳态曲线、AQM/限速器、多流扩展、跨协议共存、M7 正弦 Bode 频响与 M8 阶跃响应，将 `SSCP-PROB/CUBIC/AIMD` 与 `TCP BBR/CUBIC/Reno` 同台对比 — 见 [稳态评测规范](评测规范.md) 与 [测试与 CI/CD 说明](测试说明.md)。
- **真实跨洋轨迹回放**：在实采跨太平洋家庭宽带与多接入无线轨迹库上做确定性回放，自动与历史版本做逐项对照 — 见 [`test/wan_baseline/`](../../test/wan_baseline/README.md) 与 [仿真网络模型](仿真网络模型.md)。
- **真实系统与公网实测**：包含 Linux `netns`（`fq` / `tbf` / `netem`）与真实内核 TCP 的端到端共存验证、ASan/UBSan 与代码覆盖率检查，以及归档的跨太平洋公网与 KCP 对比数据（[`docs/benchmarks/`](../benchmarks/wan-1gib-20270101/summary.csv)）。

## 核心特性

- 严格保序的可靠字节流，底层通过 `struct sscp_transport_class` 接入任意分组通道
- 累计确认 + 按需动态按包位图 SACK（无丢包时 0 字节开销）
- RFC 8985 RACK-TLP 丢包检测、乱序重组与统一 Pacing 重传
- 接收窗口流控、动态 RTT/RTO、1-RTT / 0-RTT Cookie 握手与优雅 `FIN` 关闭
- 可插拔拥塞控制：`SSCP-PROB`（默认）、`CUBIC`（RFC 9438 + HyStart）、`AIMD`
- `cwnd / RTT` 持久尾槽预算 Pacing（带调度债务平滑补偿），提供 `sscp_timer_next()` 方便 `poll`/`epoll`/`kqueue` 集成
- 干净的 C/C++ 头文件（`extern "C"`、`SSCP_` 宏前缀），零外部依赖，开箱即嵌即用

## 连接状态机

```mermaid
stateDiagram-v2
    [*] --> CLOSED
    CLOSED --> SYN_SENT: 发送 CONNECT (1-RTT / 0-RTT cookie)
    CLOSED --> SYN_RECV: 收到 CONNECT / 发送 CONNECT_ACK
    CLOSED --> ESTABLISHED: 收到有效 cookie 的 CONNECT / 发送 CONNECT_ACK
    SYN_SENT --> ESTABLISHED: 收到 CONNECT_ACK / 发送 ACK
    SYN_RECV --> ESTABLISHED: 收到 ACK 或 DATA
    ESTABLISHED --> ESTABLISHED: DATA / ACK / SACK
    ESTABLISHED --> FIN_WAIT: 主动关闭 / 发送 FIN+ACK
    ESTABLISHED --> LAST_ACK: 收到 FIN+ACK / 发送 ACK+FIN
    FIN_WAIT --> CLOSED: 收到 FIN+ACK / 发送 ACK
    LAST_ACK --> CLOSED: 收到 ACK
    FIN_WAIT --> FIN_WAIT: FIN 超时 / 重传
    LAST_ACK --> LAST_ACK: FIN 超时 / 重传
```

## 拥塞控制与 Pacing

- **SSCP-PROB**：结合 Form B 在线自归因时延、带噪声门控的边际丢包导数 `K = (W/(1-p))*(dp/dW)` 与 35% 极端丢包兜底——对恒定随机丢包免疫，同时在浅缓冲与限速器上公平退让。
- **CUBIC**：RFC 9438 三次方增长曲线，内置抗抖动 HyStart 慢启动退出。
- **AIMD**：经典加性增大、乘性减小基准。
- **Pacing**：按 `cwnd / RTT` 均匀调度发包，队列抽空时保留尾槽间隔，并通过调度债务压缩（`h* = h · R / (R + d)`）平滑消解 OS 晚醒。

## 快速上手

### 1. 编译静态库与最小 UDP 示例

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

运行极简 POSIX `poll()` 示例（[`examples/udp_echo.c`](../../examples/udp_echo.c)）：

```sh
# 终端 1（服务端）：
./build/sscp_udp_echo server 9000

# 终端 2（客户端）：
./build/sscp_udp_echo client 127.0.0.1 9000 "hello sscp"
```

### 2. 运行测试套件

```sh
cmake -S test -B test/build -DCMAKE_BUILD_TYPE=Release
cmake --build test/build -j

# 库与虚拟网络测试
ctest --test-dir test/build -L "lib|virtual" --output-on-failure

# 本机回环 UDP 传输
python3 test/run.py test/build/sscp_udp --bytes 8388608 --out test/results/udp-test
```

### 3. Linux 命名空间网络损伤测试

```sh
# 5 Mbps，50 ms 单向延迟 (100 ms RTT)，10% 随机丢包
sudo bash setup_sscp_netns.sh setup 5mbit 50ms 10% 1000

# 终端 1（服务端 B）：
sudo ip netns exec sscp-s test/build/sscp_udp B 10.0.2.1 104857600 prob

# 终端 2（客户端 A）：
sudo ip netns exec sscp-c test/build/sscp_udp A 10.0.2.1 104857600 prob

# 销毁拓扑
sudo bash setup_sscp_netns.sh teardown
```

### 4. 使用 jPlot 可视化 Trace

jPlot 来自 Sebastian Moeller 的推荐，是一个非常好用的工具。我在使用 xplot 时遇到了很多麻烦，强烈建议大家使用 jPlot！

```sh
python3 test/sscptrace.py test/results/udp-test -o test/results/udp-test/trace.xpl
java -jar jPlot.jar test/results/udp-test/trace.xpl
```

### 5. 真实广域网 CI 基线

```sh
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline
```

> **说明**：GitHub Actions 使用 `-O3 -DNDEBUG` 运行 [`test/wan_baseline/`](../../test/wan_baseline/README.md)，并自动与上一条 `main` 产物对比 `prob`、`cubic`、`aimd`。

## 相关文档

- User Guide (English): [docs/English/UserGuide.md](../English/UserGuide.md)
- 使用手册 (中文): [docs/中文/使用手册.md](使用手册.md)
- Transport Tuning (English): [docs/English/TransportTuning.md](../English/TransportTuning.md)
- 参数调优与传输机制 (中文): [docs/中文/参数调优与传输机制.md](参数调优与传输机制.md)
- Evaluation Specification (English): [docs/English/EvaluationSpec.md](../English/EvaluationSpec.md)
- 稳态评测规范 (中文): [docs/中文/评测规范.md](评测规范.md)
- Simulation Network Model (English): [docs/English/SimulationNetworkModel.md](../English/SimulationNetworkModel.md)
- 仿真网络模型 (中文): [docs/中文/仿真网络模型.md](仿真网络模型.md)
- Testing & CI/CD Guide (English): [test/README.md](../../test/README.md)
- 测试与 CI/CD 说明 (中文): [docs/中文/测试说明.md](测试说明.md)
- README (English): [README.md](../../README.md)

## 参与贡献

欢迎提交 Issue、实测数据、部署反馈与 Pull Request。

## 许可证

SSCP 遵循 [MIT 许可证](../../LICENSE) 开源。
