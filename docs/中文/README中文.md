# SSCP（Simple Stream Control Protocol）

[English README](../../README.md)

**SSCP** 是一个纯 C、零依赖的高性能类 TCP 可靠流传输协议栈，可运行在 UDP、无线、串口或任意不可靠分组链路之上，支持 `CUBIC`、`Reno` 与自研的 `SSCP-PROB` 可插拔拥塞控制。依靠区分随机丢包与真实拥塞的 **SSCP-PROB** 算法和**预算 Pacing 调度算法**，它在跨洲弱网与高丢包链路上同时兼顾高吞吐、低延迟、低重传与多流公平。

## 动机

**丢包不等于拥塞，关掉拥塞控制更不是解法。**

在跨洲高丢包链路上，基于丢包的 TCP（AIMD/CUBIC）把随机丢包当成队列打满，吞吐直接崩溃；而跨洲链路上的各种粗暴 UDP 协议走向另一个极端——关掉拥塞控制、靠疯狂重传硬灌带宽，结果是成倍的带宽浪费与队列爆炸。

## 实测与验证

- **作者日常实战运行**：作为作者本人在跨洲宽带与多接入无线网络上的日常可靠传输底层长期运行，稳定承载数万条真实并发流与 GB 级流量，无崩溃与内存泄漏。
- **真实广域网语料与 CI**：持续采集远距离广域网及多接入无线真实工况（干净链路、无线抖动、上行停顿、高随机/突发丢包、缓冲膨胀、路由切换），接入 GitHub Actions 基线（[`test/wan_baseline/`](../../test/wan_baseline/README.md)），每次推送自动对比 `prob`、`cubic`、`aimd`。
- **压力与多流测试**：在确定性虚拟网络与 Linux `netns`/`netem` 中持续覆盖 1 GiB 完整性、ASan/UBSan、零缓冲限速器、浅缓冲队列、长短流混合与最高 256 流并发。
- **可移植性示例（单片机）**：早期原型也跑通在仅有 20 KB SRAM 的 STM32F103C8T6 上，用于可动态编程的分布式实时操作系统 [skaiui2/lttit](https://github.com/skaiui2/lttit) 的节点数据传输。

### 跨太平洋实网对比实测（SSCP-PROB vs mKCP）

在真实跨太平洋家庭宽带至海外云主机的公网链路上（基础 RTT 约 `180 ms`），双方均采用日常默认认证/加密 UDP 配置进行满载传输对照，并通过内核级 UDP 字节统计（`iptables`）精确计量底层流量放大倍数：

![跨太平洋实网对比实测：SSCP-PROB vs mKCP](../benchmarks/wan-1gib-20270101/fig_wan_1gib_sscp_vs_mkcp.png)

| 负载场景 | 协议 | 有效吞吐 (Mbps) | 耗时 (s) | Jain 公平 | 主方向 UDP 放大 | 双向底层流量 | 原始逐秒 CSV |
|---|---|---:|---:|---:|---:|---:|---|
| **单流上行 (100 MiB)** | **SSCP-PROB** | **36.28** | **23.1** | 1.000 | **1.14×** | **123.4 MB** (`1.18×`) | [`sscp_1f_ul_100mib.csv`](../benchmarks/wan-1gib-20270101/sscp_1f_ul_100mib.csv) |
| **单流上行 (100 MiB)** | mKCP | 13.63 | 61.5 | 1.000 | 2.47× | 260.5 MB (`2.48×`) | [`mkcp_1f_ul_100mib.csv`](../benchmarks/wan-1gib-20270101/mkcp_1f_ul_100mib.csv) |
| **单流下行 (100 MiB)** | **SSCP-PROB** | **42.41** | **19.8** | 1.000 | 1.49× | 168.0 MB (`1.60×`) | [`sscp_1f_dl_100mib.csv`](../benchmarks/wan-1gib-20270101/sscp_1f_dl_100mib.csv) |
| **单流下行 (100 MiB)** | mKCP | 35.07 | 23.9 | 1.000 | **1.48×** | **157.0 MB** (`1.50×`) | [`mkcp_1f_dl_100mib.csv`](../benchmarks/wan-1gib-20270101/mkcp_1f_dl_100mib.csv) |
| **4 流并发上行 (1 GiB)** | **SSCP-PROB** | **38.19** | **224.9** | **0.9985** | **1.13×** | **1.24 GB** (`1.16×`) | [`sscp_4f_ul_1gib.csv`](../benchmarks/wan-1gib-20270101/sscp_4f_ul_1gib.csv) |
| **4 流并发上行 (1 GiB)** | mKCP | 17.84 | 481.4 | 0.9305 | 2.50× | 2.70 GB (`2.51×`) | [`mkcp_4f_ul_1gib.csv`](../benchmarks/wan-1gib-20270101/mkcp_4f_ul_1gib.csv) |
| **4 流并发下行 (1 GiB)** | **SSCP-PROB** | **131.59** | **65.3** | **1.0000** | **1.52×** | **1.74 GB** (`1.62×`) | [`sscp_4f_dl_1gib.csv`](../benchmarks/wan-1gib-20270101/sscp_4f_dl_1gib.csv) |
| **4 流并发下行 (1 GiB)** | mKCP | 101.01 | 85.0 | 0.9783 | 1.73× | 1.87 GB (`1.75×`) | [`mkcp_4f_dl_1gib.csv`](../benchmarks/wan-1gib-20270101/mkcp_4f_dl_1gib.csv) |

在合计 **2 GiB**（1 GiB 上行 + 1 GiB 下行）的 4 流满载传输中，**SSCP-PROB** 完成速度快 **1.95×**（`290.2 s` vs `566.5 s`），同时节省 **34.7% 的双向底层流量**（`2.98 GB` / `1.39×` vs `4.57 GB` / `2.13×`）；4 条 256 MiB 下行流在 `0.75 s` 窗口内齐头并进完成（`64.5–65.3 s`，零卡顿，`Jain = 1.0000`）。完整汇总 CSV：[`docs/benchmarks/wan-1gib-20270101/summary.csv`](../benchmarks/wan-1gib-20270101/summary.csv)。

## 核心特性

- 严格保序的可靠字节流，底层通过 `struct sscp_transport_class` 接入任意分组通道
- 累计确认 + 按需动态按包位图 SACK（无丢包时 0 字节开销）
- RFC 8985 RACK-TLP 丢包检测、乱序重组与统一 Pacing 重传
- 接收窗口流控、动态 RTT/RTO、1-RTT / 0-RTT Cookie 握手与优雅 `FIN` 关闭
- 可插拔拥塞控制：`SSCP-PROB`（默认）、`CUBIC`（RFC 9438 + HyStart）、`AIMD`
- `cwnd / RTT` 持久尾槽预算 Pacing，提供 `sscp_timer_next()` 方便 `poll`/`epoll`/`kqueue` 集成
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
- **Pacing**：按 `cwnd / RTT` 均匀调度发包，队列抽空时保留尾槽间隔。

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
