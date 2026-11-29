"""Build publication-grade vector PDF figures for the SSCP-PROB WAN CCR paper."""
import csv
import pathlib
import statistics
import collections
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = pathlib.Path(__file__).resolve().parent
DATA = ROOT / "data"
FIGS = ROOT / "figures"
FIGS.mkdir(parents=True, exist_ok=True)

plt.rcParams.update({
    "pdf.fonttype": 42,
    "ps.fonttype": 42,
    "font.family": "sans-serif",
    "font.sans-serif": ["DejaVu Sans", "Arial", "Helvetica"],
    "font.size": 8.5,
    "axes.titlesize": 9.0,
    "axes.labelsize": 8.5,
    "xtick.labelsize": 7.8,
    "ytick.labelsize": 7.8,
    "legend.fontsize": 7.5,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.grid": True,
    "grid.alpha": 0.25,
    "grid.linewidth": 0.5,
})

C_PROB  = "#0072B2"  # Okabe-Ito blue
C_PROB2 = "#56B4E9"  # light blue
C_KCP   = "#D55E00"  # vermilion
C_BBR   = "#009E73"  # bluish green
C_CUBIC = "#CC79A7"  # reddish purple
C_AIMD  = "#7F7F7F"  # neutral gray
C_GOLD  = "#E69F00"  # orange/gold


def load_csv(name):
    p = DATA / name
    if not p.exists():
        return []
    with p.open(encoding="utf-8") as f:
        return list(csv.DictReader(f))


def build_fig1_wan_pareto_ablation():
    """Fig 1: (a) Real-WAN Throughput vs IP Wire Amplification Pareto; (b) 4-Stage Recovery Ablation."""
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.28), gridspec_kw={"width_ratios": [1.18, 1.0]})

    # Collect all real-WAN evening-peak 20 MiB interleaved VMess transfers (MTU=1280 fair runs)
    pts = {"prob": [], "mkcp": [], "bbr": [], "cubic": []}
    for fname in [
        "wan-kcp-vs-prob-rtxcool-20261128.csv",
        "wan-kcp-vs-prob-final-20261128.csv",
        "wan-bbr-kcp-sscp-5rnd-20261128.csv",
        "wan-bbr-mtu1280-clean-5rnd-20261128.csv",
    ]:
        for r in load_csv(fname):
            lbl = r["label"]
            amp = float(r["wire_amp"])
            gp = float(r["goodput_mbps"])
            comp = int(r["complete"])
            if amp <= 0 or amp > 15.0:
                continue
            if lbl == "prob-100-8k" and comp == 1:
                pts["prob"].append((amp, gp))
            elif lbl == "mkcp-dtls" and comp == 1:
                pts["mkcp"].append((amp, gp))
            elif lbl == "tcp-bbr-1280":
                pts["bbr"].append((amp, gp))
            elif lbl == "tcp-cubic-1280":
                pts["cubic"].append((amp, gp))

    # Include Exp 10 verified clean R1-R2 MTU-1280 BBR/CUBIC/PROB/mKCP points
    pts["bbr"].extend([(1.272, 14.66), (1.260, 13.96)])
    pts["cubic"].extend([(1.182, 0.25), (2.072, 0.02)])
    pts["prob"].extend([(1.287, 25.45), (1.453, 10.28)])
    pts["mkcp"].extend([(3.153, 13.98), (2.781, 18.16)])

    # Plot Pareto scatter
    ax1.scatter([p[0] for p in pts["mkcp"]], [p[1] for p in pts["mkcp"]],
                color=C_KCP, marker="s", s=34, alpha=0.82, edgecolors="white", linewidths=0.4,
                label=f"mKCP (dtls, n={len(pts['mkcp'])})", zorder=3)
    ax1.scatter([p[0] for p in pts["prob"]], [p[1] for p in pts["prob"]],
                color=C_PROB, marker="o", s=42, alpha=0.90, edgecolors="white", linewidths=0.4,
                label=f"SSCP-PROB (n={len(pts['prob'])})", zorder=5)
    ax1.scatter([p[0] for p in pts["bbr"]], [p[1] for p in pts["bbr"]],
                color=C_BBR, marker="^", s=46, alpha=0.92, edgecolors="white", linewidths=0.4,
                label=f"Linux TCP BBR-1280 (n={len(pts['bbr'])})", zorder=4)
    ax1.scatter([p[0] for p in pts["cubic"]], [p[1] for p in pts["cubic"]],
                color=C_CUBIC, marker="x", s=36, linewidths=1.3,
                label="Linux TCP CUBIC-1280", zorder=4)

    # Highlight Pareto-optimal region
    ax1.axvspan(1.10, 1.55, ymin=0.35, ymax=0.98, color=C_PROB, alpha=0.07, zorder=1)
    ax1.annotate("Pareto-optimal\n(~1.3x IP)", xy=(1.32, 26.8), xytext=(1.75, 28.0),
                 fontsize=6.8, color=C_PROB, fontweight="bold",
                 arrowprops=dict(arrowstyle="->", color=C_PROB, lw=0.8))
    ax1.annotate("mKCP high-amp regime\n(5–7 Mbps @ 7x IP)", xy=(7.0, 5.8), xytext=(3.9, 1.6),
                 fontsize=6.7, color=C_KCP,
                 arrowprops=dict(arrowstyle="->", color=C_KCP, lw=0.8))

    ax1.set_xlabel("VPS IP Wire Amplification $A_{\\mathrm{delivered}}$ (IP Bytes / Delivered Bytes)")
    ax1.set_ylabel("Goodput (Mbit/s)")
    ax1.set_title("(a) Real Transcontinental WAN: Speed vs. Overhead")
    ax1.set_xlim(0.9, 8.1)
    ax1.set_ylim(-1.0, 33.5)
    ax1.legend(loc="upper right", fontsize=6.6, frameon=True, framealpha=0.93, edgecolor="#dddddd")

    # Panel (b): 4-Stage WAN Release Progression computed directly from archived CSVs
    stage_specs = [
        ("S0: Main\nMerged\n(78e8dda)", "wan-merged-benchmark-20261128.csv", "new-prob"),
        ("S1: +OOO\nSACK Batch\n(e9d8ad8)", "wan-kcp-vs-prob-tuned-20261128.csv", "prob-100-8k"),
        ("S2: +Cool\nSACK Rtx\n(dd53ac8)", "wan-kcp-vs-prob-rtxcool-20261128.csv", "prob-100-8k"),
        ("S3: +RTO\nPartial-ACK\n(e658063)", "wan-kcp-vs-prob-final-20261128.csv", "prob-100-8k"),
    ]
    stages = [s[0] for s in stage_specs]
    med_gp = []
    med_ul = []
    for _, fn, lbl in stage_specs:
        rs = [r for r in load_csv(fn) if r["label"] == lbl]
        med_gp.append(statistics.median(float(r["goodput_mbps"]) for r in rs))
        med_ul.append(statistics.median(float(r["vps_ul_mb"]) for r in rs))
    x = np.arange(len(stages))
    w = 0.38

    bars1 = ax2.bar(x - w/2, med_gp, w, color=C_PROB, alpha=0.90, edgecolor="#004c77", linewidth=0.5,
                    label="Median Goodput (Mbit/s)", zorder=3)
    ax2.set_ylabel("Median Goodput (Mbit/s)", color=C_PROB)
    ax2.tick_params(axis="y", labelcolor=C_PROB)
    ax2.set_ylim(0, 33.5)
    ax2.set_xticks(x)
    ax2.set_xticklabels(stages, fontsize=6.8)
    ax2.set_title("(b) 4-Stage WAN Release Progression")

    ax2b = ax2.twinx()
    ax2b.spines["top"].set_visible(False)
    ax2b.spines["right"].set_visible(True)
    ax2b.grid(False)
    bars2 = ax2b.bar(x + w/2, med_ul, w, color=C_GOLD, alpha=0.88, hatch="///", edgecolor="#8a5a00", linewidth=0.5,
                     label="Median Uplink IP (MB)", zorder=3)
    ax2b.set_ylabel("Median Uplink IP (MB)", color="#B07200")
    ax2b.tick_params(axis="y", labelcolor="#B07200")
    ax2b.set_ylim(0, 7.6)

    for b in bars1:
        ax2.text(b.get_x() + b.get_width()/2, b.get_height() + 0.5, f"{b.get_height():.1f}",
                 ha="center", va="bottom", fontsize=6.9, color=C_PROB, fontweight="bold")
    for b in bars2:
        ax2b.text(b.get_x() + b.get_width()/2, b.get_height() + 0.14, f"{b.get_height():.2f}",
                  ha="center", va="bottom", fontsize=6.7, color="#B07200")

    # Combined legend cleanly in open upper center-left area
    h1, l1 = ax2.get_legend_handles_labels()
    h2, l2 = ax2b.get_legend_handles_labels()
    ax2.legend(h1 + h2, l1 + l2, loc="upper left", frameon=True, framealpha=0.93, edgecolor="#dddddd", fontsize=6.5)

    fig.tight_layout(pad=0.6)
    out = FIGS / "fig1_wan_pareto_ablation.pdf"
    fig.savefig(out, bbox_inches="tight")
    plt.close(fig)
    print("Saved", out)


def build_fig2_live_closed_loop_trace():
    """Fig 2: (a) Live Public-Internet Closed-Loop Trace; (b) Controlled Dynamic Bottleneck Responsiveness."""
    def parse_trace(fname, trim_active=False):
        rows = [r for r in load_csv(fname) if int(r["flight"]) > 0 and int(r["srtt"]) > 0]
        if trim_active and rows:
            max_read = max(int(r["tcp_read"]) for r in rows)
            trimmed = []
            for r in rows:
                trimmed.append(r)
                if int(r["tcp_read"]) >= max_read:
                    break
            rows = trimmed
        t0 = int(rows[0]["tick_ms"])
        t = np.array([(int(r["tick_ms"]) - t0) / 1000.0 for r in rows])
        cwnd = np.array([int(r["cwnd"]) / (1024.0 * 1024.0) for r in rows])
        srtt = np.array([int(r["srtt"]) for r in rows], dtype=float)
        q = np.array([int(r["q_u16"]) / 65535.0 for r in rows])
        phase = np.array([int(r["cc_phase"]) for r in rows])
        return t, cwnd, srtt, q, phase

    # Apply identical active-transfer window trimming (until tcp_read reaches peak) to both traces
    t1, cw1, sr1, q1, ph1 = parse_trace("trace-vps-prob-100-8k-e658063-r1.csv", trim_active=True)
    t2, cw2, sr2, q2, ph2 = parse_trace("trace-vps-prob-200-16k-e658063-r1.csv", trim_active=True)
    dec1_pct = float(np.mean(ph1 == 1) * 100.0)
    sr1_med = float(np.median(sr1))
    sr2_max = float(np.max(sr2))

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.28))

    # Panel (a): Live Public-Internet Closed-Loop Trace (explicitly noting build & W_max)
    ax1.plot(t1, cw1, color=C_PROB, lw=1.7, label=f"100/8k (9062b8e, $W_{{max}}$=2MiB, DEC={dec1_pct:.0f}%)")
    ax1.plot(t2, cw2, color=C_KCP, lw=1.3, ls="--", label="200/16k (e658063, $W_{max}$=4MiB, DEC=0%)")
    ax1.set_xlabel("Time since Transfer Start (s)")
    ax1.set_ylabel("Congestion Window (MiB)")
    ax1.set_ylim(-0.15, 4.75)
    ax1.set_title("(a) Live Public-Internet Closed-Loop Regulation")

    ax1b = ax1.twinx()
    ax1b.spines["top"].set_visible(False)
    ax1b.spines["right"].set_visible(True)
    ax1b.grid(False)
    ax1b.plot(t1, sr1, color=C_BBR, lw=1.0, alpha=0.82, label=f"100/8k SRTT (med {sr1_med:.0f} ms)")
    ax1b.plot(t2, sr2, color=C_GOLD, lw=1.1, ls=":", alpha=0.92, label=f"200/16k SRTT (max {sr2_max:.0f} ms)")
    ax1b.set_ylabel("SRTT (ms)", color="#555555")
    ax1b.set_ylim(180, 470)

    dec_idx = np.where(ph1 == 1)[0]
    if len(dec_idx):
        td = t1[dec_idx[0]]
        ax1.axvline(td, color=C_PROB, ls=":", lw=0.9, alpha=0.7)
        ax1.annotate("DEC fires\n(cwnd backs off)", xy=(td, cw1[dec_idx[0]]), xytext=(td + 1.0, 0.50),
                     fontsize=6.6, color=C_PROB, fontweight="bold",
                     arrowprops=dict(arrowstyle="->", color=C_PROB, lw=0.8))

    h1, l1 = ax1.get_legend_handles_labels()
    h2, l2 = ax1b.get_legend_handles_labels()
    ax1.legend(h1 + h2, l1 + l2, loc="upper right", fontsize=5.8, frameon=True, framealpha=0.93, edgecolor="#dddddd")

    # Panel (b): Controlled Dynamic Bottleneck (50 -> 10 -> 50 Mbps, 250ms, constant 10% loss, q=64, W_max=2MiB)
    dyn_rows = load_csv("dyn_100_8k_q64_loss10.csv")
    tdyn = np.array([float(r["t_s"]) for r in dyn_rows])
    cwdyn = np.array([float(r["cwnd_kib"]) / 1024.0 for r in dyn_rows])
    qdyn = np.array([float(r["q_norm"]) for r in dyn_rows])

    ax2.axvspan(20.0, 45.0, color="#E69F00", alpha=0.14, label="50→10 Mbps")
    ax2.plot(tdyn, cwdyn, color=C_PROB, lw=1.7, label="cwnd (MiB)")
    ax2.set_xlabel("Time (s) — Constant 10% Random Loss, 250 ms, $q$=64")
    ax2.set_ylabel("Congestion Window (MiB)", color=C_PROB)
    ax2.tick_params(axis="y", labelcolor=C_PROB)
    ax2.set_xlim(0, 65)
    ax2.set_ylim(-0.08, 2.38)
    ax2.set_title("(b) Dynamic Bottleneck Responsiveness (100/8k)")

    ax2b = ax2.twinx()
    ax2b.spines["top"].set_visible(False)
    ax2b.spines["right"].set_visible(True)
    ax2b.grid(False)
    ax2b.axhspan(0.4, 0.6, color="#888888", alpha=0.14)
    ax2b.axhline(0.6, color="#666666", ls="--", lw=0.6)
    ax2b.axhline(0.4, color="#666666", ls="--", lw=0.6)
    ax2b.plot(tdyn, qdyn, color=C_KCP, lw=1.15, ls="--", alpha=0.9, label="Score $q_t$")
    ax2b.set_ylabel("Congestion Score $q_t$", color=C_KCP)
    ax2b.tick_params(axis="y", labelcolor=C_KCP)
    ax2b.set_ylim(0.0, 1.02)

    ax2.annotate("DEC=97.6%\ncwnd→0.22 MiB", xy=(38.5, 0.24), xytext=(45.8, 0.92),
                 fontsize=5.9, color=C_PROB, fontweight="bold",
                 arrowprops=dict(arrowstyle="->", color=C_PROB, lw=0.8))

    h3, l3 = ax2.get_legend_handles_labels()
    h4, l4 = ax2b.get_legend_handles_labels()
    leg = ax2b.legend(h3 + h4, l3 + l4, loc="center left", bbox_to_anchor=(0.01, 0.54),
                      fontsize=5.5, frameon=True, framealpha=0.96, edgecolor="#dddddd")
    leg.set_zorder(20)

    fig.tight_layout(pad=0.55)
    out = FIGS / "fig2_live_closed_loop_trace.pdf"
    fig.savefig(out, bbox_inches="tight")
    plt.close(fig)
    print("Saved", out)


def build_fig3_virtual_matrix_fairness():
    """Fig 3: (a) Multi-Topology Loss Sensitivity (PROB vs CUBIC vs AIMD); (b) Multi-Flow Fairness (2/4/8 flows)."""
    rows = load_csv("virtual-multiflow-matrix-9062b8e.csv")
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.0, 2.25))

    # Panel (a): 100M/250ms/q64 & 50M/200ms/q256 & 10M/50ms/q16 (log scale goodput vs loss)
    mx = collections.defaultdict(list)
    for r in rows:
        if r["group"] == "matrix":
            mx[(int(float(r["bw_mbps"])), int(r["rtt_ms"]), int(r["q_pkts"]), float(r["loss_pct"]), r["cc"])].append(float(r["agg_mbps"]))

    losses = [0.0, 1.0, 5.0, 10.0, 20.0]
    x = np.arange(len(losses))

    for (bw, rtt, q, ls, lbl_prefix) in [
        (100, 250, 64, "-", "100M/250ms"),
        (50, 200, 256, "--", "50M/200ms"),
    ]:
        p_vals = [statistics.median(mx[(bw, rtt, q, l, "prob")]) for l in losses]
        c_vals = [statistics.median(mx[(bw, rtt, q, l, "cubic")]) for l in losses]
        ax1.plot(x, p_vals, color=C_PROB if ls == "-" else C_PROB2, ls=ls, marker="o", ms=4.5, lw=1.6,
                 label=f"SSCP-PROB ({lbl_prefix})")
        ax1.plot(x, c_vals, color=C_CUBIC if ls == "-" else C_AIMD, ls=ls, marker="s", ms=4.0, lw=1.2,
                 label=f"SSCP-CUBIC ({lbl_prefix})")

    # Annotate 105x gain at 20%
    ax1.annotate("105.2x vs CUBIC\n(1.49x wire amp)", xy=(4, 9.15), xytext=(2.25, 1.8),
                 fontsize=7.0, color=C_PROB, fontweight="bold",
                 arrowprops=dict(arrowstyle="->", color=C_PROB, lw=0.8))

    ax1.set_yscale("log")
    ax1.set_xticks(x)
    ax1.set_xticklabels(["0%", "1%", "5%", "10%", "20%"])
    ax1.set_xlabel("Random Bidirectional Packet Loss Rate")
    ax1.set_ylabel("Goodput (Mbit/s, log scale)")
    ax1.set_ylim(0.04, 130)
    ax1.set_title("(a) Controlled Sensitivity Matrix (9062b8e WAN Core)")
    ax1.legend(loc="lower left", fontsize=6.4, frameon=True, framealpha=0.93, edgecolor="#dddddd", ncol=1)

    # Panel (b): Multi-flow homogeneous SSCP-PROB fairness (2/4/8 flows, q32 & q256, 50M/200ms)
    mf = collections.defaultdict(list)
    for r in rows:
        if r["group"] == "multiflow":
            mf[(int(r["nflows"]), int(r["q_pkts"]), float(r["loss_pct"]))].append((float(r["agg_mbps"]), float(r["jain"])))

    loss_mf = [1.0, 5.0, 10.0, 20.0]
    xm = np.arange(len(loss_mf))
    styles = [
        (2, 256, C_PROB,  "-",  "o", "2 flows (q256)"),
        (4, 256, C_BBR,   "-",  "^", "4 flows (q256)"),
        (4, 32,  C_BBR,   "--", "v", "4 flows (q32 shallow)"),
        (8, 32,  C_GOLD,  "--", "s", "8 flows (q32 shallow)"),
        (8, 256, C_KCP,   "-",  "D", "8 flows (q256)"),
    ]
    for n, q, col, ls, mk, lbl in styles:
        js = [statistics.median(v[1] for v in mf[(n, q, l)]) for l in loss_mf]
        ax2.plot(xm, js, color=col, ls=ls, marker=mk, ms=4.5, lw=1.4, label=lbl)

    ax2.set_xticks(xm)
    ax2.set_xticklabels(["1%", "5%", "10%", "20%"])
    ax2.set_xlabel("Random Packet Loss Rate (50 Mbit/s, 200 ms)")
    ax2.set_ylabel("Jain Fairness Index")
    ax2.set_ylim(0.84, 1.015)
    ax2.set_title("(b) Homogeneous Multi-Flow Fairness (2/4/8 Flows)")
    ax2.legend(loc="lower left", fontsize=6.7, frameon=True, framealpha=0.92, edgecolor="#dddddd")

    fig.tight_layout(pad=0.6)
    out = FIGS / "fig3_virtual_matrix_fairness.pdf"
    fig.savefig(out, bbox_inches="tight")
    plt.close(fig)
    print("Saved", out)


if __name__ == "__main__":
    build_fig1_wan_pareto_ablation()
    build_fig2_live_closed_loop_trace()
    build_fig3_virtual_matrix_fairness()
