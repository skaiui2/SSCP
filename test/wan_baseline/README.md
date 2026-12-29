# Real-WAN Golden Dataset Baseline (`test/wan_baseline/`)

Compact, deterministic real-world trans-Pacific WAN trace benchmark suite (`4.77 MB` total across 33 curated 130–315 s slices harvested Dec 3–29, 2026) plus 5 synthetic policer / shallow-buffer / mixed-FCT / multi-flow checks, wired into GitHub Actions (`.github/workflows/ci.yml`, `wan-baseline` job).

On every push/PR to `main`, CI builds `wan_bench.c` at `-O3 -DNDEBUG`, runs all 38 scenarios across `prob`, `cubic`, and `aimd`, automatically downloads the previous `main` run's `sscp-version-*` archive (`wan/results.json`) for per-CC inline regression diffs, and publishes the Markdown scorecard plus CSV/JSON artifacts.

The unified 1 µs simulator under `test/sim/` (`trace.c` + `netlink.c` + `vnet.c`, see [Simulation Network Model](../../docs/English/SimulationNetworkModel.md)) models per-packet stochastic loss, continuous-time Gilbert-Elliott bursts, explicit long outages, per-flow FIFO delivery clamping, and separate uplink/downlink loss rather than hard-slot replay (calibrated by `verify_netsim.py` invariants T1–T11 and the RFC 6534 bi-packet probe under `tools/wan-probe/`).

## Suite Contents (38 Cases)

### 33 Curated Real-WAN Slices (`traces/`, `4.77 MB` total)
| Trace | Access | Key Characteristics |
|---|---|---|
| `R01_clean_5g.csv` | USB 5G | Clean overnight baseline (`0.0%` loss, `195 ms` RTT) |
| `R19_phone_morning.csv` | Phone Hotspot | Clean morning wireless (`0.2%` loss, `243 ms` RTT) |
| `R14_home_wifi_ripple.csv` | Home Wi-Fi | `3.7%` loss + `50 ms` ambient ripple + `8.3 s` micro-blackout |
| `R24_subpoisson_7pct.csv` | Phone Hotspot | Steady `7.5%` sub-Poisson periodic dropper (`0.34x i.i.d.`) |
| `R32_usb_subpoisson_7pct.csv` | USB 5G | Extreme sub-Poisson `8.1%` periodic dropper (`max_burst = 2`) |
| `R26_peak_9pct.csv` | Phone Hotspot | Evening-peak `9.4%` sub-Poisson fast lane (`0.54x i.i.d.`) |
| `R08_office_wifi_peak.csv` | Office Wi-Fi | Bursty `9.6%` peak loss + `8.9%` reordering |
| `R07_usb_peak.csv` | USB 5G | `22:00` peak-hour hard-slot loss (`~8.5%`) |
| `R17_2000_step_onset.csv` | USB 5G | Exact `20:00:00 CST` carrier step-onset (`+89 ms`, `0.3% → 47%`) |
| `R21_2300_step_off.csv` | Phone Hotspot | Exact `23:00:00 CST` carrier step-off (`-92 ms`, `47% → 0.0%`) |
| `R38_home_wifi_stepoff.csv` | Home Wi-Fi | `23:00` Home Wi-Fi step-off (`-93 ms`, `48% → 3%`, `165 ms` min) |
| `R39_overnight_tier2_to_1.csv` | Home Wi-Fi | Overnight slow-bucket partial step-down (`-86 ms`, `58% → 33%`) |
| `R55_inverse_step_onset.csv` | Home Wi-Fi | Post-`23:00` inverse step-onset (`2%` clean dip → `+119 ms`, `38%` loss) |
| `R57_tier1_to_tier2_61pct.csv` | Home Wi-Fi | `20:00` Tier-1 → Tier-2 secondary step-onset (`+80 ms`, `37% → 61%`) |
| `R40_predawn_lowjitter_21pct.csv` | Home Wi-Fi | Pre-dawn pure high-loss (`26.0%`) with razor-flat jitter (`13 ms` p95) |
| `R25_usb_1s_bloat.csv` | USB 5G | Pure-delay `1.0–2.4 s` cellular bufferbloat (`0.05%` loss) |
| `R43_office_wifi_ul_burst.csv` | Office 5G Wi-Fi | Shared corporate AP UL burst stalls (`5.1%` loss, `1.75 s` UL p95) |
| `R44_office_wifi_iid14pct.csv` | Office 5G Wi-Fi | Pure i.i.d. Bernoulli `13.5%` DL loss (`158 ms` min, `5 ms` UL p95) |
| `R46_office_wifi_peak10pct.csv` | Office 5G Wi-Fi | Evening-peak low-jitter fast lane (`10.1%` loss, `2.7 ms` UL p95) |
| `R61_bipkt_overnight_blk9s.csv` | Home Wi-Fi | RFC 6534 bi-packet `1 ms`-verified i.i.d. (`~20%` loss) + real `9.5 s` macroscopic blackout |
| `R63_bipkt_peak_ge24ms.csv` | Home Wi-Fi | First RFC 6534 bi-packet calibrated CTMC-GE peak micro-burst (`8.6%` DL, `tau_b=24 ms, p_b=0.92, p_g=0.01`) |
| `R64_bipkt_tier1_to_2_excursion.csv` | Home Wi-Fi | RFC 6534 bi-packet `1 ms`-verified i.i.d. (`36%` DL) with full `+/-84 ms` round-trip route excursion |
| `R67_bipkt_midnight_ge14ms.csv` | Home Wi-Fi | RFC 6534 bi-packet calibrated midnight CTMC-GE micro-burst (`8.4%` DL, `tau_b=14 ms, p_b=0.85, p_g=0.005`) + `3.4 s` blackout |
| `R69_bipkt_clean_ul_blk3s.csv` | Home Wi-Fi | RFC 6534 bi-packet `0.00%` DL clean path with periodic `3.2 s` UL-only hard freeze |
| `R70_bipkt_clean_dlbloat1460ms.csv` | Home Wi-Fi | RFC 6534 bi-packet `0.00%` loss clean path with `1.5–2.7 s` DL bufferbloat waves |
| `R71_bipkt_midday_step_ge20ms.csv` | Home Wi-Fi | RFC 6534 bi-packet midday `13:12` step-onset (`+50 ms`, `0% → 7%` DL, CTMC-GE `tau_b=22 ms, p_b=0.85, p_g=0.005`) + `2.8 s` route-switch UL blackout |
| `R72_bipkt_direct_wifi_7pct.csv` | Direct Wi-Fi (No-TUN) | RFC 6534 bi-packet direct Wi-Fi control (`7.7%` DL, `0.00%` UL, `0%` OOO, tight `15.5 ms` p95 extra delay) |
| `R73_bipkt_peak_step_onset.csv` | Home Wi-Fi | First RFC 6534 bi-packet `20:00` exact carrier step-onset (`+92 ms`, `2% → 47%` DL) |
| `R74_bipkt_peak_step_off.csv` | Home Wi-Fi | First RFC 6534 bi-packet `23:00` exact carrier step-off (`-95 ms`, `48% → 0.0%` DL) |
| `R76_bipkt_daytime_slow37_step.csv` | Home Wi-Fi | RFC 6534 bi-packet `1 ms`-verified daytime pure i.i.d. slow-bucket (`39%` DL, `0.94–1.00x` lift) with `+82.7 ms` internal base-RTT jump |
| `R84_bipkt_peak_boxcar_36to63.csv` | Home Wi-Fi | RFC 6534 bi-packet `20:00` exact rectangular boxcar onset (`36% → 63.5%` DL, `1 ms`-verified Bernoulli `1.06–1.07x`) |
| `R85_bipkt_morning_ul_freeze.csv` | Home Wi-Fi | RFC 6534 bi-packet morning uplink-dominant burst freeze (`188` UL blackout slots `≈ 9.4 s`, `0.6%` DL) |
| `R86_bipkt_peak_ge13ms_subp.csv` | Home Wi-Fi | RFC 6534 bi-packet cross-day replicated periodic short-burst dropper (`8.5%` DL, `0.046%` OOO, `tau_b=13 ms`, `7.97x@1 ms → 0.42x@50 ms`) |

### 5 Safety & Concurrency Torture Checks
- `P1_policer_1F_30M` & `P2_policer_2F_30M`: Zero-buffer token-bucket policer (`30 Mbps`, `180 ms`, `32 KB` burst)
- `S1_shallow_8ms_2F`: Shallow `8 ms` drop-tail buffer (`50 Mbps`, `2F`)
- `M1_mixed_fct_R14`: 8 long flows + 50 × 256 KiB short flows on `R14` Home Wi-Fi
- `M2_16f_conv_R14`: 16-flow staggered convergence (4 waves) on `R14` Home Wi-Fi

## Local Usage

```bash
# Run full 38-case suite (prob, cubic, aimd)
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline

# Compare against a previous local run's results.json
python3 test/wan_baseline/run_wan_baseline.py \
  --out build-wan-baseline-new \
  --baseline build-wan-baseline/results.json \
  --baseline-label "previous local run"
```
