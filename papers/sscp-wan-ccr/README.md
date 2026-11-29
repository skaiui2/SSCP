# SSCP-PROB ACM SIGCOMM CCR Artifact & Reproducibility Package

This directory contains the manuscript, figure-generation scripts, raw anonymized experimental CSVs, and deterministic reproduction benchmarks for:

> **SSCP-PROB: Probability-Driven Congestion Control and Low-Overhead Recovery for Lossy Intercontinental WANs**
> *Skai Uijing — ACM SIGCOMM CCR Short Technical Paper*

## Code Provenance

- **Repository**: <https://github.com/skaiui2/SSCP>
- **Core Transport Baseline (`main`)**: commit `254f3f8` (80-environment CI suite: 400/400 PASS + 4×1 GiB, `+15.76%` mean goodput, `-41.9%` median RTOs)
- **WAN-Hardened Core & Relay (`feat/sscp-relay-wan`)**: commit `9062b8e` (protocol implementation used for the 342-run controlled matrix, dynamic-bottleneck benchmarks, and live transcontinental WAN deployments)
- **Immutable Paper & Artifact Snapshot**: git tag `ccr-wan-artifact` on `feat/sscp-relay-wan` containing `papers/sscp-wan-ccr/`
- **Deployed mKCP Baseline Configuration**: `Xray 25.5.16` client ↔ `V2Ray` server with `congestion=true`, `uplinkCapacity=100` MB/s, `downlinkCapacity=100` MB/s, default `mtu=1350`, `tti=50` ms, `readBufferSize=2` MB, `writeBufferSize=2` MB, and `header.type="dtls"`.

---

## Three-Tier Reproducibility Structure

Because live transcontinental public-Internet packet loss is time-varying, this artifact follows ACM SIGCOMM CCR reproducibility practice across three tiers:

### Tier 1 — 100% Deterministic Local Reproduction (~2 min, No VPS Required)
Directly compiles and runs the production `sscp.c` core (`9062b8e`) with fixed seeds inside a 1 ms deterministic timing wheel:

- **`artifact/dynamic_bottleneck.c`** (~10 s): Reproduces **Figure 2(b)** (`50 → 10 → 50 Mbit/s`, `250 ms` RTT, constant `10%` injected random loss, shallow `q=64` and deep `q=256`) and the matched-$W_{\max}=2$\,MiB parameter comparison (`100 → 20 → 100 Mbit/s`, constant `15%` loss, `100/8k` vs `200/16k`).
- **`artifact/multiflow_matrix.c`** (~90 s): Reproduces all **342 runs** (`6` topologies × `5` loss rates × `3` CCAs × `3` seeds + `2/4/8`-flow homogeneous fairness across `q=32` and `q=256`) backing **Figure 3** and **Table 2**.
- **`verify_tables.py`** (< 1 s): Recomputes every aggregate statistic in **Table 1**, **Table 2**, **Figure 1(b)**, **Figure 2**, and **Figure 3** directly from `data/*.csv`, confirming zero excluded/zero-byte samples under $A_{\mathrm{delivered}}$.
- **`build_figures.py`** (< 3 s): Regenerates all three publication vector PDF figures (`figures/fig1_*.pdf`, `fig2_*.pdf`, `fig3_*.pdf`) directly from `data/*.csv`.

**Quick Start (Linux / macOS / MSYS2)**:
```bash
# Quick check (~15 s): dynamic bottleneck + table verification + figure rebuild
bash papers/sscp-wan-ccr/artifact/run_all.sh

# Full deterministic check (~2 min): also re-runs all 342 matrix simulations
RUN_MATRIX=1 bash papers/sscp-wan-ccr/artifact/run_all.sh
```

**Quick Start (Windows PowerShell)**:
```powershell
.\papers\sscp-wan-ccr\artifact\run_all.ps1
# Or include all 342 matrix runs:
.\papers\sscp-wan-ccr\artifact\run_all.ps1 -RunMatrix
```

### Tier 2 — Archived Raw Anonymized Public-WAN Datasets (`data/`)
All live transcontinental US-West↔China cellular measurements and 100 ms VPS telemetry traces are archived verbatim (zero credentials, zero IPs) for full auditability:

| Paper Element | Archived Raw CSV(s) | Verification / Plot Script |
| :--- | :--- | :--- |
| **Table 1** (Exp 1: Pure 5-CCA) | `data/wan-5cca-interleaved-20261128.csv` | `verify_tables.py` |
| **Table 1 & Fig. 1(b)** (4-Stage Ablation S0–S3) | `data/wan-merged-benchmark-20261128.csv`, `wan-kcp-vs-prob-tuned-*.csv`, `wan-kcp-vs-prob-rtxcool-*.csv`, `wan-kcp-vs-prob-final-*.csv` | `verify_tables.py`, `build_figures.py` |
| **Table 1 & Fig. 1(a)** (Exp 9 & Exp 11 MTU-1280 5-rnd) | `data/wan-bbr-kcp-sscp-5rnd-20261128.csv`, `data/wan-bbr-mtu1280-clean-5rnd-20261128.csv` | `verify_tables.py`, `build_figures.py` |
| **Fig. 2(a)** (Live 100 ms VPS Closed-Loop Traces) | `data/trace-vps-prob-100-8k-e658063-r1.csv` (captured on `9062b8e`, $W_{\max}=2$\,MiB; legacy filename), `data/trace-vps-prob-200-16k-e658063-r1.csv` (`e658063`, $W_{\max}=4$\,MiB) | `verify_tables.py`, `build_figures.py` |
| **Fig. 2(b)** (Dynamic Bottleneck Responsiveness) | `data/dyn_100_8k_q64_loss10.csv`, `dyn_100_8k_q256_loss10.csv`, `dyn_100_8k_q256_loss15.csv`, `dyn_200_16k_q256_loss15.csv` | `artifact/dynamic_bottleneck.c`, `build_figures.py` |
| **Fig. 3 & Table 2** (342-Run Matrix & Fairness) | `data/virtual-multiflow-matrix-9062b8e.csv` | `artifact/multiflow_matrix.c`, `verify_tables.py`, `build_figures.py` |

### Tier 3 — Single-Host Linux `netem` Qualitative Reproduction (`artifact/run_netem_demo.sh`)
Evaluators without a transcontinental VPS/cellular link can reproduce high-loss, long-RTT (`250 ms`, `15%` bidirectional loss, `MTU=1280`) transfers with exact kernel `iptables` IP-layer byte accounting on a single Linux host:
```bash
sudo SSCP_RELAY=/path/to/sscp-relay bash papers/sscp-wan-ccr/artifact/run_netem_demo.sh
```

---

## Building the Paper PDF
Requires TeX Live (`pdflatex`) and Python 3 (`matplotlib`, `numpy`):
```bash
cd papers/sscp-wan-ccr
python3 build_figures.py
pdflatex -interaction=nonstopmode sscp_wan_ccr.tex
pdflatex -interaction=nonstopmode sscp_wan_ccr.tex
```

## Privacy & Security Audit
All scripts and datasets in `papers/sscp-wan-ccr/` are fully sanitized and contain **no** IP addresses, passwords, pre-shared keys, or proxy UUIDs.
