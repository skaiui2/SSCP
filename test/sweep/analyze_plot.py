"""Unified SSCP-SWEEP-v2 analyzer: pure raw-data curves, M7 Fourier Bode, and M8 Step Response."""
from __future__ import annotations

import csv
import math
from collections import defaultdict
from pathlib import Path
from statistics import mean, median
from typing import Any

PAIR_KEY_FIELDS = (
    "matrix", "scenario", "mode", "mode2", "flows", "mbps", "rev_mbps",
    "rtt", "rtt2", "qmode", "queue_pkts", "policer_burst", "loss_ppm",
    "ge_loss_ppm", "ge_burst_ms", "rev_loss_ppm", "jitter_mode", "jitter_ms",
    "preserve_order", "bw_schedule", "sine_period_s", "stagger_ms",
    "duration_s", "steady_s", "seed",
)

PROTO_ORDER = [
    "sscp-prob", "tcp-bbr", "tcp-cubic", "tcp-reno",
    "sscp-cubic", "sscp-aimd", "kcp-nocc",
]

PROTO_STYLE: dict[str, dict[str, Any]] = {
    "sscp-prob":  {"label": "SSCP-PROB",  "color": "#0052CC", "ls": "-",  "lw": 2.4, "marker": "o", "ms": 4.8, "zorder": 6},
    "tcp-bbr":    {"label": "TCP BBR",    "color": "#E67E22", "ls": "-",  "lw": 2.0, "marker": "s", "ms": 4.4, "zorder": 5},
    "tcp-cubic":  {"label": "TCP CUBIC",  "color": "#C0392B", "ls": "-",  "lw": 1.7, "marker": "^", "ms": 4.4, "zorder": 4},
    "tcp-reno":   {"label": "TCP Reno",   "color": "#8E44AD", "ls": "--", "lw": 1.4, "marker": "v", "ms": 3.9, "zorder": 3},
    "sscp-cubic": {"label": "SSCP-CUBIC", "color": "#27AE60", "ls": "--", "lw": 1.5, "marker": "D", "ms": 3.8, "zorder": 3},
    "sscp-aimd":  {"label": "SSCP-AIMD",  "color": "#16A085", "ls": ":",  "lw": 1.5, "marker": "x", "ms": 4.2, "zorder": 2},
    "kcp-nocc":   {"label": "KCP (noCC)", "color": "#795548", "ls": "-.", "lw": 1.9, "marker": "P", "ms": 4.8, "zorder": 4},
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


def ordered_protos(protos: set[str]) -> list[str]:
    known = [p for p in PROTO_ORDER if p in protos]
    extra = sorted(p for p in protos if p not in PROTO_ORDER)
    return known + extra


def proto_style(proto: str) -> dict[str, Any]:
    return dict(PROTO_STYLE.get(proto, {
        "label": proto, "color": "#555555", "ls": "-", "lw": 1.5, "marker": "o", "ms": 4.0, "zorder": 2,
    }))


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


def parse_bw_schedule_str(bw_schedule: str) -> list[tuple[float, float]]:
    """Parse 't_ms:mbps,t_ms:mbps' into sorted list of (t_s, mbps)."""
    segs: list[tuple[float, float]] = []
    if not bw_schedule:
        return segs
    for part in str(bw_schedule).split(","):
        part = part.strip()
        if not part or ":" not in part:
            continue
        t_str, r_str = part.split(":", 1)
        segs.append((float(t_str) / 1000.0, float(r_str)))
    segs.sort(key=lambda x: x[0])
    return segs


def effective_bw_mbps(base_mbps: float, bw_schedule: str, start_s: float, end_s: float) -> float:
    """Exact time-averaged capacity over [start_s, end_s] for step schedules."""
    segs = parse_bw_schedule_str(bw_schedule)
    if not segs or end_s <= start_s:
        return float(base_mbps)
    cur_r = float(base_mbps)
    area = 0.0
    t_prev = start_s
    for t_ev, new_r in segs:
        if t_ev <= start_s:
            cur_r = new_r
            continue
        if t_ev >= end_s:
            break
        area += cur_r * (t_ev - t_prev)
        t_prev = t_ev
        cur_r = new_r
    area += cur_r * (end_s - t_prev)
    return area / (end_s - start_s)


def compute_bode_from_series(
    series_path: Path,
    base_mbps: float,
    alpha: float,
    period_s: float,
    steady_s: float,
    duration_s: float,
) -> dict[str, float | None]:
    """Quadrature lock-in demodulation per SSCP-SWEEP-v2 M7 specification."""
    empty = {"bode_gain_lin": None, "bode_gain_db": None, "bode_phase_deg": None}
    if not series_path.exists() or period_s <= 0.0 or alpha <= 0.0 or base_mbps <= 0.0:
        return empty

    by_t: dict[int, int] = defaultdict(int)
    with series_path.open(encoding="utf-8", newline="") as fp:
        for r in csv.DictReader(fp):
            by_t[int(r["us"])] += int(r["received"])

    times = sorted(by_t)
    if len(times) < 4:
        return empty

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
        return empty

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
        return empty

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


def compute_step_from_series(
    series_path: Path,
    base_mbps: float,
    bw_schedule: str,
    stagger_ms: int = 0,
    duration_s: float = 0.0,
) -> dict[str, Any]:
    """Extract RFC 9743 Section 7.8-7.9 step-response metrics and compact trace from series.csv."""
    out: dict[str, Any] = {
        "step_up_t80_s": None,
        "step_down_t_s": None,
        "step_trace": "",
    }
    if not series_path.exists():
        return out

    by_flow: dict[int, list[tuple[float, int]]] = defaultdict(list)
    by_t_total: dict[int, int] = defaultdict(int)
    with series_path.open(encoding="utf-8", newline="") as fp:
        for r in csv.DictReader(fp):
            us = int(r["us"])
            fid = int(r["flow_id"])
            rx = int(r["received"])
            by_flow[fid].append((us * 1e-6, rx))
            by_t_total[us] += rx

    times = sorted(by_t_total)
    if len(times) < 4:
        return out

    # Aggregate 0.5s binned throughput series for clean step analysis and compact storage
    bin_s = 0.5
    max_t = duration_s if duration_s > 0.0 else (times[-1] * 1e-6)
    bins: list[tuple[float, float]] = []
    idx = 0
    prev_rx = 0
    prev_t = 0.0
    n_bins = max(1, int(round(max_t / bin_s)))
    for b in range(1, n_bins + 1):
        t_hi = b * bin_s
        while idx < len(times) and times[idx] * 1e-6 <= t_hi + 1e-6:
            idx += 1
        if idx == 0:
            continue
        cur_t = times[idx - 1] * 1e-6
        cur_rx = by_t_total[times[idx - 1]]
        dt = cur_t - prev_t
        if dt > 1e-3:
            mbps = max(0.0, (cur_rx - prev_rx) * 8e-6 / dt)
            bins.append((round(0.5 * (prev_t + cur_t), 2), round(mbps, 2)))
            prev_t, prev_rx = cur_t, cur_rx

    if bins:
        out["step_trace"] = ";".join(f"{t:g}:{r:g}" for t, r in bins)

    segs = parse_bw_schedule_str(bw_schedule)
    if segs and bins:
        # Find first downward step and first subsequent upward step
        cur_cap = base_mbps
        t_down = cap_down = t_up = cap_up = None
        for t_ev, new_cap in segs:
            if t_down is None and new_cap < cur_cap:
                t_down, cap_down = t_ev, new_cap
            elif t_down is not None and t_up is None and new_cap > cur_cap:
                t_up, cap_up = t_ev, new_cap
            cur_cap = new_cap

        if t_down is not None and cap_down is not None:
            # Time after step-down until throughput settles within 1.15x of new lower cap
            for t_b, r_b in bins:
                if t_b >= t_down and r_b <= cap_down * 1.15:
                    out["step_down_t_s"] = round(t_b - t_down, 2)
                    break
        if t_up is not None and cap_up is not None:
            # Time after step-up until throughput reaches 80% of restored capacity (sustained 2 bins)
            target = 0.80 * cap_up
            for i, (t_b, r_b) in enumerate(bins):
                if t_b >= t_up and r_b >= target:
                    nxt_ok = (i + 1 >= len(bins)) or (bins[i + 1][1] >= target * 0.92)
                    if nxt_ok:
                        out["step_up_t80_s"] = round(t_b - t_up, 2)
                        break
    elif stagger_ms > 0 and len(by_flow) == 2:
        # 2-flow staggered arrival: store per-flow compact traces separated by '|'
        t_join = stagger_ms / 1000.0
        flow_traces: list[str] = []
        f_bins: dict[int, list[tuple[float, float]]] = {}
        for fid in sorted(by_flow):
            pts = sorted(by_flow[fid])
            fb: list[tuple[float, float]] = []
            j = 0
            pt0, prx0 = 0.0, 0
            for b in range(1, n_bins + 1):
                t_hi = b * bin_s
                while j < len(pts) and pts[j][0] <= t_hi + 1e-6:
                    j += 1
                if j == 0:
                    continue
                ct, crx = pts[j - 1]
                dt = ct - pt0
                if dt > 1e-3:
                    fb.append((round(0.5 * (pt0 + ct), 2), round(max(0.0, (crx - prx0) * 8e-6 / dt), 2)))
                    pt0, prx0 = ct, crx
            f_bins[fid] = fb
            flow_traces.append(";".join(f"{t:g}:{r:g}" for t, r in fb))
        out["step_trace"] = "|".join(flow_traces)
        # Convergence time: first bin after t_join where newcomer reaches >= 75% of fair half-share
        f0 = {t: r for t, r in f_bins.get(0, [])}
        for t_b, r1 in f_bins.get(1, []):
            r0 = f0.get(t_b, 0.0)
            tot = r0 + r1
            if t_b >= t_join and tot > 1.0 and r1 >= 0.375 * tot:
                out["step_up_t80_s"] = round(t_b - t_join, 2)
                break

    return out


def _med(vals: list[float | None]) -> float | None:
    clean = [v for v in vals if v is not None]
    return median(clean) if clean else None


def compute_operating_limits(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Find clear, single-regime operating thresholds per protocol (no ad-hoc composite scores)."""
    passing = [r for r in rows if r.get("status") == "PASS" and str(r.get("mode2", "none")) in ("", "none")]
    protos = ordered_protos({str(r["mode"]) for r in passing})
    limits = []
    for p in protos:
        sp = [r for r in passing if r.get("mode") == p]

        # Intercontinental (RTT = 160 ms exact slice in P2; fallback to max RTT >= 160 if 160 absent)
        p2_160 = [r for r in sp if r.get("matrix") == "P2" and inum(r, "rtt") == 160 and inum(r, "ge_loss_ppm") == 0]
        if not p2_160:
            p2_160 = [r for r in sp if r.get("matrix") in ("P2", "C3") and inum(r, "rtt") >= 160 and inum(r, "ge_loss_ppm") == 0]
        by_loss: dict[int, list[float]] = defaultdict(list)
        for r in p2_160:
            u = fnum(r, "util_pct")
            if u is not None:
                by_loss[inum(r, "loss_ppm")].append(u)
        loss_50 = "none"
        for lp in sorted(by_loss):
            u_med = median(by_loss[lp])
            if u_med < 50.0:
                loss_50 = f"{lp / 10000:g}% ({u_med:.1f}%)"
                break

        amps = [(fnum(r, "offer_amp") or fnum(r, "wire_amp") or 0.0, r.get("scenario", "")) for r in sp]
        max_amp, max_amp_scen = max(amps, default=(0.0, "-"))
        mf = [r for r in sp if inum(r, "flows", 1) > 1 and r.get("matrix") != "M8"]
        min_jain = min((fnum(r, "jain") for r in mf if fnum(r, "jain") is not None), default=None)
        max_zero = max((inum(r, "zero_flows") for r in mf), default=0)

        # M7 Bode split cleanly by 0% vs 3.2% loss (RTT=80ms, Q=1BDP if present)
        m7_0 = [fnum(r, "bode_gain_db") for r in sp if r.get("matrix") == "M7" and inum(r, "loss_ppm") == 0 and fnum(r, "bode_gain_db") is not None]
        m7_3 = [fnum(r, "bode_gain_db") for r in sp if r.get("matrix") == "M7" and inum(r, "loss_ppm") == 32000 and fnum(r, "bode_gain_db") is not None]
        if m7_0 or m7_3:
            b0 = f"{median(m7_0):+.1f}dB" if m7_0 else "-"
            b3 = f"{median(m7_3):+.1f}dB" if m7_3 else "-"
            bode_str = f"0%: {b0} / 3.2%: {b3}"
        else:
            bode_str = "-"

        # M8 Step-Up recovery T80 split by 0% vs 3.2% loss (avoid hiding 3.2% collapse)
        m8_rows_0 = [r for r in sp if r.get("matrix") == "M8" and r.get("scenario") == "m8-bw-step" and inum(r, "loss_ppm") == 0]
        m8_rows_3 = [r for r in sp if r.get("matrix") == "M8" and r.get("scenario") == "m8-bw-step" and inum(r, "loss_ppm") == 32000]
        if m8_rows_0 or m8_rows_3:
            u0 = [fnum(r, "step_up_t80_s") for r in m8_rows_0 if fnum(r, "step_up_t80_s") is not None]
            u3 = [fnum(r, "step_up_t80_s") for r in m8_rows_3 if fnum(r, "step_up_t80_s") is not None]
            s0 = f"{median(u0):.1f}s" if u0 else ("n/a" if m8_rows_0 else "-")
            s3 = f"{median(u3):.1f}s" if u3 else ("n/a" if m8_rows_3 else "-")
            step_str = f"0%: {s0} / 3.2%: {s3}"
        else:
            step_str = "-"

        limits.append({
            "mode": p,
            "loss_util_lt_50": loss_50,
            "max_offer_amp": f"{max_amp:.2f}x ({max_amp_scen})" if max_amp > 0 else "-",
            "min_mf_jain": f"{min_jain:.3f}" if min_jain is not None else "-",
            "max_zero_flows": max_zero,
            "bode_med_db": bode_str,
            "step_up_t80": step_str,
        })
    return limits


def _save_fig(fig, out_dir: Path, stem: str, written: list[Path]) -> None:
    for ext in ("png", "svg"):
        dest = out_dir / f"{stem}.{ext}"
        fig.savefig(dest, bbox_inches="tight")
        written.append(dest)


def _complex_mean_bode(rows_slice: list[dict[str, Any]]) -> tuple[float | None, float | None]:
    """Average complex H(jw) across seeds in Cartesian coordinates to avoid phase-wrap bugs."""
    pts = []
    for r in rows_slice:
        glin = fnum(r, "bode_gain_lin")
        ph = fnum(r, "bode_phase_deg")
        if glin is not None and ph is not None:
            rad = math.radians(ph)
            pts.append((glin * math.cos(rad), glin * math.sin(rad)))
    if not pts:
        return (None, None)
    re = mean(x for x, _ in pts)
    im = mean(y for _, y in pts)
    g = math.hypot(re, im)
    return (20.0 * math.log10(max(g, 1e-6)), math.degrees(math.atan2(im, re)))


def render_plots(rows: list[dict[str, Any]], out_dir: Path) -> list[Path]:
    """Generate clean raw-data curve plots (P1, P2, P3, P4, M5, M7 Bode, M8 Step)."""
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        import matplotlib.ticker as mticker
        import numpy as np
    except Exception:
        return []

    plt.rcParams.update({
        "font.size": 9.5,
        "axes.titlesize": 10.2,
        "axes.titleweight": "bold",
        "axes.labelsize": 9.2,
        "legend.fontsize": 8.0,
        "xtick.labelsize": 8.0,
        "ytick.labelsize": 8.0,
        "axes.spines.top": False,
        "axes.spines.right": False,
        "axes.grid": True,
        "grid.linestyle": ":",
        "grid.alpha": 0.45,
        "figure.facecolor": "white",
    })

    out_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    passing = [r for r in rows if r.get("status") == "PASS"]
    solo = [r for r in passing if str(r.get("mode2", "none")) in ("", "none")]

    # 1. P2: Random Loss Robustness Curve (Util%, QDelay p95, OfferAmp)
    p2 = [r for r in solo if r.get("matrix") == "P2" and inum(r, "ge_loss_ppm") == 0]
    if p2:
        losses = sorted({inum(r, "loss_ppm") for r in p2})
        rtts = sorted({inum(r, "rtt") for r in p2})
        protos = ordered_protos({str(r["mode"]) for r in p2})
        if len(losses) >= 2 and protos:
            target_rtt = 160 if 160 in rtts else rtts[len(rtts) // 2]
            x_pos = np.arange(len(losses))
            x_labels = [f"{lp / 10000:g}%" for lp in losses]
            step_lbl = 2 if len(losses) > 10 else 1
            show_idx = sorted({0, len(losses) - 1, *range(1, len(losses), step_lbl)})

            fig, axes = plt.subplots(1, 3, figsize=(15.5, 4.4), dpi=150)
            panels = [
                ("util_pct", "Steady-State Utilization (%)", (0, 103), False),
                ("qdelay_p95_ms", "Queueing Delay p95 (ms)", None, False),
                ("offer_amp", "Offered Load Amplification (x)", None, True),
            ]
            for ax, (metric, ylabel, ylim, use_log) in zip(axes, panels):
                for p in protos:
                    st = proto_style(p)
                    ys, ymin, ymax = [], [], []
                    for lp in losses:
                        sub_all = [fnum(r, metric) for r in p2 if r["mode"] == p and inum(r, "loss_ppm") == lp]
                        sub_all = [v for v in sub_all if v is not None]
                        sub_rtt = [fnum(r, metric) for r in p2 if r["mode"] == p and inum(r, "loss_ppm") == lp and inum(r, "rtt") == target_rtt]
                        val = _med(sub_rtt)
                        ys.append(val if val is not None else np.nan)
                        ymin.append(min(sub_all) if sub_all else np.nan)
                        ymax.append(max(sub_all) if sub_all else np.nan)
                    ax.plot(x_pos, ys, **st)
                    if metric == "util_pct" and len(rtts) > 1 and p in ("sscp-prob", "tcp-bbr"):
                        ax.fill_between(x_pos, ymin, ymax, color=st["color"], alpha=0.11, lw=0)
                if 0 in losses:
                    ax.axvline(0.5, color="#555555", ls="--", lw=1.0, alpha=0.7)
                ax.set_xticks(show_idx)
                ax.set_xticklabels([x_labels[i] for i in show_idx], rotation=30, ha="right")
                ax.set_xlabel("Random Packet Loss (0% anchor | log2 grid)")
                ax.set_ylabel(ylabel)
                if ylim:
                    ax.set_ylim(*ylim)
                if use_log:
                    ax.set_yscale("log")
                    ax.set_yticks([1, 1.5, 2, 3, 5, 10])
                    ax.yaxis.set_major_formatter(mticker.FormatStrFormatter("%gx"))
                    ax.set_ylim(0.95, max(3.5, min(20.0, ax.get_ylim()[1])))

            band_note = f"; band: {rtts[0]}-{rtts[-1]} ms" if len(rtts) > 1 else ""
            axes[0].set_title(f"(a) Utilization (solid: {target_rtt} ms{band_note})")
            axes[1].set_title(f"(b) Queueing Delay p95 (RTT = {target_rtt} ms)")
            axes[2].set_title(f"(c) Offered Load Amplification (RTT = {target_rtt} ms)")
            h, l = axes[0].get_legend_handles_labels()
            fig.legend(h, l, loc="lower center", ncol=min(len(protos), 7), frameon=True, bbox_to_anchor=(0.5, -0.02))
            fig.suptitle("P2: Random Loss Robustness (50 Mbps, 1 BDP DropTail)", fontsize=11.5, fontweight="bold", y=1.01)
            fig.tight_layout(rect=[0, 0.08, 1, 0.96])
            _save_fig(fig, out_dir, "curve_p2_loss", written)
            plt.close(fig)

    # 2. P3: Buffer Depth Sensitivity Curve (0.125x -> 16x BDP)
    p3 = [r for r in solo if r.get("matrix") == "P3" and r.get("qmode") == "droptail"]
    if p3:
        qbdps = sorted({round(fnum(r, "qbdp") or 1.0, 4) for r in p3})
        p3_losses = sorted({inum(r, "loss_ppm") for r in p3})
        protos = ordered_protos({str(r["mode"]) for r in p3})
        slices = [lp for lp in (0, 32000) if lp in p3_losses] or p3_losses[:2]
        if len(qbdps) >= 2 and protos and slices:
            x_pos = np.arange(len(qbdps))
            x_labels = [f"{q:g}x" for q in qbdps]
            n_rows = len(slices)
            fig, axes = plt.subplots(n_rows, 2, figsize=(12.2, 3.6 * n_rows), dpi=150, sharex=True, squeeze=False)
            for r_i, lp in enumerate(slices):
                ltag = f"{lp / 10000:g}% Loss"
                for c_i, (metric, ylabel, title_s) in enumerate([
                    ("util_pct", "Steady-State Utilization (%)", f"Utilization — {ltag}"),
                    ("qdelay_p95_ms", "Queueing Delay p95 (ms)", f"Queueing Delay p95 — {ltag}"),
                ]):
                    ax = axes[r_i][c_i]
                    for p in protos:
                        ys = []
                        for qb in qbdps:
                            sub = [fnum(r, metric) for r in p3 if r["mode"] == p and inum(r, "loss_ppm") == lp and abs((fnum(r, "qbdp") or 0.0) - qb) < 1e-4]
                            v = _med(sub)
                            ys.append(v if v is not None else np.nan)
                        ax.plot(x_pos, ys, **proto_style(p))
                    ax.set_title(title_s)
                    ax.set_ylabel(ylabel)
                    if metric == "util_pct":
                        ax.set_ylim(0, 103)
                    else:
                        ax.set_yscale("symlog", linthresh=10.0)
                        ax.set_yticks([0, 5, 10, 20, 50, 100, 250, 500, 1000])
                        ax.yaxis.set_major_formatter(mticker.FormatStrFormatter("%g"))
                    if r_i == n_rows - 1:
                        ax.set_xticks(x_pos)
                        ax.set_xticklabels(x_labels)
                        ax.set_xlabel("DropTail Queue Depth (x BDP)")
            h, l = axes[0][0].get_legend_handles_labels()
            fig.legend(h, l, loc="lower center", ncol=min(len(protos), 7), frameon=True, bbox_to_anchor=(0.5, -0.01))
            fig.suptitle("P3: Buffer Depth Sensitivity (50 Mbps, RTT = 80 ms)", fontsize=11.5, fontweight="bold", y=0.995)
            fig.tight_layout(rect=[0, 0.05, 1, 0.96])
            _save_fig(fig, out_dir, "curve_p3_queue", written)
            plt.close(fig)

    # 3. P1: Bandwidth / BDP Scaling Curve
    p1 = [r for r in solo if r.get("matrix") == "P1"]
    if p1:
        bws = sorted({inum(r, "mbps") for r in p1})
        rtts = sorted({inum(r, "rtt") for r in p1})
        p1_losses = sorted({inum(r, "loss_ppm") for r in p1})
        protos = ordered_protos({str(r["mode"]) for r in p1})
        if len(bws) >= 2 and protos and p1_losses:
            show_rtts = [rt for rt in (20, 160) if rt in rtts] or [rtts[len(rtts) // 2]]
            x_pos = np.arange(len(bws))
            x_labels = [f"{b}M" if b < 1000 else f"{b / 1000:g}G" for b in bws]
            fig, axes = plt.subplots(1, len(p1_losses), figsize=(6.2 * len(p1_losses), 4.4), dpi=150, squeeze=False)
            for c_i, lp in enumerate(p1_losses):
                ax = axes[0][c_i]
                for p in protos:
                    st = proto_style(p)
                    if len(protos) <= 3 and len(show_rtts) >= 2:
                        # Virtual SSCP-only view: show both short (20ms dashed) and long (160ms solid) RTT
                        for rt, ls_ov in [(show_rtts[-1], "-"), (show_rtts[0], "--")]:
                            ys = [_med([fnum(r, "util_pct") for r in p1 if r["mode"] == p and inum(r, "loss_ppm") == lp and inum(r, "mbps") == bw and inum(r, "rtt") == rt]) for bw in bws]
                            ax.plot(x_pos, [v if v is not None else np.nan for v in ys],
                                    color=st["color"], ls=ls_ov, lw=2.2 if (p == "sscp-prob" and ls_ov == "-") else 1.5,
                                    marker=st["marker"], ms=4.2 if ls_ov == "-" else 3.4,
                                    alpha=1.0 if ls_ov == "-" else 0.72,
                                    label=f"{st['label']} ({rt}ms)")
                    else:
                        rt = show_rtts[-1]
                        ys = [_med([fnum(r, "util_pct") for r in p1 if r["mode"] == p and inum(r, "loss_ppm") == lp and inum(r, "mbps") == bw and inum(r, "rtt") == rt]) for bw in bws]
                        ax.plot(x_pos, [v if v is not None else np.nan for v in ys], **st)
                ax.set_title(f"Bandwidth Scaling — {lp / 10000:g}% Loss (RTT = {show_rtts[-1]} ms)")
                ax.set_ylabel("Steady-State Utilization (%)")
                ax.set_xlabel("Bottleneck Bandwidth (log2)")
                ax.set_ylim(0, 105)
                ax.set_xticks(x_pos)
                ax.set_xticklabels(x_labels, rotation=25 if len(bws) > 6 else 0, ha="right" if len(bws) > 6 else "center")
            h, l = axes[0][0].get_legend_handles_labels()
            fig.legend(h, l, loc="lower center", ncol=min(len(l), 6), frameon=True, bbox_to_anchor=(0.5, -0.02))
            fig.suptitle("P1: Bandwidth / BDP Scaling (1 BDP DropTail)", fontsize=11.5, fontweight="bold", y=1.01)
            fig.tight_layout(rect=[0, 0.08, 1, 0.96])
            _save_fig(fig, out_dir, "curve_p1_bw", written)
            plt.close(fig)

    # 4. P4: Multi-Flow Scaling & Fairness Curve (includes p4-flows-high 64..256 / 1024!)
    p4 = [r for r in solo if r.get("matrix") == "P4"]
    if p4:
        flows_all = sorted({inum(r, "flows", 1) for r in p4})
        p4_losses = sorted({inum(r, "loss_ppm") for r in p4})
        protos = ordered_protos({str(r["mode"]) for r in p4})
        if len(flows_all) >= 2 and protos:
            x_pos = np.arange(len(flows_all))
            primary_lp = 32000 if 32000 in p4_losses else p4_losses[0]
            split_idx = next((i for i, fl in enumerate(flows_all) if fl >= 64), None)
            fig, axes = plt.subplots(2, 1, figsize=(9.6, 6.8), dpi=150, sharex=True)
            for r_i, (metric, ylabel, ylim) in enumerate([
                ("util_pct", "Total Utilization (%)", (0, 105)),
                ("jain", "Jain Fairness Index", (0, 1.05)),
            ]):
                ax = axes[r_i]
                for p in protos:
                    ys = [_med([fnum(r, metric) for r in p4 if r["mode"] == p and inum(r, "flows", 1) == fl and inum(r, "loss_ppm") == primary_lp]) for fl in flows_all]
                    ax.plot(x_pos, [v if v is not None else np.nan for v in ys], **proto_style(p))
                # Overlay PROB at 0% and 12.8% when present for honest full-range visibility
                if "sscp-prob" in protos:
                    for extra_lp, ls_ov in [(0, "--"), (128000, ":")]:
                        if extra_lp != primary_lp and extra_lp in p4_losses:
                            ys = [_med([fnum(r, metric) for r in p4 if r["mode"] == "sscp-prob" and inum(r, "flows", 1) == fl and inum(r, "loss_ppm") == extra_lp]) for fl in flows_all]
                            if any(v is not None for v in ys):
                                ax.plot(x_pos, [v if v is not None else np.nan for v in ys],
                                        color=PROTO_STYLE["sscp-prob"]["color"], ls=ls_ov, lw=1.7,
                                        marker="o", ms=3.5, alpha=0.8,
                                        label=f"SSCP-PROB ({extra_lp / 10000:g}%)")
                if split_idx is not None and split_idx > 0:
                    ax.axvline(split_idx - 0.5, color="#555555", ls="--", lw=1.0, alpha=0.75)
                ax.set_ylabel(ylabel)
                ax.set_ylim(*ylim)
                ax.set_title(f"P4 Multi-Flow — {ylabel} (solid: {primary_lp / 10000:g}% loss)")
            axes[1].set_xticks(x_pos)
            axes[1].set_xticklabels([str(f) for f in flows_all])
            axes[1].set_xlabel("Concurrent Flows N (log2)")
            h, l = axes[0].get_legend_handles_labels()
            fig.legend(h, l, loc="lower center", ncol=min(len(l), 5), frameon=True, bbox_to_anchor=(0.5, -0.02))
            fig.suptitle("P4: Multi-Flow Scaling & Fairness (RTT = 40 ms)", fontsize=11.5, fontweight="bold", y=0.995)
            fig.tight_layout(rect=[0, 0.06, 1, 0.96])
            _save_fig(fig, out_dir, "curve_p4_multiflow", written)
            plt.close(fig)

    # 5. M5: Coexistence Share Curve (A_share % vs Loss % across Queue Types)
    m5 = [r for r in passing if r.get("matrix") == "M5" and fnum(r, "a_share_pct") is not None]
    if m5:
        pairs = sorted({(str(r["mode"]), str(r["mode2"])) for r in m5})
        q_tokens = sorted({str(r.get("q_token", "")) for r in m5 if r.get("q_token")})
        m5_losses = sorted({inum(r, "loss_ppm") for r in m5})
        if len(m5_losses) >= 2 and pairs:
            q_colors = {"dt:0.25": "#16A085", "dt:1.0": "#0052CC", "dt:4.0": "#C0392B", "fqcodel:4.0": "#E67E22"}
            ncols = min(3, len(pairs))
            nrows = math.ceil(len(pairs) / ncols)
            x_pos = np.arange(len(m5_losses))
            x_labels = [f"{lp / 10000:g}%" for lp in m5_losses]
            fig, axes = plt.subplots(nrows, ncols, figsize=(4.8 * ncols, 3.6 * nrows), dpi=150, squeeze=False)
            for idx, (m1, m2) in enumerate(pairs):
                ax = axes[idx // ncols][idx % ncols]
                sub_p = [r for r in m5 if r["mode"] == m1 and r["mode2"] == m2]
                for qt in q_tokens:
                    pts = [(x_pos[i], _med([fnum(r, "a_share_pct") for r in sub_p if r.get("q_token") == qt and inum(r, "loss_ppm") == lp]))
                           for i, lp in enumerate(m5_losses)]
                    pts = [(xv, yv) for xv, yv in pts if yv is not None]
                    if pts:
                        ax.plot([p[0] for p in pts], [p[1] for p in pts],
                                color=q_colors.get(qt, "#555555"), lw=2.0, marker="o", ms=4.5, label=qt)
                ax.axhline(50.0, color="#666666", ls="--", lw=1.0, alpha=0.7)
                ax.set_title(f"{m1} vs {m2}")
                ax.set_ylim(0, 103)
                ax.set_xticks(x_pos)
                ax.set_xticklabels(x_labels)
                ax.set_xlabel("Random Loss (%)")
                if idx % ncols == 0:
                    ax.set_ylabel(f"{m1} Share (%)")
            for idx in range(len(pairs), nrows * ncols):
                axes[idx // ncols][idx % ncols].axis("off")
            h, l = axes[0][0].get_legend_handles_labels()
            fig.legend(h, l, loc="lower center", ncol=min(len(l), 6), frameon=True, bbox_to_anchor=(0.5, -0.02))
            fig.suptitle("M5: Cross-Protocol Coexistence Share vs Loss (dashed = 50% fair share)", fontsize=11.5, fontweight="bold", y=1.0)
            fig.tight_layout(rect=[0, 0.06, 1, 0.96])
            _save_fig(fig, out_dir, "curve_m5_coex", written)
            plt.close(fig)

    # 6. M7: Fourier Lock-In Bode Frequency Response (split by loss, single clean RTT/Q slice, complex phase avg)
    m7 = [r for r in solo if r.get("matrix") == "M7" and fnum(r, "sine_period_s") and fnum(r, "bode_gain_db") is not None]
    if m7:
        m7_rtts = sorted({inum(r, "rtt") for r in m7})
        m7_qs = sorted({str(r.get("q_token", "")) for r in m7})
        target_rtt = 80 if 80 in m7_rtts else m7_rtts[0]
        target_q = "dt:1.0" if "dt:1.0" in m7_qs else m7_qs[0]
        m7_s = [r for r in m7 if inum(r, "rtt") == target_rtt and str(r.get("q_token", "")) == target_q]
        m7_losses = sorted({inum(r, "loss_ppm") for r in m7_s})
        periods = sorted({fnum(r, "sine_period_s") or 1.0 for r in m7_s}, reverse=True)
        protos = ordered_protos({str(r["mode"]) for r in m7_s})
        if len(periods) >= 2 and protos and m7_losses:
            x_pos = np.arange(len(periods))
            rtt_s = target_rtt / 1000.0
            x_labels = [f"T={t:g}s\n({rtt_s / t:.4g})" for t in periods]
            ncols = len(m7_losses)
            fig, axes = plt.subplots(3, ncols, figsize=(6.3 * ncols, 8.4), dpi=150, sharex=True, squeeze=False)
            for c_i, lp in enumerate(m7_losses):
                ltag = f"{lp / 10000:g}% Loss"
                for p in protos:
                    mags, phs, q95s = [], [], []
                    for tp in periods:
                        sub = [r for r in m7_s if r["mode"] == p and inum(r, "loss_ppm") == lp and abs((fnum(r, "sine_period_s") or 0.0) - tp) < 1e-6]
                        gdb, ph = _complex_mean_bode(sub)
                        q = _med([fnum(r, "qdelay_p95_ms") for r in sub])
                        mags.append(gdb if gdb is not None else np.nan)
                        phs.append(ph if (ph is not None and gdb is not None and gdb > -20.0) else np.nan)
                        q95s.append(q if q is not None else np.nan)
                    st = proto_style(p)
                    axes[0][c_i].plot(x_pos, mags, **st)
                    axes[1][c_i].plot(x_pos, phs, **st)
                    axes[2][c_i].plot(x_pos, q95s, **st)
                axes[0][c_i].axhline(-3.0, color="#666666", ls="--", lw=1.0, label="-3 dB")
                axes[0][c_i].axhline(0.0, color="#AAAAAA", ls=":", lw=0.9)
                axes[0][c_i].set_title(f"M7 Bode — {ltag} (RTT = {target_rtt} ms, Q = {target_q})")
                axes[0][c_i].set_ylim(-65 if lp > 0 else -12, 5.0)
                axes[1][c_i].set_ylim(-100, 30)
                axes[1][c_i].axhline(0.0, color="#AAAAAA", ls=":", lw=0.9)
                if lp > 0:
                    axes[1][c_i].text(0.02, 0.06, "Phase masked where |H| < -20 dB (collapsed flow)",
                                      transform=axes[1][c_i].transAxes, fontsize=7.5, color="#666666")
                axes[2][c_i].set_xticks(x_pos)
                axes[2][c_i].set_xticklabels(x_labels)
                axes[2][c_i].set_xlabel("Sinusoid Period T  (Normalized Freq f * R0, cycles/RTT)")
            q_max = max([axes[2][c].get_ylim()[1] for c in range(ncols)] + [50.0])
            for c_i in range(ncols):
                axes[2][c_i].set_ylim(-5, q_max)
            axes[0][0].set_ylabel("Magnitude |H(jw)| (dB)")
            axes[1][0].set_ylabel("Phase Lag (deg)")
            axes[2][0].set_ylabel("Queueing Delay p95 (ms)")
            h, l = axes[0][0].get_legend_handles_labels()
            fig.legend(h, l, loc="lower center", ncol=min(len(l), 7), frameon=True, bbox_to_anchor=(0.5, -0.01))
            fig.suptitle("M7: Dynamic Sinusoidal Bandwidth Tracking (Fourier Lock-In, +/- 50%)", fontsize=11.5, fontweight="bold", y=0.995)
            fig.tight_layout(rect=[0, 0.04, 1, 0.96])
            _save_fig(fig, out_dir, "curve_m7_bode", written)
            plt.close(fig)

    # 7. M8: RFC 9743 Section 7.8-7.9 Step / Transient Response Time-Series
    m8_bw = [r for r in solo if r.get("matrix") == "M8" and r.get("scenario") == "m8-bw-step" and r.get("step_trace")]
    if m8_bw:
        m8_losses = sorted({inum(r, "loss_ppm") for r in m8_bw})
        protos = ordered_protos({str(r["mode"]) for r in m8_bw})
        fig, axes = plt.subplots(1, len(m8_losses), figsize=(6.5 * len(m8_losses), 4.4), dpi=150, squeeze=False)
        for c_i, lp in enumerate(m8_losses):
            ax = axes[0][c_i]
            sub_l = [r for r in m8_bw if inum(r, "loss_ppm") == lp]
            # Draw target capacity step function from first row
            if sub_l:
                base_c = float(inum(sub_l[0], "mbps", 100))
                dur_c = float(inum(sub_l[0], "duration_s", 40))
                segs = parse_bw_schedule_str(str(sub_l[0].get("bw_schedule", "")))
                tx, ty = [0.0], [base_c]
                cur = base_c
                for tev, rnew in segs:
                    tx.extend([tev, tev])
                    ty.extend([cur, rnew])
                    cur = rnew
                tx.append(dur_c)
                ty.append(cur)
                ax.plot(tx, ty, color="#222222", ls="--", lw=1.4, label="Link Capacity", zorder=1)
            for p in protos:
                sub_p = [r for r in sub_l if r["mode"] == p]
                if not sub_p:
                    continue
                # Median across seeds per time bin
                by_t: dict[float, list[float]] = defaultdict(list)
                for r in sub_p:
                    for item in str(r["step_trace"]).split(";"):
                        if ":" in item:
                            ts, rs = item.split(":", 1)
                            by_t[float(ts)].append(float(rs))
                xs = sorted(by_t)
                ys = [median(by_t[t]) for t in xs]
                st = proto_style(p)
                st["marker"] = ""
                ax.plot(xs, ys, **st)
            ax.set_title(f"M8 Bandwidth Step (100M->20M->100M) — {lp / 10000:g}% Loss")
            ax.set_xlabel("Time (s)")
            ax.set_ylabel("Delivery Rate (Mbps)")
            ax.set_ylim(0, 115)
        h, l = axes[0][0].get_legend_handles_labels()
        fig.legend(h, l, loc="lower center", ncol=min(len(l), 7), frameon=True, bbox_to_anchor=(0.5, -0.02))
        fig.suptitle("M8: Bandwidth Step Transient Response (RFC 9743 §7.8-7.9)", fontsize=11.5, fontweight="bold", y=1.01)
        fig.tight_layout(rect=[0, 0.08, 1, 0.96])
        _save_fig(fig, out_dir, "curve_m8_step", written)
        plt.close(fig)

    return written


def write_summary_report(
    out_dir: Path,
    rows: list[dict[str, Any]],
    *,
    title: str = "SSCP-SWEEP-v2 Report",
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
        f"- **Spec**: `SSCP-SWEEP-v2` (Raw-Data Curves + M7 Bode + M8 Step) | **Total**: `{len(rows)}` | "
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

    # Operating limits summary (raw metrics only)
    limits = compute_operating_limits(rows)
    if limits:
        lines += [
            "## Operating Limits & Critical Thresholds (Raw Metrics)",
            "",
            "| Protocol | 160ms Loss (Util < 50%) | Peak OfferAmp | Min Multi-Flow Jain | Max Zero Flows | M7 Bode Med (0% / 3.2%) | M8 Step-Up T80 (0% / 3.2%) |",
            "|:---|:---|:---|---:|---:|:---|---:|",
        ]
        for lm in limits:
            lines.append(
                f"| `{lm['mode']}` | {lm['loss_util_lt_50']} | {lm['max_offer_amp']} | "
                f"{lm['min_mf_jain']} | {lm['max_zero_flows']} | {lm['bode_med_db']} | {lm['step_up_t80']} |"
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

    by_matrix: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for r in rows:
        by_matrix[str(r.get("matrix", "OTHER"))].append(r)

    for mat in sorted(by_matrix):
        lines += [
            f"## Matrix {mat}",
            "",
            "| Scenario | Mode | Flows | Link / RTT / Q | Loss | Steady Mbps (Δ) | Util % | QDelay p95 ms | OfferAmp | Jain | ZeroF | Dynamic (Bode / Step) | Status |",
            "|:---|:---|---:|:---|:---|---:|---:|---:|---:|---:|---:|:---|:---:|",
        ]
        for r in sorted(by_matrix[mat], key=lambda x: (str(x.get("scenario")), inum(x, "flows", 1), inum(x, "rtt"), inum(x, "loss_ppm"), inum(x, "ge_loss_ppm"), str(x.get("q_token", "")), fnum(x, "sine_period_s") or 0.0, str(x.get("mode")), str(x.get("mode2", "")), inum(x, "seed", 1))):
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
            if r.get("bw_schedule"):
                loss_s += f" + step({r['bw_schedule']})"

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
                dyn_str = f"{fnum(r, 'bode_gain_db'):+.1f}dB / {fnum(r, 'bode_phase_deg'):+.0f}°"
            elif fnum(r, "step_up_t80_s") is not None or fnum(r, "step_down_t_s") is not None:
                sd = f"{fnum(r, 'step_down_t_s'):.1f}s" if fnum(r, "step_down_t_s") is not None else "-"
                su = f"{fnum(r, 'step_up_t80_s'):.1f}s" if fnum(r, "step_up_t80_s") is not None else "-"
                dyn_str = f"dn:{sd} up:{su}"
            else:
                dyn_str = "-"
            lines.append(
                f"| {r.get('scenario')} | `{m_lbl}` | {inum(r, 'flows', 1)} | {env} | {loss_s} | "
                f"{mbps_str} | {util_str} | {qd_str} | {amp_str} | {j_str} | {zf_str} | {dyn_str} | **{r.get('status')}** |"
            )
        lines.append("")

    if plot_dir is not None:
        plots = render_plots(rows, plot_dir)
        if plots:
            lines += ["## Generated Raw-Data Curve Plots", ""]
            for p in sorted(plots):
                if p.suffix == ".png":
                    lines.append(f"- `{p.name}`")
            lines.append("")

    report_path = out_dir / "report.md"
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return report_path


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description="Analyze SSCP-SWEEP-v2 CSV/JSONL and render raw-data curve plots.")
    ap.add_argument("input", type=Path, help="summary.csv or results.jsonl")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--baseline", type=Path)
    ap.add_argument("--baseline-label", default="baseline")
    ap.add_argument("--title", default="SSCP-SWEEP-v2 Report")
    args = ap.parse_args()

    def _load(p: Path) -> list[dict[str, Any]]:
        if p.suffix == ".jsonl":
            return [json.loads(line) for line in p.read_text(encoding="utf-8").splitlines() if line.strip()]
        with p.open(encoding="utf-8", newline="") as fp:
            return list(csv.DictReader(fp))

    import json
    rows = _load(args.input)
    base_rows = _load(args.baseline) if (args.baseline and args.baseline.exists()) else None
    write_summary_report(args.out, rows, title=args.title, baseline_rows=base_rows,
                         baseline_label=args.baseline_label, plot_dir=args.out / "plots")
