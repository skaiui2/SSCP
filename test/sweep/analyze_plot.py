"""Unified SSCP-SWEEP-v2 analyzer: 2D log2 Phase Heatmaps, Winner Territory Maps, 2D DCT-II, and Bode."""
from __future__ import annotations

import csv
import json
import math
from collections import defaultdict
from pathlib import Path
from statistics import mean
from typing import Any

PAIR_KEY_FIELDS = (
    "matrix", "scenario", "mode", "mode2", "flows", "mbps", "rev_mbps",
    "rtt", "rtt2", "qmode", "queue_pkts", "policer_burst", "loss_ppm",
    "ge_loss_ppm", "ge_burst_ms", "rev_loss_ppm", "jitter_mode", "jitter_ms",
    "preserve_order", "sine_period_s", "stagger_ms", "duration_s", "steady_s", "seed",
)

PROTO_ORDER = [
    "sscp-prob", "sscp-cubic", "sscp-aimd",
    "tcp-bbr", "tcp-cubic", "tcp-reno", "kcp-nocc",
]

PROTO_SHORT = {
    "sscp-prob": "PROB",
    "sscp-cubic": "sCUB",
    "sscp-aimd": "AIMD",
    "tcp-bbr": "BBR",
    "tcp-cubic": "tCUB",
    "tcp-reno": "RENO",
    "kcp-nocc": "KCP",
}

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


def ordered_protos(protos: set[str]) -> list[str]:
    known = [p for p in PROTO_ORDER if p in protos]
    extra = sorted(p for p in protos if p not in PROTO_ORDER)
    return known + extra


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
    """Quadrature lock-in demodulation per SSCP-SWEEP-v2 M7 specification."""
    if not series_path.exists() or period_s <= 0.0 or alpha <= 0.0 or base_mbps <= 0.0:
        return {"bode_gain_lin": None, "bode_gain_db": None, "bode_phase_deg": None}

    by_t: dict[int, int] = defaultdict(int)
    with series_path.open(encoding="utf-8", newline="") as fp:
        for r in csv.DictReader(fp):
            by_t[int(r["us"])] += int(r["received"])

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


def _dct_matrix(n: int) -> list[list[float]]:
    """Orthonormal 1D DCT-II matrix of size n x n (pure stdlib math, zero scipy dep)."""
    mat = []
    for u in range(n):
        alpha = math.sqrt(1.0 / n) if u == 0 else math.sqrt(2.0 / n)
        row = [alpha * math.cos(math.pi * (2 * i + 1) * u / (2.0 * n)) for i in range(n)]
        mat.append(row)
    return mat


def dct2_orthonormal(grid: list[list[float]]) -> list[list[float]]:
    """Exact orthonormal 2D DCT-II: C = D_M @ A @ D_N^T (satisfies Parseval energy)."""
    m = len(grid)
    n = len(grid[0]) if m else 0
    if m == 0 or n == 0:
        return []
    dm = _dct_matrix(m)
    dn = _dct_matrix(n)
    # T = D_M @ grid (m x n)
    tmp = [[sum(dm[u][i] * grid[i][j] for i in range(m)) for j in range(n)] for u in range(m)]
    # C = T @ D_N^T (m x n)
    return [[sum(tmp[u][j] * dn[v][j] for j in range(n)) for v in range(n)] for u in range(m)]


def dct2_energy_metrics(grid: list[list[float]]) -> dict[str, float]:
    """Decompose 2D DCT-II energy into DC, pure-X, pure-Y, X*Y coupling, and high-freq cliff."""
    m = len(grid)
    n = len(grid[0]) if m else 0
    if m < 2 or n < 2:
        return {"dc_mean": 0.0, "e_dc_pct": 0.0, "e_x_pct": 0.0, "e_y_pct": 0.0, "e_couple_pct": 0.0, "e_high_pct": 0.0}
    c = dct2_orthonormal(grid)
    e = [[val * val for val in row] for row in c]
    e_tot = sum(sum(row) for row in e)
    dc_mean = c[0][0] / math.sqrt(m * n)
    if e_tot <= 1e-12:
        return {"dc_mean": round(dc_mean, 2), "e_dc_pct": 0.0, "e_x_pct": 0.0, "e_y_pct": 0.0, "e_couple_pct": 0.0, "e_high_pct": 0.0}
    e_dc = e[0][0]
    e_x = sum(e[0][v] for v in range(1, n))
    e_y = sum(e[u][0] for u in range(1, m))
    e_couple = sum(e[u][v] for u in range(1, m) for v in range(1, n))
    cutoff = max(2, (m + n) // 4)
    e_high = sum(e[u][v] for u in range(m) for v in range(n) if (u + v) >= cutoff)
    return {
        "dc_mean": round(dc_mean, 2),
        "e_dc_pct": round(100.0 * e_dc / e_tot, 1),
        "e_x_pct": round(100.0 * e_x / e_tot, 1),
        "e_y_pct": round(100.0 * e_y / e_tot, 1),
        "e_couple_pct": round(100.0 * e_couple / e_tot, 1),
        "e_high_pct": round(100.0 * e_high / e_tot, 1),
    }


def _quality_score(row: dict[str, Any]) -> float:
    util = max(0.0, fnum(row, "util_pct") or 0.0)
    amp = max(1.0, fnum(row, "offer_amp") or fnum(row, "wire_amp") or 1.0)
    qd = fnum(row, "qdelay_p95_ms")
    rtt = max(1.0, float(inum(row, "rtt", 100)))
    q_factor = 1.0 / (1.0 + max(0.0, qd) / rtt) if qd is not None else 1.0
    return (util / amp) * q_factor


def extract_phase_diagrams(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Extract all complete 2D log2 phase diagrams (P1..P4) present in rows."""
    passing = [
        r for r in rows
        if r.get("status") == "PASS" and str(r.get("mode2", "none")) in ("", "none")
    ]
    diagrams: list[dict[str, Any]] = []

    def build_diagram(
        slug: str,
        title: str,
        subset: list[dict[str, Any]],
        x_fn,
        y_fn,
        x_label: str,
        y_label: str,
        x_fmt,
        y_fmt,
        x_exclude_zero_for_dct: bool = False,
        draw_bdp_diagonals: bool = False,
    ) -> None:
        if not subset:
            return
        xs = sorted({x_fn(r) for r in subset})
        ys = sorted({y_fn(r) for r in subset})
        protos = ordered_protos({str(r["mode"]) for r in subset})
        if len(xs) < 2 or len(ys) < 2 or not protos:
            return
        util_cells: dict[str, dict[tuple[Any, Any], list[float]]] = defaultdict(lambda: defaultdict(list))
        qual_cells: dict[str, dict[tuple[Any, Any], list[float]]] = defaultdict(lambda: defaultdict(list))
        for r in subset:
            p = str(r["mode"])
            key = (y_fn(r), x_fn(r))
            u = fnum(r, "util_pct")
            if u is not None:
                util_cells[p][key].append(u)
                qual_cells[p][key].append(_quality_score(r))

        util_grids: dict[str, list[list[float]]] = {}
        qual_grids: dict[str, list[list[float]]] = {}
        dct_stats: dict[str, dict[str, float]] = {}
        dct_coeffs: dict[str, list[list[float]]] = {}
        dct_x_idx = [i for i, xv in enumerate(xs) if not (x_exclude_zero_for_dct and xv == 0)]

        for p in protos:
            ug = [[mean(util_cells[p][(yv, xv)]) if util_cells[p][(yv, xv)] else float("nan") for xv in xs] for yv in ys]
            qg = [[mean(qual_cells[p][(yv, xv)]) if qual_cells[p][(yv, xv)] else float("nan") for xv in xs] for yv in ys]
            util_grids[p] = ug
            qual_grids[p] = qg
            if len(dct_x_idx) >= 2 and len(ys) >= 2:
                sub_g = [[ug[r][c] for c in dct_x_idx] for r in range(len(ys))]
                if all(math.isfinite(v) for row in sub_g for v in row):
                    dct_stats[p] = dct2_energy_metrics(sub_g)
                    dct_coeffs[p] = dct2_orthonormal(sub_g)

        diagrams.append({
            "slug": slug,
            "title": title,
            "x_label": x_label,
            "y_label": y_label,
            "xs": xs,
            "ys": ys,
            "x_ticks": [x_fmt(v) for v in xs],
            "y_ticks": [y_fmt(v) for v in ys],
            "protos": protos,
            "util_grids": util_grids,
            "qual_grids": qual_grids,
            "dct_stats": dct_stats,
            "dct_coeffs": dct_coeffs,
            "x_has_zero_anchor": (x_exclude_zero_for_dct and 0 in xs),
            "draw_bdp_diagonals": draw_bdp_diagonals,
        })

    # P1: log2(B) x log2(RTT), split per loss slice
    p1_rows = [r for r in passing if r.get("matrix") == "P1"]
    for lppm in sorted({inum(r, "loss_ppm") for r in p1_rows}):
        sub = [r for r in p1_rows if inum(r, "loss_ppm") == lppm]
        l_tag = f"{lppm / 10000:g}pct"
        build_diagram(
            f"p1_bw_rtt_{l_tag}",
            f"P1 Scale Phase Diagram: log2(B) x log2(RTT) @ Loss={lppm / 10000:g}%",
            sub,
            x_fn=lambda r: inum(r, "mbps"),
            y_fn=lambda r: inum(r, "rtt"),
            x_label="Bandwidth B (Mbps, log2)",
            y_label="Base RTT (ms, log2)",
            x_fmt=lambda v: f"{v}M",
            y_fmt=lambda v: f"{v}ms",
            x_exclude_zero_for_dct=False,
            draw_bdp_diagonals=True,
        )

    # P2: log2(RTT) x log2(Loss)
    p2_rows = [r for r in passing if r.get("matrix") == "P2" and inum(r, "ge_loss_ppm") == 0]
    build_diagram(
        "p2_rtt_loss",
        "P2 Loss x Delay Phase Diagram: log2(RTT) x log2(Loss)",
        p2_rows,
        x_fn=lambda r: inum(r, "loss_ppm"),
        y_fn=lambda r: inum(r, "rtt"),
        x_label="Random Loss L (%, 0% anchor | log2 grid)",
        y_label="Base RTT (ms, log2)",
        x_fmt=lambda v: f"{v / 10000:g}%",
        y_fmt=lambda v: f"{v}ms",
        x_exclude_zero_for_dct=True,
    )

    # P3: log2(Q/BDP) x log2(Loss)
    p3_rows = [r for r in passing if r.get("matrix") == "P3" and r.get("qmode") == "droptail"]
    build_diagram(
        "p3_queue_loss",
        "P3 Buffer x Loss Phase Diagram: log2(Q/BDP) x log2(Loss)",
        p3_rows,
        x_fn=lambda r: inum(r, "loss_ppm"),
        y_fn=lambda r: round(fnum(r, "qbdp") or 1.0, 4),
        x_label="Random Loss L (%, 0% anchor | log2 grid)",
        y_label="Buffer Depth (x BDP, log2)",
        x_fmt=lambda v: f"{v / 10000:g}%",
        y_fmt=lambda v: f"{v:g}x",
        x_exclude_zero_for_dct=True,
    )

    # P4: log2(Flows) x log2(Loss)
    p4_rows = [r for r in passing if r.get("matrix") == "P4" and r.get("scenario") == "p4-flows-loss"]
    build_diagram(
        "p4_flows_loss",
        "P4 Scale x Loss Phase Diagram: log2(Flows) x log2(Loss)",
        p4_rows,
        x_fn=lambda r: inum(r, "loss_ppm"),
        y_fn=lambda r: inum(r, "flows", 1),
        x_label="Random Loss L (%, 0% anchor | log2 grid)",
        y_label="Concurrent Flows N (log2)",
        x_fmt=lambda v: f"{v / 10000:g}%",
        y_fmt=lambda v: f"{v}F",
        x_exclude_zero_for_dct=True,
    )

    return diagrams


def compute_operating_limits(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Find first critical threshold crossing per protocol across key vectors."""
    passing = [r for r in rows if r.get("status") == "PASS" and str(r.get("mode2", "none")) in ("", "none")]
    protos = ordered_protos({str(r["mode"]) for r in passing})
    limits = []
    for p in protos:
        sp = [r for r in passing if r.get("mode") == p]
        iid = sorted(
            [r for r in sp if r.get("matrix") in ("P2", "M1b", "C3") and inum(r, "rtt") >= 160 and inum(r, "ge_loss_ppm") == 0],
            key=lambda r: inum(r, "loss_ppm"),
        )
        loss_50 = "none"
        for r in iid:
            u = fnum(r, "util_pct")
            if u is not None and u < 50.0:
                loss_50 = f"{inum(r, 'loss_ppm') / 10000:g}% ({u:.1f}%)"
                break
        amps = [(fnum(r, "offer_amp") or fnum(r, "wire_amp") or 0.0, r.get("scenario", "")) for r in sp]
        max_amp, max_amp_scen = max(amps, default=(0.0, "-"))
        mf = [r for r in sp if inum(r, "flows", 1) > 1]
        min_jain = min((fnum(r, "jain") for r in mf if fnum(r, "jain") is not None), default=None)
        max_zero = max((inum(r, "zero_flows") for r in mf), default=0)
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
    """Generate 2D Phase Heatmaps, Winner Territory Maps, 2D DCT Spectra, and M7 Bode Plot."""
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.colors as mcolors
        import matplotlib.patches as mpatches
        import matplotlib.pyplot as plt
        import numpy as np
    except Exception:
        return []

    out_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    diagrams = extract_phase_diagrams(rows)

    for diag in diagrams:
        protos = diag["protos"]
        xs, ys = diag["xs"], diag["ys"]
        nx, ny = len(xs), len(ys)
        ncols = min(4, len(protos))
        nrows = math.ceil(len(protos) / ncols)

        # 1. Faceted 2D Phase Heatmap (Util%)
        fig, axes = plt.subplots(
            nrows, ncols,
            figsize=(max(4.4, 0.52 * nx + 1.4) * ncols, max(3.6, 0.42 * ny + 1.2) * nrows),
            squeeze=False, dpi=140,
        )
        im_ref = None
        for idx, p in enumerate(protos):
            ax = axes[idx // ncols][idx % ncols]
            arr = np.array(diag["util_grids"][p], dtype=float)
            im_ref = ax.imshow(arr, origin="lower", aspect="auto", cmap="YlGnBu", vmin=0.0, vmax=100.0)
            ax.set_title(p, fontsize=10, fontweight="bold")
            ax.set_xticks(range(nx))
            ax.set_xticklabels(diag["x_ticks"], rotation=45, ha="right", fontsize=7)
            ax.set_yticks(range(ny))
            ax.set_yticklabels(diag["y_ticks"], fontsize=7)
            if idx % ncols == 0:
                ax.set_ylabel(diag["y_label"], fontsize=8)
            if idx // ncols == nrows - 1:
                ax.set_xlabel(diag["x_label"], fontsize=8)
            if diag["x_has_zero_anchor"]:
                ax.axvline(0.5, color="white", linestyle="--", linewidth=1.2)
            if diag["draw_bdp_diagonals"]:
                for k in range(-ny, nx):
                    ax.plot([0, nx - 1], [k, k - (nx - 1)], color="white", alpha=0.22, linestyle=":", linewidth=0.8)
                ax.set_xlim(-0.5, nx - 0.5)
                ax.set_ylim(-0.5, ny - 0.5)
            # Annotate cell percentages if grid isn't overly dense
            if nx <= 12 and ny <= 11:
                for r_i in range(ny):
                    for c_i in range(nx):
                        val = arr[r_i, c_i]
                        if math.isfinite(val):
                            txt_c = "white" if val >= 58.0 else "#1a1a1a"
                            ax.text(c_i, r_i, f"{val:.0f}", ha="center", va="center", color=txt_c, fontsize=6.5)
        for idx in range(len(protos), nrows * ncols):
            axes[idx // ncols][idx % ncols].axis("off")
        fig.suptitle(f"{diag['title']} — Utilization (%)", fontsize=12, fontweight="bold")
        fig.tight_layout(rect=[0, 0, 0.94, 0.95])
        if im_ref is not None:
            cax = fig.add_axes([0.95, 0.12, 0.015, 0.76])
            fig.colorbar(im_ref, cax=cax, label="Steady-State Utilization (%)")
        for ext in ("png", "svg"):
            dest = out_dir / f"heatmap_{diag['slug']}.{ext}"
            fig.savefig(dest, bbox_inches="tight")
            written.append(dest)
        plt.close(fig)

        # 2. Winner-Take-All Territory Map (Raw Util vs Quality-Adjusted)
        if len(protos) >= 2:
            fig, (ax_u, ax_q) = plt.subplots(
                1, 2, figsize=(max(11.0, 1.15 * nx + 4.5), max(4.8, 0.52 * ny + 1.8)), dpi=140
            )
            for ax, grids, subtitle in [
                (ax_u, diag["util_grids"], "Throughput Winner (Util %)"),
                (ax_q, diag["qual_grids"], "Quality-Adjusted Winner (Util / OfferAmp / (1 + Q95/RTT))"),
            ]:
                rgba = np.ones((ny, nx, 4), dtype=float)
                for r_i in range(ny):
                    for c_i in range(nx):
                        best_p, best_v = None, -1.0
                        for p in protos:
                            v = grids[p][r_i][c_i]
                            if math.isfinite(v) and v > best_v:
                                best_v, best_p = v, p
                        if best_p is not None:
                            rgb = mcolors.to_rgb(PROTO_COLORS.get(best_p, "#666666"))
                            alpha = min(1.0, max(0.22, 0.22 + 0.78 * min(best_v, 100.0) / 100.0))
                            rgba[r_i, c_i, :3] = rgb
                            rgba[r_i, c_i, 3] = alpha
                            if nx <= 18 and ny <= 11:
                                txt_c = "white" if alpha > 0.55 else "#111111"
                                lbl = f"{PROTO_SHORT.get(best_p, best_p[:4])}\n{best_v:.0f}"
                                ax.text(c_i, r_i, lbl, ha="center", va="center", color=txt_c,
                                        fontsize=6.0 if nx > 12 else 6.8, fontweight="bold")
                ax.imshow(rgba, origin="lower", aspect="auto")
                ax.set_title(subtitle, fontsize=10, fontweight="bold")
                ax.set_xticks(range(nx))
                ax.set_xticklabels(diag["x_ticks"], rotation=45, ha="right", fontsize=7.5)
                ax.set_yticks(range(ny))
                ax.set_yticklabels(diag["y_ticks"], fontsize=7.5)
                ax.set_xlabel(diag["x_label"], fontsize=8.5)
                ax.set_ylabel(diag["y_label"], fontsize=8.5)
                if diag["x_has_zero_anchor"]:
                    ax.axvline(0.5, color="black", linestyle="--", linewidth=1.2)
            patches = [mpatches.Patch(color=PROTO_COLORS.get(p, "#666666"), label=f"{PROTO_SHORT.get(p, p)} ({p})") for p in protos]
            fig.legend(handles=patches, loc="lower center", ncol=min(len(protos), 7), fontsize=8, frameon=True)
            fig.suptitle(f"{diag['title']} — Protocol Territory Map", fontsize=12, fontweight="bold")
            fig.tight_layout(rect=[0, 0.08, 1, 0.94])
            for ext in ("png", "svg"):
                dest = out_dir / f"winner_{diag['slug']}.{ext}"
                fig.savefig(dest, bbox_inches="tight")
                written.append(dest)
            plt.close(fig)

        # 3. 2D DCT-II Orthonormal Frequency Spectrum
        dct_protos = [p for p in protos if p in diag["dct_coeffs"]]
        if dct_protos:
            dn_cols = min(4, len(dct_protos))
            dn_rows = math.ceil(len(dct_protos) / dn_cols)
            fig, axes = plt.subplots(dn_rows, dn_cols, figsize=(4.0 * dn_cols, 3.6 * dn_rows), squeeze=False, dpi=140)
            im_d = None
            all_vals = [math.log10(abs(v) + 1.0) for p in dct_protos for row in diag["dct_coeffs"][p] for v in row]
            vmax_d = max(all_vals) if all_vals else 1.0
            for idx, p in enumerate(dct_protos):
                ax = axes[idx // dn_cols][idx % dn_cols]
                coeff = np.array(diag["dct_coeffs"][p], dtype=float)
                mag = np.log10(np.abs(coeff) + 1.0)
                im_d = ax.imshow(mag, origin="upper", aspect="auto", cmap="magma", vmin=0.0, vmax=vmax_d)
                st = diag["dct_stats"][p]
                ax.set_title(
                    f"{p}\nDC={st['dc_mean']:.1f}% | Ex={st['e_x_pct']:.0f}% Ey={st['e_y_pct']:.0f}% Ec={st['e_couple_pct']:.0f}% Hi={st['e_high_pct']:.1f}%",
                    fontsize=8.2, fontweight="bold",
                )
                ax.set_xlabel("X Spatial Freq u (DCT-II)", fontsize=7.5)
                ax.set_ylabel("Y Spatial Freq v (DCT-II)", fontsize=7.5)
            for idx in range(len(dct_protos), dn_rows * dn_cols):
                axes[idx // dn_cols][idx % dn_cols].axis("off")
            fig.suptitle(f"{diag['title']} — 2D DCT-II Spectrum (log10(|C|+1))", fontsize=11.5, fontweight="bold")
            fig.tight_layout(rect=[0, 0, 0.94, 0.94])
            if im_d is not None:
                cax = fig.add_axes([0.95, 0.12, 0.015, 0.76])
                fig.colorbar(im_d, cax=cax, label="log10(|C(u,v)| + 1)")
            for ext in ("png", "svg"):
                dest = out_dir / f"dct_{diag['slug']}.{ext}"
                fig.savefig(dest, bbox_inches="tight")
                written.append(dest)
            plt.close(fig)

    # 4. M7 Control-Theoretic Bode Plot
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
            fnorm = rtt_s / tp
            by_p[str(r["mode"])].append((fnorm, fnum(r, "bode_gain_db") or 0.0, fnum(r, "bode_phase_deg") or 0.0))
        for p in ordered_protos(set(by_p)):
            agg: dict[float, list[tuple[float, float]]] = defaultdict(list)
            for fn, gdb, ph in sorted(by_p[p]):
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
        f"- **Spec**: `SSCP-SWEEP-v2` (Unified log2 Phase Grids + 2D DCT-II) | **Total**: `{len(rows)}` | "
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

    # 2D DCT-II Spectral Decomposition Summary
    diagrams = extract_phase_diagrams(rows)
    dct_sections = [d for d in diagrams if d["dct_stats"]]
    if dct_sections:
        lines += ["## 2D DCT-II Parameter-Space Spectral Decomposition (log2 Grids)", ""]
        for d in dct_sections:
            lines += [
                f"### {d['title']}",
                "",
                "| Protocol | Mean Util (DC) | DC Energy % | Pure X-Axis % | Pure Y-Axis % | X*Y Coupling % | High-Freq Cliff % |",
                "|:---|---:|---:|---:|---:|---:|---:|",
            ]
            for p in d["protos"]:
                st = d["dct_stats"].get(p)
                if not st:
                    continue
                lines.append(
                    f"| `{p}` | {st['dc_mean']:.1f}% | {st['e_dc_pct']:.1f}% | {st['e_x_pct']:.1f}% | "
                    f"{st['e_y_pct']:.1f}% | {st['e_couple_pct']:.1f}% | {st['e_high_pct']:.1f}% |"
                )
            lines.append("")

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
        for r in sorted(by_matrix[mat], key=lambda x: (str(x.get("scenario")), inum(x, "flows", 1), inum(x, "rtt"), inum(x, "loss_ppm"), inum(x, "ge_loss_ppm"), str(x.get("q_token", "")), fnum(x, "sine_period_s") or 0.0, str(x.get("mode")), str(x.get("mode2", "")))):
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
            lines += ["## Generated Phase Heatmaps, Winner Maps, 2D DCT & Bode Plots", ""]
            for p in sorted(plots):
                if p.suffix == ".png":
                    lines.append(f"- `{p.name}`")
            lines.append("")

    report_path = out_dir / "report.md"
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return report_path


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description="Analyze SSCP-SWEEP-v2 CSV/JSONL and render Heatmaps, Winner Maps, 2D DCT, and Bode plots.")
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

    rows = _load(args.input)
    base_rows = _load(args.baseline) if (args.baseline and args.baseline.exists()) else None
    write_summary_report(args.out, rows, title=args.title, baseline_rows=base_rows,
                         baseline_label=args.baseline_label, plot_dir=args.out / "plots")
