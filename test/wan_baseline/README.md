# Real-WAN Golden Dataset Baseline (`test/wan_baseline/`)

Compact, deterministic real-world trans-Pacific WAN trace benchmark suite organized **normal-first** (`48` curated slices: **28 normal everyday primary regimes placed first** + 20 extreme/anomaly stress reference regimes) plus 5 synthetic policer / shallow-buffer / mixed-FCT / multi-flow safety checks (**53 scenarios total**), wired into GitHub Actions (`.github/workflows/ci.yml`, `wan-baseline` job).

On every push/PR to `main`, CI builds `wan_bench.c` at `-O3 -DNDEBUG`, runs all 53 scenarios across `prob`, `cubic`, and `aimd`, reports **Normal Primary (28)** separately from **Extreme / Anomaly (20)** and **Overall (53)**, automatically downloads the previous `main` run's `sscp-version-*` archive (`wan/results.json`) for per-CC inline regression diffs, and publishes the Markdown scorecard plus CSV/JSON artifacts.

The unified 1 µs simulator under `test/sim/` (`trace.c` + `netlink.c` + `vnet.c`, see [Simulation Network Model](../../docs/English/SimulationNetworkModel.md)) models per-packet stochastic loss, continuous-time Gilbert-Elliott bursts, explicit long outages, per-flow FIFO delivery clamping, and separate uplink/downlink loss rather than hard-slot replay (calibrated by `verify_netsim.py` invariants T1–T11 and the RFC 6534 bi-packet probe under `tools/wan-probe/`).

## Suite Contents (53 Cases, Normal-First)

### 1. Normal Everyday Real-WAN Primary Baseline (28 Cases — Optimization Focus)

#### 1A. RFC 6534 Bi-Packet Verified Normal Regimes (18 Cases)
| Trace | Access | Key Characteristics |
|---|---|---|
| `R62_bipkt_morning_clean.csv` | Home Wi-Fi | Bi-packet clean morning fast lane (`0.0%` DL, `188/201 ms`) |
| `R92_bipkt_direct_usb_clean.csv` | Direct USB 5G | Bi-packet direct USB 5G no-TUN clean control (`0.03%` loss, `3.5%` real 5G OOO) |
| `R83_bipkt_direct_wifi_ooo.csv` | Direct Wi-Fi | Bi-packet direct Wi-Fi no-TUN low-loss (`0.9%`, `5.6%` OOO, `194/210 ms`) |
| `R96_bipkt_newyear_morning_ge2pct.csv` | Home Wi-Fi | Bi-packet morning low-loss GE burst (`2.0%` DL, `181/197 ms`) |
| `R78_bipkt_afternoon_fast2pct.csv` | Home Wi-Fi | Bi-packet afternoon fast lane (`2.5%` DL / `0.3%` UL, `189/211 ms`) |
| `R77_bipkt_ecmp_fast6pct.csv` | Home Wi-Fi | Bi-packet afternoon ECMP fast lane (`2.5%` DL / `0.3%` UL, `169/191 ms`) |
| `R91_bipkt_midnight_fast5pct.csv` | Home Wi-Fi | Bi-packet midnight fast lane (`3.6%` DL / `0.5%` UL, `191/211 ms`) |
| `R87_bipkt_late_fast5pct.csv` | Home Wi-Fi | Bi-packet late-night zero-OOO fast lane (`5.5%` DL, `182/204 ms`) |
| `R97_bipkt_newyear_aft_fast6pct.csv` | Home Wi-Fi | Bi-packet Jan-1 afternoon fast lane w/ OOO (`5.3%` DL / `0.7%` UL, `170/190 ms`) |
| `R98_bipkt_newyear_aft_0ooo_6pct.csv` | Home Wi-Fi | Bi-packet Jan-1 afternoon zero-OOO fast lane (`5.3%` DL / `0.4%` UL, `204/230 ms`) |
| `R95_bipkt_newyear_mid_ge6pct.csv` | Home Wi-Fi | Bi-packet New Year midnight loaded fast lane (`4.4%` DL / `1.4%` UL) |
| `R72_bipkt_direct_wifi_7pct.csv` | Direct Wi-Fi | Bi-packet direct Wi-Fi no-TUN control (`7.7%` DL, `0%` OOO, tight RTT) |
| `R75_bipkt_midnight_fast7pct.csv` | Home Wi-Fi | Bi-packet midnight fast lane (`7.9%` DL / `0.6%` UL, `208/227 ms`) |
| `R63_bipkt_peak_ge24ms.csv` | Home Wi-Fi | Bi-packet peak CTMC-GE fast lane (`8.6%` DL, `tau_b=24 ms`) |
| `R86_bipkt_peak_ge13ms_subp.csv` | Home Wi-Fi | Bi-packet peak periodic short-burst (`8.5%` DL, `tau_b=13 ms`) |
| `R99_bipkt_newyear_prepeak_ge10pct.csv` | Home Wi-Fi | Bi-packet Jan-1 pre-peak pure-DL GE (`9.3%` DL, `0%` UL, `tau_b=20 ms`) |
| `R65_bipkt_peak_periodic10pct.csv` | Home Wi-Fi | Bi-packet peak quasi-periodic fast lane (`9.6%` DL, `tau_b=15 ms`) |
| `R82_bipkt_peak_ge7ms.csv` | Home Wi-Fi | Bi-packet peak short-burst dropper (`10.2%` DL, `tau_b=7 ms`) |

#### 1B. Classic Everyday Normal Regimes (10 Cases)
| Trace | Access | Key Characteristics |
|---|---|---|
| `R01_clean_5g.csv` | USB 5G | Clean overnight baseline (`0.0%` loss, `195 ms` RTT) |
| `R19_phone_morning.csv` | Phone Hotspot | Clean morning wireless (`0.2%` loss, `243 ms` RTT) |
| `R14_home_wifi_ripple.csv` | Home Wi-Fi | `3.7%` loss + `50 ms` ambient ripple |
| `R24_subpoisson_7pct.csv` | Phone Hotspot | Steady `7.5%` sub-Poisson periodic dropper (`0.34x i.i.d.`) |
| `R32_usb_subpoisson_7pct.csv` | USB 5G | Extreme sub-Poisson `8.1%` periodic dropper (`max_burst = 2`) |
| `R07_usb_peak.csv` | USB 5G | `22:00` peak-hour fast lane (`~8.5%`) |
| `R26_peak_9pct.csv` | Phone Hotspot | Evening-peak `9.4%` sub-Poisson fast lane (`0.54x i.i.d.`) |
| `R08_office_wifi_peak.csv` | Office Wi-Fi | Bursty `9.6%` peak loss + `8.9%` reordering |
| `R46_office_wifi_peak10pct.csv` | Office 5G Wi-Fi | Evening-peak low-jitter fast lane (`10.1%` loss, `2.7 ms` UL p95) |
| `R44_office_wifi_iid14pct.csv` | Office 5G Wi-Fi | Pure i.i.d. Bernoulli `13.5%` DL loss (`158 ms` min, `5 ms` UL p95) |

### 2. Extreme / Anomaly Real-WAN Stress Reference (20 Cases)
| Trace | Access | Key Characteristics |
|---|---|---|
| `R17_2000_step_onset.csv` | USB 5G | Exact `20:00:00 CST` carrier step-onset (`+89 ms`, `0.3% → 47%`) |
| `R21_2300_step_off.csv` | Phone Hotspot | Exact `23:00:00 CST` carrier step-off (`-92 ms`, `47% → 0.0%`) |
| `R38_home_wifi_stepoff.csv` | Home Wi-Fi | `23:00` Home Wi-Fi step-off (`-93 ms`, `48% → 3%`, `165 ms` min) |
| `R39_overnight_tier2_to_1.csv` | Home Wi-Fi | Overnight slow-bucket partial step-down (`-86 ms`, `58% → 33%`) |
| `R55_inverse_step_onset.csv` | Home Wi-Fi | Post-`23:00` inverse step-onset (`2%` clean dip → `+119 ms`, `38%` loss) |
| `R57_tier1_to_tier2_61pct.csv` | Home Wi-Fi | `20:00` Tier-1 → Tier-2 secondary step-onset (`+80 ms`, `37% → 61%`) |
| `R40_predawn_lowjitter_21pct.csv` | Home Wi-Fi | Pre-dawn pure high-loss (`26.0%`) with razor-flat jitter (`13 ms` p95) |
| `R25_usb_1s_bloat.csv` | USB 5G | Pure-delay `1.0–2.4 s` cellular bufferbloat (`0.05%` loss) |
| `R43_office_wifi_ul_burst.csv` | Office 5G Wi-Fi | Shared corporate AP UL burst stalls (`5.1%` loss, `1.75 s` UL p95) |
| `R61_bipkt_overnight_blk9s.csv` | Home Wi-Fi | Bi-packet `1 ms`-verified i.i.d. (`~20%` loss) + real `9.5 s` blackout |
| `R64_bipkt_tier1_to_2_excursion.csv` | Home Wi-Fi | Bi-packet `1 ms`-verified i.i.d. (`36%` DL) with `+/-84 ms` route excursion |
| `R67_bipkt_midnight_ge14ms.csv` | Home Wi-Fi | Bi-packet midnight CTMC-GE (`8.4%` DL, `tau_b=14 ms`) + `3.4 s` blackout |
| `R69_bipkt_clean_ul_blk3s.csv` | Home Wi-Fi | Bi-packet `0.00%` DL clean path with periodic `3.2 s` UL hard freeze |
| `R70_bipkt_clean_dlbloat1460ms.csv` | Home Wi-Fi | Bi-packet `0.00%` loss clean path with `1.5–2.7 s` DL bufferbloat waves |
| `R71_bipkt_midday_step_ge20ms.csv` | Home Wi-Fi | Bi-packet midday `13:12` step (`+50 ms`, `0% → 7%` DL, `tau_b=22 ms`) + `2.8 s` UL blackout |
| `R73_bipkt_peak_step_onset.csv` | Home Wi-Fi | Bi-packet `20:00` exact carrier step-onset (`+92 ms`, `2% → 47%` DL) |
| `R74_bipkt_peak_step_off.csv` | Home Wi-Fi | Bi-packet `23:00` exact carrier step-off (`-95 ms`, `48% → 0.0%` DL) |
| `R76_bipkt_daytime_slow37_step.csv` | Home Wi-Fi | Bi-packet daytime `1 ms`-verified i.i.d. slow-bucket (`39%` DL) + `+82.7 ms` step |
| `R84_bipkt_peak_boxcar_36to63.csv` | Home Wi-Fi | Bi-packet `20:00` exact rectangular boxcar onset (`36% → 63.5%` DL) |
| `R85_bipkt_morning_ul_freeze.csv` | Home Wi-Fi | Bi-packet morning UL-dominant burst freeze (`9.4 s` UL blackout) |

### 3. Synthetic Policer, Shallow-Buffer & Multi-Flow Safety Checks (5 Cases)
- `P1_policer_1F_30M` & `P2_policer_2F_30M`: Zero-buffer token-bucket policer (`30 Mbps`, `180 ms`, `32 KB` burst)
- `S1_shallow_8ms_2F`: Shallow `8 ms` drop-tail buffer (`50 Mbps`, `2F`)
- `M1_mixed_fct_R14`: 8 long flows + 50 × 256 KiB short flows on `R14` Home Wi-Fi
- `M2_16f_conv_R14`: 16-flow staggered convergence (4 waves) on `R14` Home Wi-Fi

## Local Usage

```bash
# Run full 53-case suite (prob, cubic, aimd)
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline

# Compare against a previous local run's results.json
python3 test/wan_baseline/run_wan_baseline.py \
  --out build-wan-baseline-new \
  --baseline build-wan-baseline/results.json \
  --baseline-label "previous local run"
```
