"""Unified SSCP-SWEEP-v1 analyzer, Bode demodulator, paired diff, and Radar/Bode plotter."""
from __future__ import annotations

import csv
import json
import math
from collections import defaultdict
from pathlib import Path
from statistics import mean, median
from typing import Any

PAIR_KEY_FIELDS = (
    "matrix", "scenario", "mode", "mode2", "flows", "mbps", "rev_mbps",
    "rtt", "rtt2", "qmode", "queue_pkts", "policer_burst", "loss_ppm",
    "ge_loss_ppm", "ge_burst_ms", "rev_loss_ppm", "jitter_mode", "jitter_ms",
    "preserve_order", "sine_period_s", "stagger_ms", "duration_s", "steady_s", "seed",
)

PROTO_COLORS = {
    "sscp-prob": "#1f77b4",
    "sscp-cubic": "#2ca02c",
    "sscp-aimd": "#17becf",
    "tcp-bbr": "#ff7f0e",
    "tcp-cubic": "#d62728",
    "tcp-reno": "#9467bd",
    "kcp-nocc": "#8c564b",
}


def fnum(row: dict[str, Any], key: str, default: float | None = None) -> float | None:
    val = row.get(key)
    if val in (None, "", "null", "None", "UNKNOWN"):
        return default
    try:
        v = float(val)
        return v if math.isfinite(v) else default
    except (TypeError, ValueError):
        return default


def inum(row: dict[str, Any], key: str, default: int = 0) -> int:
    v = fnum(row, key)
    return int(round(v)) if v is not None else default


def pair_key(row: dict[str, Any]) -> tuple[Any, ...]:
    out = []
    for k in PAIR_KEY_FIELDS:
        v = row.get(k, "")
        if k in ("flows", "mbps", "rev_mbps", "rtt", "rtt2", "queue_pkts", "policer_burst",
                 "loss_ppm", "ge_loss_ppm", "rev_loss_ppm", "preserve_order",
                 "stagger_ms", "duration_s", "steady_s", "seed"):
            out.append(inum(row, k, 0))
        elif k in ("ge_burst_ms", "jitter_ms", "sine_period_s"):
            fv = fnum(row, k, 0.0)
            out.append(round(fv if fv is not None else 0.0, 3))
        else:
            out.append(str(v if v is not None else ""))
    return tuple(out)


def compute_bode_from_series(
    series_path: Path,
    base_mbps: float,
    alpha: float,
    period_s: float,
    steady_s: float,
    duration_s: float,
) -> dict[str, float | None]:
    """Quadrature lock-in demodulation per SSCP-SWEEP-v1 Section 6.2.5."""
    if not series_path.exists() or period_s <= 0.0 or alpha <= 0.0 or base_mbps <= 0.0:
        return {"bode_gain_lin": None, "bode_gain_db": None, "bode_phase_deg": None}

    by_t: dict[int, int] = defaultdict(int)
    with series_path.open(encoding="utf-8", newline="") as fp:
        for r in csv.DictReader(fp):
            t_us = int(r["us"])
            by_t[t_us] += int(r["received"])

    times = sorted(by_t)
    if len(times) < 4:
        return {"bode_gain_lin": None, "bode_gain_db": None, "bode_phase_deg": None}

    t_steady_us = int(round(steady_s * 1e6))
    t_end_us = int(round(duration_s * 1e6))
    samples: list[tuple[float, float, float]] = []
    for i in range(1, len(times)):
        t0, t1 = times[i - 1], times[i]
        if t1 <= t_steady_us or t0 >= t_end_us:
            continue
        dt_s = (t1 - t0) * 1e-6
        if dt_s <= 0.0:
            continue
        t_mid = 0.5 * (t0 + t1) * 1e-6
        y_mbps = max(0.0, (by_t[t1] - by_t[t0]) * 8.0 / (dt_s * 1e6))
        samples.append((t_mid, y_mbps, dt_s))

    if len(samples) < 4:
        return {"bode_gain_lin": None, "bode_gain_db": None, "bode_phase_deg": None}

    total_dt = sum(dt for _, _, dt in samples)
    y_mean = sum(y * dt for _, y, dt in samples) / total_dt
    omega = 2.0 * math.pi / period_s

    y_re = y_im = u_re = u_im = 0.0
    for t_mid, y_val, dt in samples:
        u_ac = base_mbps * alpha * math.sin(omega * t_mid)
        y_ac = y_val - y_mean
        c = math.cos(omega * t_mid)
        s = math.sin(omega * t_mid)
        y_re += y_ac * c * dt
        y_im -= y_ac * s * dt
        u_re += u_ac * c * dt
        u_im -= u_ac * s * dt

    u_mag2 = u_re * u_re + u_im * u_im
    if u_mag2 <= 1e-12:
        return {"bode_gain_lin": None, "bode_gain_db": None, "bode_phase_deg": None}

    h_re = (y_re * u_re + y_im * u_im) / u_mag2
    h_im = (y_im * u_re - y_re * u_im) / u_mag2
    gain = math.hypot(h_re, h_im)
    gain_db = 20.0 * math.log10(max(gain, 1e-6))
    phase_deg = math.degrees(math.atan2(h_im, h_re))
    return {
        "bode_gain_lin": round(gain, 4),
        "bode_gain_db": round(gain_db, 2),
        "bode_phase_deg": round(phase_deg, 1),
    }


def _safe_mean(vals: list[float]) -> float | None:
    return mean(vals) if vals else None


def compute_radar_scores(rows: list[dict[str, Any]]) -> tuple[dict[str, dict[str, float | None]], dict[str, dict[str, float | None]]]:
    """Compute Radar A (throughput retention) and Radar B (quality & control) per protocol."""
    passing = [r for r in rows if r.get("status") == "PASS"]
    protos = sorted({str(r["mode"]) for r in passing if str(r.get("mode2", "none")) in ("", "none")})

    rays_a = [
        "High BDP", "Shallow Q", "Deep Q", "AQM+Loss", "IID Loss\n10-20%",
        "GE Burst", "Jitter/OOO", "Policer", "Multi-Flow", "Coex Share", "Hetero RTT",
    ]
    rays_b = ["Low Queue", "Wire Eff", "Fairness", "Anti-Starve", "Bode BW"]
    radar_a: dict[str, dict[str, float | None]] = {p: {k: None for k in rays_a} for p in protos}
    radar_b: dict[str, dict[str, float | None]] = {p: {k: None for k in rays_b} for p in protos}

    for p in protos:
        sp = [r for r in passing if r.get("mode") == p and str(r.get("mode2", "none")) in ("", "none")]

        def util_of(pred) -> float | None:
            vs = [min(1.0, max(0.0, (fnum(r, "util_pct") or 0.0) / 100.0)) for r in sp if pred(r)]
            return _safe_mean(vs)

        radar_a[p]["High BDP"] = util_of(lambda r: r.get("matrix") in ("M1a", "M1b", "C1") and inum(r, "rtt") >= 180 and inum(r, "loss_ppm") == 0 and inum(r, "ge_loss_ppm") == 0)
        radar_a[p]["Shallow Q"] = util_of(lambda r: r.get("matrix") == "M2" and r.get("qmode") == "droptail" and (fnum(r, "qbdp") or 1.0) <= 0.25)
        radar_a[p]["Deep Q"] = util_of(lambda r: r.get("matrix") in ("M2", "C2") and r.get("qmode") == "droptail" and (fnum(r, "qbdp") or 0.0) >= 4.0 and inum(r, "loss_ppm") == 0)
        radar_a[p]["AQM+Loss"] = util_of(lambda r: r.get("matrix") == "M2" and r.get("qmode") in ("fqcodel", "pie") and inum(r, "loss_ppm") > 0)
        radar_a[p]["IID Loss\n10-20%"] = util_of(lambda r: r.get("matrix") in ("M1b", "C3") and inum(r, "loss_ppm") >= 100000)
        radar_a[p]["GE Burst"] = util_of(lambda r: inum(r, "ge_loss_ppm") > 0)
        radar_a[p]["Jitter/OOO"] = util_of(lambda r: r.get("matrix") == "M3" and r.get("jitter_mode", "none") != "none")
        radar_a[p]["Policer"] = util_of(lambda r: r.get("qmode") == "policer" or inum(r, "policer_burst") > 0)
        radar_a[p]["Multi-Flow"] = util_of(lambda r: r.get("matrix") == "M4" and inum(r, "flows", 1) >= 4)
        radar_a[p]["Hetero RTT"] = util_of(lambda r: r.get("matrix") == "M6" and inum(r, "rtt2") > 0)

        # Coexistence share from M5 rows where p participates as mode or mode2
        coex_shares = []
        for r in passing:
            if r.get("matrix") != "M5":
                continue
            if r.get("mode") == p and fnum(r, "a_share_pct") is not None:
                coex_shares.append(min(1.0, max(0.0, (fnum(r, "a_share_pct") or 0.0) / 100.0)))
            elif r.get("mode2") == p and fnum(r, "b_share_pct") is not None:
                coex_shares.append(min(1.0, max(0.0, (fnum(r, "b_share_pct") or 0.0) / 100.0)))
        radar_a[p]["Coex Share"] = _safe_mean(coex_shares)

        # Radar B: quality & control (pure dimensionless physical formulas)
        q_scores = []
        eff_scores = []
        jain_scores = []
        starve_scores = []
        for r in sp:
            qd95 = fnum(r, "qdelay_p95_ms")
            rtt = max(1.0, float(inum(r, "rtt", 100)))
            if qd95 is not None:
                q_scores.append(1.0 / (1.0 + max(0.0, qd95) / rtt))
            amp = fnum(r, "offer_amp") or fnum(r, "wire_amp")
            if amp is not None and amp > 0.0:
                eff_scores.append(min(1.0, 1.0 / amp))
            n = inum(r, "flows", 1)
            if n > 1:
                jv = fnum(r, "jain")
                if jv is not None:
                    jain_scores.append(min(1.0, max(0.0, jv)))
                zf = inum(r, "zero_flows", 0)
                starve_scores.append(max(0.0, 1.0 - zf / float(n)))

        bode_rows = [r for r in sp if r.get("matrix") == "M7" and fnum(r, "bode_gain_lin") is not None]
        bode_scores = [min(1.0, max(0.0, fnum(r, "bode_gain_lin") or 0.0)) for r in bode_rows]

        radar_b[p]["Low Queue"] = _safe_mean(q_scores)
        radar_b[p]["Wire Eff"] = _safe_mean(eff_scores)
        radar_b[p]["Fairness"] = _safe_mean(jain_scores)
        radar_b[p]["Anti-Starve"] = _safe_mean(starve_scores)
        radar_b[p]["Bode BW"] = _safe_mean(bode_scores)

    return radar_a, radar_b


def compute_operating_limits(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Find first critical threshold crossing per protocol across key vectors."""
    passing = [r for r in rows if r.get("status") == "PASS" and str(r.get("mode2", "none")) in ("", "none")]
    protos = sorted({str(r["mode"]) for r in passing})
    limits = []
    for p in protos:
        sp = [r for r in passing if r.get("mode") == p]
        # M1b intercontinental i.i.d. loss threshold where Util < 50%
        iid = sorted(
            [r for r in sp if r.get("matrix") in ("M1b", "C3") and inum(r, "rtt") >= 180 and inum(r, "ge_loss_ppm") == 0],
            key=lambda r: inum(r, "loss_ppm"),
        )
        loss_50 = "none"
        for r in iid:
            u = fnum(r, "util_pct")
            if u is not None and u < 50.0:
                loss_50 = f"{inum(r, 'loss_ppm') / 10000:g}% ({u:.1f}%)"
                break
        # Max OfferAmp observed
        amps = [(fnum(r, "offer_amp") or fnum(r, "wire_amp") or 0.0, r.get("scenario", "")) for r in sp]
        max_amp, max_amp_scen = max(amps, default=(0.0, "-"))
        # Worst multi-flow Jain & max zero_flows
        mf = [r for r in sp if inum(r, "flows", 1) > 1]
        min_jain = min((fnum(r, "jain") for r in mf if fnum(r, "jain") is not None), default=None)
        max_zero = max((inum(r, "zero_flows") for r in mf), default=0)
        # M7 Bode mean gain
        bode_g = [fnum(r, "bode_gain_db") for r in sp if r.get("matrix") == "M7" and fnum(r, "bode_gain_db") is not None]
        limits.append({
            "mode": p,
            "loss_util_lt_50": loss_50,
            "max_offer_amp": f"{max_amp:.2f}x ({max_amp_scen})" if max_amp > 0 else "-",
            "min_mf_jain": f"{min_jain:.3f}" if min_jain is not None else "-",
            "max_zero_flows": max_zero,
            "bode_avg_db": f"{mean(bode_g):+.1f} dB" if bode_g else "-",
        })
    return limits


def render_plots(rows: list[dict[str, Any]], out_dir: Path) -> list[Path]:
    """Generate dual Radar Chart (A+B) and M7 Bode Plot if matplotlib is available."""
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        import numpy as np
    except Exception:
        return []

    out_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    radar_a, radar_b = compute_radar_scores(rows)
    protos = list(radar_a.keys())

    # 1. Dual Radar Chart (A + B)
    if protos:
        fig = plt.figure(figsize=(14, 6.2), dpi=140)
        for idx, (title, rdata) in enumerate(
            [("Radar A: Throughput Retention (Util / 100)", radar_a),
             ("Radar B: Transport Quality & Control", radar_b)],
            start=1,
        ):
            all_axes = list(next(iter(rdata.values())).keys())
            axes = [ax for ax in all_axes if any(rdata[p][ax] is not None for p in protos)]
            if len(axes) < 3:
                continue
            angles = np.linspace(0, 2 * np.pi, len(axes), endpoint=False).tolist()
            angles += angles[:1]
            ax = fig.add_subplot(1, 2, idx, polar=True)
            ax.set_theta_offset(np.pi / 2)
            ax.set_theta_direction(-1)
            ax.set_xticks(angles[:-1])
            ax.set_xticklabels(axes, fontsize=8)
            ax.set_ylim(0, 1.05)
            ax.set_yticks([0.2, 0.4, 0.6, 0.8, 1.0])
            ax.set_yticklabels(["0.2", "0.4", "0.6", "0.8", "1.0"], fontsize=7)
            ax.grid(True, linestyle="--", alpha=0.45)
            for p in protos:
                vals = [rdata[p][k] if rdata[p][k] is not None else 0.0 for k in axes]
                vals += vals[:1]
                col = PROTO_COLORS.get(p)
                ax.plot(angles, vals, label=p, linewidth=2.0, color=col)
                ax.fill(angles, vals, alpha=0.08, color=col)
            ax.set_title(title, pad=18, fontsize=11, fontweight="bold")
            if idx == 1:
                ax.legend(loc="upper right", bbox_to_anchor=(-0.12, 1.12), fontsize=8)
        fig.tight_layout()
        for ext in ("png", "svg"):
            dest = out_dir / f"radar_ab.{ext}"
            fig.savefig(dest, bbox_inches="tight")
            written.append(dest)
        plt.close(fig)

    # 2. M7 Bode Plot
    bode_rows = [
        r for r in rows
        if r.get("status") == "PASS" and r.get("matrix") == "M7"
        and fnum(r, "sine_period_s") and fnum(r, "bode_gain_db") is not None
    ]
    if bode_rows:
        fig, (ax_mag, ax_ph) = plt.subplots(2, 1, figsize=(8.5, 6.5), sharex=True, dpi=140)
        by_p: dict[str, list[tuple[float, float, float]]] = defaultdict(list)
        for r in bode_rows:
            tp = fnum(r, "sine_period_s") or 1.0
            rtt_s = max(0.001, inum(r, "rtt", 100) / 1000.0)
            fnorm = rtt_s / tp  # dimensionless f * R0
            by_p[str(r["mode"])].append((fnorm, fnum(r, "bode_gain_db") or 0.0, fnum(r, "bode_phase_deg") or 0.0))
        for p in sorted(by_p):
            pts = sorted(by_p[p])
            # average duplicate frequencies if multiple Q/RTT slices exist
            agg: dict[float, list[tuple[float, float]]] = defaultdict(list)
            for fn, gdb, ph in pts:
                agg[round(fn, 6)].append((gdb, ph))
            xs = sorted(agg)
            mags = [mean(v[0] for v in agg[x]) for x in xs]
            phs = [mean(v[1] for v in agg[x]) for x in xs]
            col = PROTO_COLORS.get(p)
            ax_mag.plot(xs, mags, marker="o", linewidth=2.0, label=p, color=col)
            ax_ph.plot(xs, phs, marker="o", linewidth=2.0, label=p, color=col)
        ax_mag.axhline(-3.0, color="gray", linestyle="--", linewidth=1.0, label="-3 dB")
        ax_mag.set_xscale("log")
        ax_mag.set_ylabel("Magnitude |H(jw)| (dB)")
        ax_mag.set_title("M7 Control-Theoretic Frequency Response (Bode Plot)")
        ax_mag.grid(True, which="both", linestyle=":", alpha=0.5)
        ax_mag.legend(fontsize=8, ncol=2)
        ax_ph.set_xscale("log")
        ax_ph.set_xlabel("Normalized Frequency f * R0 (cycles / RTT)")
        ax_ph.set_ylabel("Phase Angle (deg)")
        ax_ph.grid(True, which="both", linestyle=":", alpha=0.5)
        fig.tight_layout()
        for ext in ("png", "svg"):
            dest = out_dir / f"bode_m7.{ext}"
            fig.savefig(dest, bbox_inches="tight")
            written.append(dest)
        plt.close(fig)

    return written


def write_summary_report(
    out_dir: Path,
    rows: list[dict[str, Any]],
    *,
    title: str = "SSCP-SWEEP-v1 Report",
    baseline_rows: list[dict[str, Any]] | None = None,
    baseline_label: str = "baseline",
    calibration_checks: list[tuple[str, bool, str]] | None = None,
    plot_dir: Path | None = None,
) -> Path:
    out_dir.mkdir(parents=True, exist_ok=True)
    counts = {"PASS": 0, "FAIL": 0, "TIMEOUT": 0, "INVALID": 0, "SKIP": 0}
    for r in rows:
        st = str(r.get("status", "FAIL"))
        counts[st] = counts.get(st, 0) + 1

    base_map = {pair_key(b): b for b in (baseline_rows or [])}
    lines = [
        f"# {title}",
        "",
        f"- **Spec**: `SSCP-SWEEP-v1` | **Total**: `{len(rows)}` | "
        f"`PASS={counts['PASS']}`, `FAIL={counts['FAIL']}`, `TIMEOUT={counts['TIMEOUT']}`, "
        f"`INVALID={counts['INVALID']}`, `SKIP={counts['SKIP']}`",
        "",
    ]

    if calibration_checks:
        lines += ["## Step-0 Physical Calibration Gate (C1-C5)", "", "| Check | Result | Detail |", "|:---|:---:|:---|"]
        for cname, ok, detail in calibration_checks:
            lines.append(f"| `{cname}` | **{'PASS' if ok else 'FAIL'}** | {detail} |")
        lines.append("")

    if baseline_rows:
        paired = sum(1 for r in rows if r.get("status") == "PASS" and pair_key(r) in base_map and base_map[pair_key(r)].get("status") == "PASS")
        rec = sum(1 for r in rows if r.get("status") == "PASS" and pair_key(r) in base_map and base_map[pair_key(r)].get("status") != "PASS")
        reg = sum(1 for r in rows if r.get("status") != "PASS" and pair_key(r) in base_map and base_map[pair_key(r)].get("status") == "PASS")
        lines += [
            f"- **Paired Baseline**: `{baseline_label}` (`{paired}` mutually passing paired cases; `+{rec}` recovered, `-{reg}` regressed)",
            "",
        ]

    # Operating limits summary
    limits = compute_operating_limits(rows)
    if limits:
        lines += [
            "## Operating Limits & Critical Thresholds",
            "",
            "| Protocol | Intercont Loss (Util < 50%) | Peak OfferAmp | Min Multi-Flow Jain | Max Zero Flows | M7 Bode Avg |",
            "|:---|:---|:---|---:|---:|---:|",
        ]
        for lm in limits:
            lines.append(
                f"| `{lm['mode']}` | {lm['loss_util_lt_50']} | {lm['max_offer_amp']} | "
                f"{lm['min_mf_jain']} | {lm['max_zero_flows']} | {lm['bode_avg_db']} |"
            )
        lines.append("")

    # Failures table
    bad = [r for r in rows if r.get("status") not in ("PASS", "SKIP")]
    if bad:
        lines += [
            f"## Non-Passing Cases ({len(bad)})",
            "",
            "| Matrix | Scenario | Mode | Status | Reason | Repro |",
            "|:---|:---|:---|:---:|:---|:---|",
        ]
        for r in bad:
            m_lbl = r["mode"] if str(r.get("mode2", "none")) in ("", "none") else f"{r['mode']}+{r['mode2']}"
            lines.append(
                f"| {r.get('matrix')} | {r.get('scenario')} | `{m_lbl}` | **{r.get('status')}** | "
                f"{r.get('failure_reason', '')} | `{r.get('repro_command', '')}` |"
            )
        lines.append("")

    # Matrix-grouped results table
    by_matrix: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for r in rows:
        by_matrix[str(r.get("matrix", "OTHER"))].append(r)

    for mat in sorted(by_matrix):
        lines += [
            f"## Matrix {mat}",
            "",
            "| Scenario | Mode | Flows | Link / RTT / Q | Loss | Steady Mbps (Δ) | Util % | QDelay p95 ms | OfferAmp | Jain | ZeroF | Bode dB / deg | Status |",
            "|:---|:---|---:|:---|:---|---:|---:|---:|---:|---:|---:|---:|:---:|",
        ]
        for r in sorted(by_matrix[mat], key=lambda x: (str(x.get("scenario")), inum(x, "flows", 1), inum(x, "loss_ppm"), inum(x, "ge_loss_ppm"), str(x.get("q_token", "")), fnum(x, "sine_period_s") or 0.0, str(x.get("mode")), str(x.get("mode2", "")))):
            m_lbl = r["mode"] if str(r.get("mode2", "none")) in ("", "none") else f"{r['mode']}+{r['mode2']}"
            rtt_s = f"{inum(r, 'rtt')}/{inum(r, 'rtt2')}ms" if inum(r, "rtt2") else f"{inum(r, 'rtt')}ms"
            rev_s = f"/{inum(r, 'rev_mbps')}M" if inum(r, "rev_mbps") and inum(r, "rev_mbps") != inum(r, "mbps") else ""
            env = f"{inum(r, 'mbps')}M{rev_s} / {rtt_s} / {r.get('q_token', r.get('qmode', ''))}"
            if inum(r, "ge_loss_ppm"):
                loss_s = f"GE {inum(r, 'ge_loss_ppm') / 10000:g}%"
            elif inum(r, "loss_ppm"):
                loss_s = f"{inum(r, 'loss_ppm') / 10000:g}%"
            else:
                loss_s = "0%"
            if str(r.get("jitter_mode", "none")) != "none":
                loss_s += f" + {r['jitter_mode']}({fnum(r, 'jitter_ms') or 0:g}ms)"
            if fnum(r, "sine_period_s"):
                loss_s += f" + sin({fnum(r, 'sine_period_s'):g}s)"

            mbps_v = fnum(r, "steady_mbps")
            delta_s = ""
            b = base_map.get(pair_key(r))
            if r.get("status") == "PASS" and b and b.get("status") == "PASS" and mbps_v is not None and fnum(b, "steady_mbps") is not None:
                delta_s = f" ({mbps_v - (fnum(b, 'steady_mbps') or 0.0):+.2f})"
            mbps_str = f"{mbps_v:.2f}{delta_s}" if mbps_v is not None else "-"
            util_str = f"{fnum(r, 'util_pct'):.1f}%" if fnum(r, "util_pct") is not None else "-"
            qd_str = f"{fnum(r, 'qdelay_p95_ms'):.1f}" if fnum(r, "qdelay_p95_ms") is not None else "-"
            amp_v = fnum(r, "offer_amp") or fnum(r, "wire_amp")
            amp_str = f"{amp_v:.2f}x" if amp_v is not None else "-"
            jv = fnum(r, "jain")
            j_str = f"{jv:.3f}" if (inum(r, "flows", 1) > 1 and jv is not None) else "-"
            zf_str = str(inum(r, "zero_flows")) if inum(r, "flows", 1) > 1 else "-"
            if fnum(r, "bode_gain_db") is not None:
                bode_str = f"{fnum(r, 'bode_gain_db'):+.1f} / {fnum(r, 'bode_phase_deg'):+.0f}°"
            else:
                bode_str = "-"
            lines.append(
                f"| {r.get('scenario')} | `{m_lbl}` | {inum(r, 'flows', 1)} | {env} | {loss_s} | "
                f"{mbps_str} | {util_str} | {qd_str} | {amp_str} | {j_str} | {zf_str} | {bode_str} | **{r.get('status')}** |"
            )
        lines.append("")

    if plot_dir is not None:
        plots = render_plots(rows, plot_dir)
        if plots:
            lines += ["## Plots", ""]
            for p in plots:
                if p.suffix == ".png":
                    lines.append(f"- `{p.name}`")
            lines.append("")

    report_path = out_dir / "report.md"
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return report_path


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description="Analyze SSCP-SWEEP-v1 CSV/JSONL and render Radar/Bode plots.")
    ap.add_argument("input", type=Path, help="summary.csv or results.jsonl")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--baseline", type=Path)
    ap.add_argument("--baseline-label", default="baseline")
    ap.add_argument("--title", default="SSCP-SWEEP-v1 Report")
    args = ap.parse_args()

    def _load(p: Path) -> list[dict[str, Any]]:
        if p.suffix == ".jsonl":
            return [json.loads(line) for line in p.read_text(encoding="utf-8").splitlines() if line.strip()]
        with p.open(encoding="utf-8", newline="") as fp:
            return list(csv.DictReader(fp))

    rows = _load(args.input)
    base_rows = _load(args.baseline) if (args.baseline and args.baseline.exists()) else None
    write_summary_report(args.out, rows, title=args.title, baseline_rows=base_rows,
                         baseline_label=args.baseline_label, plot_dir=args.out / "plots")
