# SSCP Simulation Network Model

[仿真网络模型 (中文)](../中文/仿真网络模型.md) · [Testing Guide](../../test/README.md) · [README](../../README.md)

This document provides a **network model overview and design guide** to establish a shared understanding of links, queueing, jitter, packet loss, rate policing/shaping, and queue management/scheduling.

It is organized in two parts: **Part 1** builds the network model and its core equations top-down from an idealized baseline to realistic network impairments; **Part 2** briefly summarizes which parts of the model are currently implemented in SSCP's two simulation environments (WAN trace replay and the synthetic virtual network) and which are not yet implemented. Source code is an approximate translation of the model; future design and changes should be guided by the modeling logic in Part 1.

---

# Part 1 — Network Model

## 1. Baseline Model: Fixed Bandwidth, Fixed Propagation Delay, and DropTail FIFO

Start with the simplest single-bottleneck link: one flow exclusively uses a fixed-bandwidth serial egress, packets are queued and transmitted first-in first-out (FIFO), and once a packet finishes transmission it propagates toward the receiver while the egress immediately serves the next packet. The receiver acknowledges immediately, the reverse path is uncongested, and there is no random jitter or exogenous loss.

### 1.1 Fundamental Quantities

| Symbol | Meaning | Typical Unit |
|---|---|---|
| $B$ | Bottleneck bandwidth (max bytes/s; $1\text{ Mbps}=125{,}000\text{ B/s}$) | bytes/s |
| $d_f,d_r$ | Fixed forward and reverse propagation delays | s |
| $R_0=d_f+d_r$ | Base round-trip propagation delay (unloaded RTT) | s |
| $C=BR_0$ | Pipe capacity (BDP): data transmitted at full rate over one $R_0$ | bytes |
| $Q$ | Buffer capacity: maximum queued work allowed beyond pipe capacity | bytes |
| $q$ | Instantaneous queue backlog (remaining untransmitted work, $0\le q\le Q$) | bytes |
| $\text{Flight}$ | Data in flight: bytes sent but not yet acknowledged (queued + on wire) | bytes |
| $R,T$ | Observed RTT and effective throughput | s, bytes/s |

### 1.2 Macroscopic Steady-State Regimes

Under smooth, lossless steady-state transmission, unacknowledged data splits into bytes still waiting in the bottleneck queue ($q$) and bytes that have left the bottleneck over the past $R_0$ ($TR_0$):

$$
\text{Flight}=q+TR_0,\qquad R=R_0+\frac{q}{B}.
$$

Whenever a persistent backlog exists, the bottleneck operates at full rate ($q>0\Rightarrow T=B$), yielding three operating regimes plus overflow:

| In-Flight Data $\text{Flight}$ | Queue Backlog $q$ | Observed RTT $R$ | Throughput $T$ | Regime |
|---|---:|---:|---:|---|
| $\text{Flight}<C$ | $0$ | $R_0$ | $\text{Flight}/R_0$ | Underutilized, no standing queue |
| $\text{Flight}=C$ | $0$ | $R_0$ | $B$ | Saturation knee (full rate, zero queue) |
| $C<\text{Flight}\le C+Q$ | $\text{Flight}-C$ | $R_0+(\text{Flight}-C)/B$ | $B$ | Saturated with queueing; RTT grows linearly |
| Beyond $C+Q$ | Capped at $Q$ | Capped at $R_0+Q/B$ | $B$ | Buffer overflow, triggering **DropTail** loss |

**Example**: $B=100\text{ Mbps}$ ($12.5\text{ MB/s}$), $R_0=100\text{ ms}\Rightarrow C=1.25\text{ MB}$, with buffer $Q=0.50\text{ MB}$.

| $\text{Flight}$ | $q$ | Queueing Delay | $R$ | $T$ |
|---:|---:|---:|---:|---:|
| $1.00\text{ MB}$ | $0$ | $0\text{ ms}$ | $100\text{ ms}$ | $80\text{ Mbps}$ |
| $1.25\text{ MB}$ | $0$ | $0\text{ ms}$ | $100\text{ ms}$ | $100\text{ Mbps}$ |
| $1.50\text{ MB}$ | $0.25\text{ MB}$ | $20\text{ ms}$ | $120\text{ ms}$ | $100\text{ Mbps}$ |
| $1.75\text{ MB}$ | $0.50\text{ MB}$ | $40\text{ ms}$ | $140\text{ ms}$ | $100\text{ Mbps}$ |

### 1.3 Microscopic Per-Packet Rule (Lindley Recursion)

In packet-level simulation, macroscopic behavior emerges from per-packet service rules. Packet $i$ arrives at the egress at time $s_i$ with wire length $L_i$ and serialization time $\sigma_i=L_i/B$. Let $E$ be the transmission finish time of the last admitted packet (initially $0$), and write $[x]^+=\max(x,0)$:

$$
w_i=[E-s_i]^+,\qquad f_i^*=s_i+w_i+\sigma_i.
$$

Here $w_i$ is queueing wait and $f_i^*$ is the candidate finish time. Three standard DropTail admission criteria are used:
- **Byte limit $Q$**: admit if $Bw_i+L_i\le Q$, otherwise drop;
- **Time limit $H$**: admit if $w_i+\sigma_i\le H$, otherwise drop (equivalent to $Q=BH$ at constant $B$);
- **Packet limit $K$**: admit if fewer than $K$ previously admitted packets remain unfinished at $s_i$, otherwise drop.

If admitted, set finish time $f_i=f_i^*$ and update $E\gets f_i$; if dropped, leave $E$ unchanged (rejected packets consume no egress time). Arrival at the peer is $a_i=f_i+d_f$.

### 1.4 Key Properties of the Baseline Model

- **Macro–micro bridge**: For equal-size packets arriving every $\Delta$ seconds, waiting time obeys $w_{i+1}=[w_i+L/B-\Delta]^+$ and smoothly converges to the regimes in Section 1.2 as $L\to0$. However, **short-term bursts** can build a queue or overflow $Q$ even when total in-flight bytes are well below $C$ (e.g., injecting $250\text{ kB}$ in $10\text{ ms}$ into a $100\text{ Mbps}$ link drains only $125\text{ kB}$, overflowing a $100\text{ kB}$ buffer).
- **Serial work conservation**: Total elapsed time equals the sum of admitted packet serialization times plus egress idle time; post-egress propagation delay **never occupies the egress**.
- **Natural in-order delivery**: Fixed $d_f$ and serial FIFO guarantee $f_i>f_{i-1}\Rightarrow a_i>a_{i-1}$, so the baseline link never reorders packets.
- **Packet conservation**: At any instant for a given direction, total transmission attempts equal dropped plus delivered plus live in-flight packets: $N_{\text{tx}}=N_{\text{drop}}+N_{\text{rx}}+N_{\text{live}}$.

---

## 2. Queueing-Theoretic Modeling: Stochastic Arrivals, Finite-Buffer Loss, and Burst Amplification

Section 1 assumes deterministic arrivals. In real networks, random variations in inter-arrival times and packet sizes create queueing and loss even when average utilization $\rho<1$. Let $\lambda$ be the external arrival rate, $\lambda_e$ the admitted arrival rate (packets/s), $S$ the service time, $\mu=1/\mathbb E[S]$ the mean service rate, and $\rho=\lambda/\mu$ the offered load.

### 2.1 Little's Law

In a stable system, the time-average number of packets equals the effective entry rate times the mean time in system (total sojourn $W$, or queueing wait $W_q$):

$$
\bar N=\lambda_e\mathbb E[W],\qquad \bar N_q=\lambda_e\mathbb E[W_q].
$$

Applied to bytes over a round-trip path, $\overline{\text{Flight}}=T\cdot \bar R$, which directly recovers $C=BR_0$ at full rate with zero queue.

### 2.2 $M/M/1$ vs. $M/D/1$: Effect of Packet-Size Variability

For a single-server $M/G/1$ queue (Poisson arrivals, i.i.d. service time $S$, infinite buffer, $\rho<1$), the Pollaczek–Khinchine formula gives mean queueing delay:

$$
\mathbb E[W_q]=\frac{\lambda\mathbb E[S^2]}{2(1-\rho)}.
$$

| Model | Service-Time Distribution | $\mathbb E[S^2]$ | Mean Wait $\mathbb E[W_q]$ | Mean Queue Length $\bar N_q$ |
|---|---|---:|---:|---:|
| $M/M/1$ | Exponential (variable size) | $2/\mu^2$ | $\dfrac{\rho}{\mu(1-\rho)}$ | $\dfrac{\rho^2}{1-\rho}$ |
| $M/D/1$ | Deterministic (fixed size) | $1/\mu^2$ | $\dfrac{\rho}{2\mu(1-\rho)}$ | $\dfrac{\rho^2}{2(1-\rho)}$ |

At the same load, fixed packet size cuts mean queueing wait exactly in half (e.g., for $\lambda=800$, $\mu=1000$, $\rho=0.8$, $M/M/1$ averages $4\text{ ms}$ wait while $M/D/1$ averages $2\text{ ms}$).

### 2.3 $M/M/1/K$: Finite-Buffer Tail-Drop Probability

With total system capacity $K$ packets (including the packet in service), stationary occupancy probabilities are $\pi_k=\rho^k/\sum_{j=0}^{K}\rho^j$. By PASTA for Poisson arrivals, the **blocking (tail-drop) probability** and effective throughput are:

$$
P_{\text{loss}}=\pi_K=
\begin{cases}
\dfrac{(1-\rho)\rho^K}{1-\rho^{K+1}},&\rho\ne1,\\[8pt]
\dfrac{1}{K+1},&\rho=1,
\end{cases}
\qquad
\lambda_e=\lambda(1-P_{\text{loss}}).
$$

For example, when $\lambda=\mu=1000\text{ pkt/s}$ ($\rho=1$) and $K=4$, deterministic smooth arrivals suffer zero loss, whereas Poisson arrivals suffer $20\%$ loss ($\lambda_e=800\text{ pkt/s}$).

### 2.4 $G/G/1$ (Kingman's Approximation): Burst Sensitivity

Let $c_a^2=\operatorname{Var}(A)/\mathbb E[A]^2$ and $c_s^2=\operatorname{Var}(S)/\mathbb E[S]^2$ be the squared coefficients of variation of inter-arrival and service times. Under heavy load, a general single-server queue obeys:

$$
\mathbb E[W_q]\approx\frac{\rho}{1-\rho}\cdot\frac{c_a^2+c_s^2}{2}\cdot\mathbb E[S].
$$

Key takeaway: as utilization approaches saturation ($\rho\to1$), arrival burstiness $c_a^2$ is heavily amplified—**pacing lowers $c_a^2$, substantially reducing queueing delay and tail-drop loss at the same average sending rate**.

---

## 3. Extension 1: Delay Jitter and In-Order vs. Reordering Paths

Add directional variable delays $D_f,D_r$ (from a random distribution or measured trace, subject to non-negative total one-way propagation time) on top of fixed propagation delay. Egress serialization $f_i$ still follows Section 1.3; path jitter affects only propagation and **does not occupy the egress**. Packet $i$'s candidate arrival time is:

$$
a_i^*=f_i+d_f+D_i.
$$

Without ordering delay and with immediate ACKs, observed RTT becomes $R_i=R_0+w_i+\sigma_i+D_f(s_i)+D_r(a_i^*)$.

For two consecutive packets of the same flow and direction leaving the egress, the candidate arrival gap is:

$$
a_i^*-a_{i-1}^*=(f_i-f_{i-1})+(D_i-D_{i-1}).
$$

This naturally separates two physical modeling branches:
1. **Single-path in-order model**: On a physical single path, a later packet of the same flow cannot overtake an earlier one. When discrete trace sampling introduces downward step jumps (violating $D'(t)\ge-1$), delivering at $a_i^*$ fabricates unphysical reordering. Enforcing a per-flow, per-direction delivery horizon:
   $$
   a_i=\max(a_i^*,a_{i-1})
   $$
   gives the minimum delay satisfying both no-early-delivery and per-flow FIFO, while **coupling neither across independent flows nor back into egress serialization**.
2. **Reordering-allowed model (multipath / explicit delay injection)**: Deliver directly at $a_i^*$. A later packet overtakes an earlier one if and only if $D_{i-1}-D_i>f_i-f_{i-1}$. Hence **delay-injection hit rate is not equal to actual reordering rate**—reordering occurs only when the extra delay exceeds the departure spacing.

---

## 4. Extension 2: Exogenous Random Loss and Blackouts

Even with an empty queue, wireless bit errors, interference, or outages drop packets. Three canonical exogenous loss processes are modeled:

1. **Independent random loss (Bernoulli)**: Each packet is dropped independently with probability $p$. Consecutive loss run length $M$ follows a geometric distribution:
   $$
   \Pr(M=k\mid\text{run starts})=p^{k-1}(1-p)\ (k\ge1),\qquad \mathbb E[M]=\frac{1}{1-p}.
   $$
2. **Bursty correlated loss (Continuous-Time Gilbert–Elliott 2-state Markov chain)**: The channel alternates between Good ($G$: drop rate $p_G$, mean holding time $\tau_G$) and Bad ($B$: drop rate $p_B>p_G$, mean holding time $\tau_B$) with exponential holding times; conditioned on state, per-packet drops are independent. Given target mean loss $\bar p\in(p_G,p_B)$ and $\tau_B$, stationary bad-state occupancy and mean good duration are:
   $$
   \pi_B=\frac{\bar p-p_G}{p_B-p_G},\qquad \tau_G=\tau_B\frac{1-\pi_B}{\pi_B}.
   $$
   Two samples separated by time $h$ exhibit time-decaying conditional correlation:
   $$
   \Pr(X_{t+h}=1\mid X_t=1)=\bar p+\frac{(p_B-p_G)^2\pi_B(1-\pi_B)}{\bar p}\,e^{-(1/\tau_G+1/\tau_B)h}.
   $$
   Correlation decays with **elapsed time $h$** rather than packet index gap: the same $20\text{ ms}$ bad fade may drop 1–2 packets of a slow flow or dozens of packets of a fast flow.
3. **Deterministic blackout**: Loss probability is $1$ on a specified direction over interval $[t_1,t_2)$. Forward blackout halts data arrival; reverse-only blackout still delivers data to the receiver while starving the sender of ACKs.

**Loss placement matters**:
- **Pre-bottleneck loss** (e.g., exogenous drop before egress admission): consumes zero egress serialization time, leaving full capacity to surviving packets;
- **Post-bottleneck loss** (e.g., drop after transmission): has already consumed $L_i/B$ of egress time, leaving less residual capacity for competing flows at the same loss rate.

---

## 5. Extension 3: Time-Varying Link Capacity

### 5.1 Continuous Time-Varying Bandwidth and Discrete Opportunities

When egress rate varies over time as $B(t)\ge0$, a packet starting service at $b_i=\max(s_i,E)$ completes when cumulative transmitted bytes reach $L_i$:

$$
f_i^*=\inf\left\{t\ge b_i:\int_{b_i}^{t}B(u)\,du\ge L_i\right\}.
$$

Cellular/slotted links can alternatively be modeled by a **discrete delivery-opportunity schedule** $o_1\le o_2\le\cdots$ (as in Mahimahi): each opportunity carries one packet, unused opportunities expire, and candidate finish time is the earliest unused opportunity $o_{k_i}\ge s_i$.

### 5.2 How Queues Form After a Bandwidth Drop

When bandwidth drops abruptly, **packets already past the bottleneck do not teleport back into the queue**. Writing ingress rate $x(u)$ and actual egress rate $y(u)\le B(u)$, byte conservation gives:

$$
\text{Flight}(t)=q(t)+\int_{t-R_0}^{t}y(u)\,du,\qquad
q(t)=q(t_0)+\int_{t_0}^{t}[x(u)-y(u)]\,du.
$$

During the first $R_0$ after a rate drop—before feedback reaches the sender—input remains near the old rate and the queue accumulates at $x-B_{\text{new}}$. For example, with $R_0=100\text{ ms}$ and a drop from $100\text{ Mbps}$ to $50\text{ Mbps}$ while input stays at $100\text{ Mbps}$, backlog grows at $6.25\text{ MB/s}$: with a sufficiently large buffer it reaches $0.625\text{ MB}$ at $100\text{ ms}$ (matching the difference between old and new BDP); with a $0.50\text{ MB}$ buffer it fills at $80\text{ ms}$, and the extra $0.125\text{ MB}$ over the remaining $20\text{ ms}$ overflows via tail drop.

### 5.3 Fixed-Byte vs. Fixed-Time Buffers

- **Fixed-byte limit $Q$**: Halving bandwidth doubles the maximum drain time (latency spikes / bufferbloat).
- **Fixed-time limit $H$**: Halving bandwidth halves the admissible byte capacity (caps queueing delay, but triggers tail drop earlier).

---

## 6. Extension 4: Carrier Rate Limiting and Shaping (Token Bucket)

Carriers commonly enforce a committed rate $r$ (bytes/s) and burst depth $B_{\text{tok}}$ (bytes). Tokens accrue continuously up to $B_{\text{tok}}$; after $\Delta t=t-t_0$ since the previous update, available tokens are:

$$
T(t^-)=\min\bigl(B_{\text{tok}},\;T_0+r(t-t_0)\bigr).
$$

- **Zero-buffer policer**: Checks token balance immediately on arrival:
  $$
  T(s_i^+)=
  \begin{cases}
  T(s_i^-)-L_i,& T(s_i^-)\ge L_i\quad(\text{pass}),\\
  T(s_i^-),& T(s_i^-)<L_i\quad(\text{drop}).
  \end{cases}
  $$
  Local queueing delay is identically $0$—**RTT never inflates, yet bursts exceeding $B_{\text{tok}}$ or rates exceeding $r$ cause sudden packet loss**.
- **Token-bucket shaper**: Buffers packets in a FIFO queue (assuming $L_i\le B_{\text{tok}}$). Reaching the head of line at $h_i=\max(s_i,g_{i-1})$, a packet waits only for any token deficit:
  $$
  g_i=h_i+\frac{[L_i-T(h_i^-)]^+}{r}.
  $$

**Shared arrival envelope**: Under either a policer or a shaper, total bytes released over any interval of duration $h$ satisfy:

$$
A(h)\le B_{\text{tok}}+rh.
$$

Short bursts may draw down a full bucket, while long-term average rate is bounded by $r$.

---

## 7. Extension 5: Active Queue Management (AQM) and Multi-Flow Scheduling

When multiple flows share a bottleneck, two orthogonal mechanisms govern behavior: (1) when to signal congestion before overflow (AQM), and (2) which flow's packet to transmit next (scheduling).

### 7.1 Active Queue Management (AQM)

Rather than waiting for tail drop at $Q$, AQM probabilistically drops or ECN-marks packets early based on queue length or sojourn time (with the hard buffer limit still acting as a safety cap).

- **RED (average queue length)**: Updates an EWMA queue estimate $\bar q_i=(1-\omega)\bar q_{i-1}+\omega q_i$ on each arrival (decaying across idle periods). Over $[q_{\min},q_{\max})$, base drop probability ramps linearly:
  $$
  p_b=
  \begin{cases}
  0,&\bar q_i<q_{\min},\\
  p_{\max}\dfrac{\bar q_i-q_{\min}}{q_{\max}-q_{\min}},&q_{\min}\le\bar q_i<q_{\max},\\
  1,&\bar q_i\ge q_{\max}.
  \end{cases}
  $$
  To spread drops evenly rather than clustering them, let $c$ be the count of non-dropped packets since the last mark/drop; the adjusted drop probability is:
  $$
  p_a=
  \begin{cases}
  \dfrac{p_b}{1-cp_b},&(c+1)p_b<1,\\[6pt]
  1,&(c+1)p_b\ge1.
  \end{cases}
  $$
  (The piecewise guard prevents zero/negative denominators or out-of-range probabilities when $\bar q_i$ jumps.)

- **CoDel (dequeue sojourn time)**: Measures packet sojourn time $d_i$ at dequeue against a target $d_*$ (typically $5\text{ ms}$) and observation interval $I$ (typically $100\text{ ms}$). Dropping/marking starts only if minimum sojourn stays above $d_*$ across an entire interval $I$ (ignoring brief bursts); while congestion persists, actions accelerate after the $k$-th drop according to:
  $$
  t_{k+1}=t_k+\frac{I}{\sqrt{k}},\qquad k\ge1,
  $$
  exiting once sojourn drops back below $d_*$.

- **PIE (PI control on queueing delay)**: Periodically samples queueing delay $d_k$ and updates drop probability using both error and trend:
  $$
  p_{k+1}=\operatorname{clip}_{[0,1]}\Bigl(p_k+\alpha(d_k-d_*)+\beta(d_k-d_{k-1})\Bigr).
  $$
  (Full RFC implementations scale the step size by the magnitude of $p_k$ and add burst allowance and idle decay.)

### 7.2 Multi-Flow Queue Scheduling

Assuming non-preemptive packet transmission:

- **Shared FIFO**: All flows share one queue in arrival order; bulk flows filling the buffer force short flows to wait behind the entire backlog.
- **Strict Priority (SP)**: Always serves the highest-priority non-empty queue; minimizes high-priority latency but can starve lower-priority traffic.
- **GPS and WFQ (Weighted Fair Queueing)**: Idealized fluid GPS allocates bandwidth to the active flow set $\mathcal A(t)$ in proportion to weights $\phi_f$:
  $$
  r_f(t)=\frac{\phi_f}{\sum_{j\in\mathcal A(t)}\phi_j}B,\qquad V'(t)=\frac{B}{\sum_{j\in\mathcal A(t)}\phi_j}.
  $$
  WFQ approximates GPS at packet granularity by assigning virtual finish tags $Z_{f,k}=\max\{V(s_{f,k}),Z_{f,k-1}\}+L_{f,k}/\phi_f$ and always serving the waiting packet with the smallest $Z_{f,k}$.
- **DRR (Deficit Round Robin)**: Adds a fixed quantum $Q_f$ to each active flow's deficit counter per round, transmitting head packets while deficit covers packet length and carrying leftover deficit forward (clearing it when a queue empties). Cumulative service stays within one maximum packet size of proportional shares at $O(1)$ per-packet work.
- **FQ-CoDel**: Hashes flows into separate sub-queues, schedules across queues using a modified DRR (prioritizing newly active/sparse flows and allowing deficit to dip temporarily negative), and runs an independent CoDel instance per sub-queue for both flow isolation and low delay.

---

# Part 2 — Summary of Current Implementation

SSCP unifies both synthetic virtual-network testing and WAN trace replay on a **single simulation engine under [`test/sim/`](../../test/sim/vnet.h)**, driving [sscp.c](../../sscp.c) directly. The engine currently implements the **core subset of Part 1**, with remaining extensions to be added as needed.

## 8. Model Coverage Summary

| Part 1 Model | Unified Engine ([`trace.c`](../../test/sim/trace.c) + [`netlink.c`](../../test/sim/netlink.c) + [`vnet.c`](../../test/sim/vnet.c)) | Typical Scenario Settings |
|---|---|---|
| 1. Baseline FIFO & DropTail | **Implemented**: independent per-direction serial egress with internal `uint64_t` nanosecond timing; supports time limit $H$, byte limit $Q$, and packet limit $K$ (lightweight circular `finish_ns` ring) | WAN defaults to forward $H=250\text{ ms}$, unthrottled reverse; synthetic defaults to symmetric links with packet limit $K$ |
| 2. Queueing-theoretic models | Driven by live protocol callbacks (Section 2 serves as analytical reference and probe oracle) | Same |
| 3. Delay jitter & ordering | **Implemented (all modes)**: zero-order hold trace lookup, per-packet independent non-negative random jitter (uniform $U[0,J]$ / exponential $\operatorname{Exp}(\mu)$), explicit extra-delay injection, and per-direction per-flow FIFO toggle `enforce_flow_fifo` | WAN traces model time-correlated in-order wireless jitter (per-flow FIFO enabled); synthetic independent jitter defaults to `preserve_order=0` (reordering allowed) |
| 4. Exogenous loss & blackout | **Implemented (pre- and post-bottleneck)**: per-direction, per-mechanism SplitMix64 RNGs; blackout, pre-bottleneck Bernoulli / CTMC-GE, and post-bottleneck random loss | WAN applies exogenous loss pre-bottleneck; synthetic applies random loss post-bottleneck by default |
| 5. Time-varying bandwidth | **Implemented**: piecewise-constant bandwidth schedules $B(t)$ (exact cross-segment integration for serialization and byte backlog) plus Mahimahi discrete delivery opportunities | Synthetic runs support `--bw-schedule` step changes and periodic schedules; standard suites use fixed rate per run |
| 6. Token bucket | **Policer implemented** (independent per-direction zero-buffer); **Shaper not yet implemented** | Enabled per scenario in WAN or synthetic runs |
| 7. AQM & scheduling | Shared FIFO DropTail per direction; **RED / CoDel / PIE / SP / WFQ / DRR / FQ-CoDel not yet implemented** | Same |

## 9. Unified Engine Architecture

### 9.1 Two-Layer Split

1. **Pure link physics ([`trace.c`](../../test/sim/trace.c) + [`netlink.c`](../../test/sim/netlink.c), zero SSCP dependency)**:
   - `trace` loads v2/v1 CSV traces and performs $O(1)$ monotone zero-order hold lookup;
   - `netlink_step()` executes the Part 1 pipeline directly per packet: trace/static lookup → pre-bottleneck loss → egress service (FIFO / Policer / Mahimahi) → post-bottleneck loss → propagation and optional per-flow ordering, returning exact `deliver_ns` or drop reason. The standalone physics verifier [netsim_probe.c](../../test/wan_baseline/netsim_probe.c) tests this layer directly.
2. **Event-driven shell ([`vnet.c`](../../test/sim/vnet.c), SSCP harness)**:
   - Reuses `lib/rbtree` as the propagation queue keyed by `deliver_ns` (FIFO-stable for equal keys, $O(1)$ earliest-event lookup via `first_node`);
   - [`vnet_step_to()`](../../test/sim/vnet.c#L338) jumps directly to the earliest packet arrival or target tick at a default $1\text{ }\mu\text{s}$ clock, draining forward arrivals, then reverse arrivals, then running protocol timers;
   - Supports deterministic event recording (`vnet_record`) and unified-loop replay (`vnet_replay_open` reusing `vnet_step_to` for bit-for-bit packet/timer equivalence); [case_transfer.c](../../test/virtual/case_transfer.c) automatically writes `fail.repro` on test failure.

### 9.2 Drivers & Accounting Conventions

- **Synthetic virtual suite** ([case_transfer.c](../../test/virtual/case_transfer.c) and `test/virtual/` cases): default $1\text{ }\mu\text{s}$ clock, `wire_overhead = 0`, used for protocol correctness and single-factor experiments.
- **WAN trace baseline** ([wan_bench.c](../../test/wan_baseline/wan_bench.c) + [run_wan_baseline.py](../../test/wan_baseline/run_wan_baseline.py)): loads measured traces on the same `vnet` engine with `wire_overhead = 42` and per-flow FIFO enabled across 34 benchmark scenarios.
- **Comparing across suites**: wire overhead (`+42` vs `+0`), loss placement (pre- vs post-bottleneck), and ordering mode are explicit per-channel fields; check these settings when comparing metrics across experiments.
