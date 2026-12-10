# Real-WAN Golden Dataset Baseline (`test/wan_baseline/`)

> [!NOTE]
> **Scope & Branch Attribution:** These real-world trans-Pacific WAN traces were collected for and evaluated against our cross-continental WAN development branch (`feat/sscp-relay-wan-v2`). The baseline `SSCP_CC_PROB` (`prob`) algorithm currently on `main` was **not** designed for trans-continental high-loss wireless WAN links — its numbers in `baseline.json` serve strictly as an unmodified `main` reference baseline for CI comparison.

Compact, deterministic real-world trans-Pacific WAN trace benchmark suite (`1.04 MB` total across 10 curated 130–180 s slices harvested Dec 3–10, 2026) plus 5 synthetic policer / shallow-buffer / mixed-FCT / multi-flow checks, wired into GitHub Actions (`.github/workflows/wan-baseline.yml`).

## Suite Contents (15 Cases)

### 10 Curated Real-WAN Slices (`traces/`, `1.04 MB` total)
| Trace | Access | Key Characteristics |
|---|---|---|
| `R01_clean_5g.csv` | USB 5G | Clean overnight baseline (`0.0%` loss, `195 ms` RTT) |
| `R19_phone_morning.csv` | Phone Hotspot | Clean morning wireless (`0.2%` loss, `243 ms` RTT) |
| `R14_home_wifi_ripple.csv` | Home Wi-Fi | `3.7%` loss + `50 ms` ambient ripple + `8.3 s` micro-blackout |
| `R24_subpoisson_7pct.csv` | Phone Hotspot | Steady `7.5%` sub-Poisson periodic dropper (`0.34x i.i.d.`) |
| `R26_peak_9pct.csv` | Phone Hotspot | Evening-peak `9.4%` sub-Poisson fast lane (`0.54x i.i.d.`) |
| `R08_office_wifi_peak.csv` | Office Wi-Fi | Bursty `9.6%` peak loss + `8.9%` reordering |
| `R07_usb_peak.csv` | USB 5G | `22:00` peak-hour hard-slot loss (`~8.5%`) |
| `R17_2000_step_onset.csv` | USB 5G | Exact `20:00:00 CST` carrier step-onset (`+89 ms`, `0.3% → 47%`) |
| `R21_2300_step_off.csv` | Phone Hotspot | Exact `23:00:00 CST` carrier step-off (`-92 ms`, `47% → 0.0%`) |
| `R25_usb_1s_bloat.csv` | USB 5G | Pure-delay `1.0–2.4 s` cellular bufferbloat (`0.05%` loss) |

### 5 Safety & Concurrency Torture Checks
- `P1_policer_1F_30M` & `P2_policer_2F_30M`: Zero-buffer token-bucket policer (`30 Mbps`, `180 ms`, `32 KB` burst)
- `S1_shallow_8ms_2F`: Shallow `8 ms` drop-tail buffer (`50 Mbps`, `2F`)
- `M1_mixed_fct_R14`: 8 long flows + 50 × 256 KiB short flows on `R14` Home Wi-Fi
- `M2_16f_conv_R14`: 16-flow staggered convergence (4 waves) on `R14` Home Wi-Fi

## Local Usage

```bash
# Run full suite (prob, cubic, aimd) and compare against baseline.json
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline

# Update baseline.json after an intentional protocol change
python3 test/wan_baseline/run_wan_baseline.py --out build-wan-baseline --update-baseline
```
