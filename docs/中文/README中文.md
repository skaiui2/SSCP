# SSCP（Simple Stream Control Protocol）

[English README](../../README.md)

SSCP 是一个使用纯 C 语言编写、构建在 UDP 之上的紧凑型流式可靠传输协议。无需依赖操作系统内核 TCP 栈或外部三方库，提供完整的可靠传输、流量控制、连接管理、拥塞控制与 Pacing 调度能力。

## 动机

为什么我要写这个项目呢？有的时候只是一个很小的想法，回过头来已经走了很远很远。

最开始，我只是觉得 TCP 太过于臃肿，而像 AIMD 这种仅依靠丢包作为信号的做法 very bad，我觉得我可以做得更好，所以我开始了对网络传输的研究，hahaha！也许我设计不出更好的传输协议，不过探索本身就是一种乐趣！hhha！Just for fun.

## 真实场景实测与实验背景 (Real-World & Experimental Validation)

SSCP 与底层链路严格解耦，已经在资源受限嵌入式设备、跨洋广域网日常承载以及大规模自动化压力测试中经历了长期高强度检验：

- **单片机**：在早期版本中，我曾把协议移植到仅有 20 KB SRAM 的 STM32F103C8T6 单片机上。坦白说，在单片机上跑这种带完整窗口控制与重传状态机的流协议完全是大炮打蚊子，但当时我就是想试试它究竟能不能跑起来。结果效果意外不错，不仅可以跑，还可以跑我写的操作系统和编程语言，后来甚至在我的另一个单片机分布式项目中直接用来传输数据，表现非常丝滑。
- **跨洋广域网日常生产承载（跨洲分支 `feat/sscp-relay-wan-v2`）**：SSCP 已不仅停留在一次性 100 MB 文件传输实验，而是直接部署在中国本地多接入网络（5G USB、家庭 Wi-Fi、办公 Wi-Fi、手机无线热点）与美国公网节点之间的长期加密隧道上，**作为作者本人日常开发、代码同步、终端交互与远程办公的底层流传输协议持续运行**。累计承载数千条真实并发流与数百 MB～GB 级日常及大流量负载，现网实测单日下行全链路线效率低至 `1.07×`，双流实测有效吞吐突破 `100 Mbps`。
- **18 天全时段真实跨洋语料与 CI 基线数据集**：配套搭建了无人值守跨洋链路探针与系统辨识工具，连续 18 天跨多接入环境采集了超 **`679 MB`** 真实时序测量数据（涵盖凌晨 `0.0%` 干净链路、`50 ms` 无线抖动波纹与微黑洞、`7%–10%` 亚泊松周期丢包、公司 5G Wi-Fi 纯 i.i.d. `13.5%` 丢包、凌晨/晚高峰 `26%–61%` 极端慢桶、`1.0–2.5 s` 蜂窝缓冲膨胀以及正/反向定时路由阶跃等 60 种真实工况），并精选 19 段黄金切片（`1.79 MB`）与 5 项限速/多流场景接入 GitHub Actions 自动化对比基线（[`test/wan_baseline/`](../../test/wan_baseline/README.md)），自动与上一条 `main` 流水线产物做全 CC 回归对比。
- **高强度自动化压力测试与多流并发拷打**：在 Linux `netem` 命名空间、确定性虚拟网络与 GitHub Actions CI 中持续执行覆盖单流 1 GiB 完整性校验、AddressSanitizer 内存与泄漏检查、零缓冲限速器（Policer）、浅缓冲队列、8 长流 + 50 短流混合 FCT 以及 16–32 条大流交错并发收敛等多维度极限压力测试。

## 特性

- 基于不可靠分组传输提供严格保序的可靠字节流
- 序列号机制、累计确认与选择性确认（SACK）
- 乱序缓冲重组与超时重传
- 接收窗口流量控制
- 平滑 RTT、RTT 方差统计与动态 RTO 估算
- 完整的 CONNECT 三次握手与 FIN 连接生命周期管理，支持双向初始 RTT 测量、可选 0-RTT Cookie 快速建连与统一重传定时器
- 可插拔拥塞控制机制：`SSCP-PROB`、`CUBIC`（RFC 9438 + HyStart）与 `AIMD` 基准
- 基于 `cwnd / RTT` 的发送端 Pacing 速率平滑
- 基于侵入式红黑树的高效定时器与乱序队列管理
- 纯 C 语言实现，无第三方运行时依赖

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

- **SSCP-PROB**：将 Form B 在线自归因时延信号与带差分噪声门控的边际丢包导数 `K = (W/(1-p))*(dp/dW)` 及 35% 固定极端丢包兜底结合，在随机丢包链路上免误降窗，同时在浅缓冲和零缓冲限速器上自然退化为公平稳定的类 AIMD 行为。
- **CUBIC**：RFC 9438 三次方增长曲线，内置抗无线抖动 HyStart 延迟慢启动退出机制。
- **AIMD**：标准加性增大、乘性减小拥塞控制器，作为基准对比。
- **Pacing**：在拥塞窗口允许发送的情况下，根据 RTT 与 cwnd 为每个数据包计算离散间隔并由定时器调度，发送队列空闲时持久保留尾槽，避免突发注入。

## 快速上手

### 1. 编译构建

```sh
cmake -S test -B test/build -DCMAKE_BUILD_TYPE=Release
cmake --build test/build -j
```

### 2. 运行自动化测试

```sh
# 虚拟网络完整测试套件 (12/12 项)
ctest --test-dir test/build -L virtual --output-on-failure

# 真实本地回环 UDP 传输
python3 test/run.py test/build/sscp_udp --bytes 8388608 --out test/results/udp-test
```

### 3. Linux 命名空间网络损耗测试

```sh
# 建立拓扑：5 Mbps 带宽，50 ms 单向延迟 (100 ms RTT)，10% 随机丢包
sudo bash setup_sscp_netns.sh setup 5mbit 50ms 10% 1000

# 终端 1（服务端 B）：
sudo ip netns exec sscp-s test/build/sscp_udp B 10.0.2.1 104857600 aimd

# 终端 2（客户端 A）：
sudo ip netns exec sscp-c test/build/sscp_udp A 10.0.2.1 104857600 aimd

# 销毁拓扑
sudo bash setup_sscp_netns.sh teardown
```

### 4. 使用 jPlot 可视化 Trace

jPlot 来自 Sebastian Moeller 的推荐，是一个非常好用的工具。我在使用 xplot 时遇到了很多麻烦，强烈建议大家使用 jPlot！

```sh
python3 test/sscptrace.py test/results/udp-test -o test/results/udp-test/trace.xpl
java -jar jPlot.jar test/results/udp-test/trace.xpl
```

### 5. 真实跨洋数据集基线（CI）

```sh
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline
```

> **说明**：[`test/wan_baseline/`](../../test/wan_baseline/README.md) 中的 24 项真实跨洋基线套件在 GitHub Actions 中统一使用 `-O3 -DNDEBUG` 编译，并自动拉取上一条 `main` 流水线产物对 `prob`、`cubic`、`aimd` 全部算法进行回归对比。

## 相关文档

- User Guide (English): [docs/English/UserGuide.md](../English/UserGuide.md)
- 使用手册 (中文): [docs/中文/使用手册.md](使用手册.md)
- Transport Tuning (English): [docs/English/TransportTuning.md](../English/TransportTuning.md)
- 参数调优与传输机制 (中文): [docs/中文/参数调优与传输机制.md](参数调优与传输机制.md)
- Testing & CI/CD Guide (English): [test/README.md](../../test/README.md)
- 测试与 CI/CD 说明 (中文): [docs/中文/测试说明.md](测试说明.md)
- README (English): [README.md](../../README.md)

## 参与贡献

欢迎通过 Issue 与 Pull Request 报告缺陷、提出建议或参与协议设计讨论。

## 许可证

SSCP 遵循 [MIT 许可证](../../LICENSE) 开源。
