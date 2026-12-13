#!/usr/bin/env python3
"""Offline per-flow plotter for sscp-relay --trace CSV logs.

Purpose:
  Read a per-flow trace CSV emitted by `sscp-relay --trace FILE` (including logs
  compacted by `--trace-max-kb`), print per-flow summary stats, and render a
  clean 6-panel diagnostic figure:
    1. Live Send Throughput (Mbps)
    2. Congestion Window cwnd (KB)
    3. Form B Adaptive Span (ms)
    4. Form B Causal Correlation p_k (r_+^2)
    5. Queue Delay srtt - rtt_base (ms) vs median 1.25 * span threshold
    6. Instantaneous Retransmit Rate (%) & RTO markers

Usage:
  python relay/plot_trace.py trace.csv [--out flows.png] [--top 6] [--min-kb 64]
"""
from __future__ import annotations

import argparse
import csv
import sys
from collections import defaultdict
from pathlib import Path


def load_trace(csv_path: Path) -> dict[int, list[dict]]:
    flows: dict[int, list[dict]] = defaultdict(list)
    with csv_path.open("r", encoding="utf-8", errors="replace", newline="") as fp:
        reader = csv.DictReader(fp)
        t0 = None
        for row in reader:
            if row.get("event") not in ("sample", "switch", None, ""):
                continue
            t_ms = float(row["tick_ms"])
            if t0 is None:
                t0 = t_ms
            fid = int(row["flow_id"])
            srtt = float(row["srtt"])
            base = float(row["rtt_base"])
            flows[fid].append({
                "t": (t_ms - t0) / 1000.0,
                "from_tcp": int(row["tcp_read"]),
                "to_tcp": int(row["tcp_written"]),
                "cwnd_kb": float(row["cwnd"]) / 1024.0,
                "flight_kb": float(row["flight"]) / 1024.0,
                "srtt": srtt,
                "base": base,
                "q_ms": max(0.0, srtt - base) if base > 0 else 0.0,
                "span": float(row.get("span_ms") or 0.0),
                "pk": float(row.get("prob_pk") or 0.0),
                "phase": int(row.get("cc_phase") or 0),
                "sent_cnt": int(row.get("sent_cnt") or 0),
                "rtx_cnt": int(row.get("rtx_cnt") or 0),
                "timeouts": int(row.get("timeouts") or 0),
            })
    return flows


def main() -> int:
    parser = argparse.ArgumentParser(description="Offline 6-panel per-flow plotter for sscp-relay --trace CSV")
    parser.add_argument("csv", help="Path to --trace CSV file")
    parser.add_argument("--out", default="", help="Output PNG path (default: <csv>.png)")
    parser.add_argument("--top", type=int, default=6, help="Number of top active flows to plot")
    parser.add_argument("--min-kb", type=float, default=64.0, help="Ignore flows sending less than N KB")
    parser.add_argument("--tail-sec", type=float, default=0.0, help="Only plot last N seconds (0 = all)")
    parser.add_argument("--title", default="", help="Custom chart title")
    args = parser.parse_args()

    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError as exc:
        print(f"matplotlib is required: {exc}", file=sys.stderr)
        return 1

    csv_path = Path(args.csv)
    flows = load_trace(csv_path)
    if not flows:
        print(f"No sample rows found in {csv_path}", file=sys.stderr)
        return 1

    if args.tail_sec > 0:
        t_max = max(p["t"] for pts in flows.values() for p in pts)
        t_cut = t_max - args.tail_sec
        flows = {fid: [p for p in pts if p["t"] >= t_cut] for fid, pts in flows.items()}

    ranked = []
    min_bytes = int(args.min_kb * 1024.0)
    for fid, pts in flows.items():
        pts.sort(key=lambda p: p["t"])
        if len(pts) < 2:
            continue
        dbytes = max(0, pts[-1]["from_tcp"] - pts[0]["from_tcp"])
        if dbytes < min_bytes:
            continue
        ranked.append((dbytes, fid, pts))
    ranked.sort(key=lambda x: x[0], reverse=True)
    selected = ranked[: args.top]
    if not selected:
        print(f"No flows exceeded --min-kb {args.min_kb}. Try --min-kb 0.", file=sys.stderr)
        return 1

    cmap = plt.get_cmap("tab10")
    fig, axes = plt.subplots(3, 2, figsize=(15, 11), sharex=True, dpi=150)
    axes = axes.flatten()

    all_spans, all_q, flow_rates = [], [], []
    tot_sent = tot_rtx = 0

    for idx, (dbytes, fid, pts) in enumerate(selected):
        color = cmap(idx % 10)
        ts = [p["t"] for p in pts]
        rates, rtx_rates, rto_t, rto_y = [0.0], [0.0], [], []
        ema = 0.0
        for i in range(1, len(pts)):
            dt = max(0.05, ts[i] - ts[i - 1])
            raw_r = max(0.0, (pts[i]["from_tcp"] - pts[i - 1]["from_tcp"]) * 8.0 / (dt * 1e6))
            ema = 0.55 * ema + 0.45 * raw_r if i > 1 else raw_r
            rates.append(ema)
            ds = max(0, pts[i]["sent_cnt"] - pts[i - 1]["sent_cnt"])
            dr = max(0, pts[i]["rtx_cnt"] - pts[i - 1]["rtx_cnt"])
            denom = max(ds, dr)
            rr = (100.0 * dr / denom) if denom > 0 else 0.0
            rtx_rates.append(rr)
            if pts[i]["timeouts"] > pts[i - 1]["timeouts"]:
                rto_t.append(ts[i])
                rto_y.append(rr)

        dur = max(0.1, ts[-1] - ts[0])
        avg_mbps = (dbytes * 8.0) / (dur * 1e6)
        flow_rates.append(avg_mbps)
        f_sent = max(0, pts[-1]["sent_cnt"] - pts[0]["sent_cnt"])
        f_rtx = max(0, pts[-1]["rtx_cnt"] - pts[0]["rtx_cnt"])
        f_rto = max(0, pts[-1]["timeouts"] - pts[0]["timeouts"])
        tot_sent += f_sent
        tot_rtx += f_rtx
        spans = [p["span"] for p in pts if p["span"] > 0]
        qs = [p["q_ms"] for p in pts]
        pks = [p["pk"] for p in pts]
        all_spans.extend(spans)
        all_q.extend(qs)

        med_s = sorted(spans)[len(spans) // 2] if spans else 0.0
        med_q = sorted(qs)[len(qs) // 2] if qs else 0.0
        f_rtx_pct = 100.0 * f_rtx / max(1, max(f_sent, f_rtx))
        print(
            f"Flow #{fid}: {dur:.1f}s | {dbytes/1e6:.2f}MB ({avg_mbps:.2f}Mbps) | "
            f"cwnd_max={max(p['cwnd_kb'] for p in pts):.0f}KB | span_med={med_s:.1f}ms | "
            f"pk_max={max(pks):.3f} | q_med={med_q:.1f}ms | RTX={f_rtx_pct:.2f}% | RTO={f_rto}"
        )

        lbl = f"#{fid} ({avg_mbps:.1f}M, S={pts[-1]['span']:.1f})"
        axes[0].plot(ts, rates, color=color, lw=1.6, label=lbl)
        axes[1].plot(ts, [p["cwnd_kb"] for p in pts], color=color, lw=1.6)
        axes[2].plot(ts, [p["span"] for p in pts], color=color, lw=1.7)
        axes[3].plot(ts, pks, color=color, lw=1.5)
        axes[4].plot(ts, qs, color=color, lw=1.5)
        axes[5].plot(ts, rtx_rates, color=color, lw=1.4)
        if rto_t:
            axes[5].scatter(rto_t, rto_y, color="#d62728", marker="x", s=45, zorder=5)

    jain = 0.0
    if flow_rates and sum(r * r for r in flow_rates) > 0:
        jain = (sum(flow_rates) ** 2) / (len(flow_rates) * sum(r * r for r in flow_rates))
    med_span = sorted(all_spans)[len(all_spans) // 2] if all_spans else 0.0
    med_q = sorted(all_q)[len(all_q) // 2] if all_q else 0.0
    tot_denom = max(tot_sent, tot_rtx)
    rtx_overall = (100.0 * tot_rtx / tot_denom) if tot_denom > 0 else 0.0

    if med_span > 0:
        axes[4].axhline(1.25 * med_span, color="#333333", ls="--", lw=1.1, label=f"1.25*span={1.25*med_span:.1f}ms")
        axes[4].legend(loc="upper right", fontsize=8)

    titles = [
        ("1. Live Send Throughput (Mbps)", "Mbps"),
        ("2. Congestion Window cwnd (KB)", "KB"),
        ("3. Form B Adaptive Span (ms)", "ms"),
        ("4. Form B Causal Correlation p_k (r_+^2)", "p_k"),
        ("5. Queue Delay srtt - rtt_base (ms)", "ms"),
        ("6. Instantaneous Retransmit Rate (%) & RTO", "RTX %"),
    ]
    for ax, (t, yl) in zip(axes, titles):
        ax.set_title(t, loc="left", fontsize=10, fontweight="bold")
        ax.set_ylabel(yl)
        ax.grid(True, alpha=0.25)
    axes[0].legend(loc="upper right", ncol=2, fontsize=8, framealpha=0.85)
    axes[3].set_ylim(-0.05, 1.05)
    axes[4].set_xlabel("Time (s)")
    axes[5].set_xlabel("Time (s)")

    title = args.title or f"SSCP Per-Flow Trace ({csv_path.name})"
    subtitle = (
        f"Top-{len(selected)}/{len(flows)} flows | Jain={jain:.3f} | "
        f"Median span={med_span:.1f} ms | Median queue={med_q:.1f} ms | "
        f"Overall RTX={rtx_overall:.2f}% ({tot_rtx}/{tot_denom})"
    )
    fig.suptitle(f"{title}\n{subtitle}", fontsize=11.5, fontweight="bold", y=0.995)
    fig.tight_layout(rect=[0, 0, 1, 0.955])

    out_path = Path(args.out) if args.out else csv_path.with_suffix(".png")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=150)
    plt.close(fig)
    print(f"Saved {out_path} ({subtitle})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
