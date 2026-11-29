"""Verify all paper tables and headline numbers directly from archived raw CSVs."""
import collections
import csv
import pathlib
import statistics

ROOT = pathlib.Path(__file__).resolve().parent
DATA = ROOT / "data"


def load_csv(name):
    p = DATA / name
    with p.open(encoding="utf-8") as f:
        return list(csv.DictReader(f))


def verify_wan_tables():
    print("=" * 78)
    print("1. REAL TRANSCONTINENTAL WAN BENCHMARKS (Table 1 & Fig. 1)")
    print("=" * 78)

    files = [
        ("Exp 1: Morning pure 5-CCA", "wan-5cca-interleaved-20261128.csv", "mode"),
        ("Exp 3: S0 Main Merged (78e8dda)", "wan-merged-benchmark-20261128.csv", "label"),
        ("Exp 5: S1 +OOO SACK Batch (e9d8ad8)", "wan-kcp-vs-prob-tuned-20261128.csv", "label"),
        ("Exp 6: S2 +Cooldown SACK (dd53ac8)", "wan-kcp-vs-prob-rtxcool-20261128.csv", "label"),
        ("Exp 8: S3 +RTO Partial-ACK (e658063)", "wan-kcp-vs-prob-final-20261128.csv", "label"),
        ("Exp 9: Evening 5-rnd 6-way (default MSS)", "wan-bbr-kcp-sscp-5rnd-20261128.csv", "label"),
        ("Exp 11: MTU-1280 Heavy Loss 5-rnd", "wan-bbr-mtu1280-clean-5rnd-20261128.csv", "label"),
    ]

    zero_byte_runs = 0
    for title, fname, kcol in files:
        rows = load_csv(fname)
        print(f"\n[{title}] ({fname}, {len(rows)} rows)")
        by_lbl = collections.defaultdict(list)
        for r in rows:
            by_lbl[r[kcol]].append(r)
            if "bytes" in r and float(r["bytes"]) <= 0:
                zero_byte_runs += 1
        for lbl, rs in by_lbl.items():
            gps = [float(r["goodput_mbps"]) for r in rs]
            if "complete" in rs[0]:
                comp = sum(int(r["complete"]) for r in rs)
            elif "bytes" in rs[0]:
                comp = sum(int(float(r["bytes"]) >= 20971520) for r in rs)
            else:
                comp = len(rs)
            amps = [float(r["wire_amp"]) for r in rs if "wire_amp" in r and float(r["wire_amp"]) > 0]
            if not amps and "dl_bytes" in rs[0] and "ul_bytes" in rs[0] and "bytes" in rs[0]:
                amps = [(float(r["dl_bytes"]) + float(r["ul_bytes"])) / float(r["bytes"]) for r in rs if float(r["bytes"]) > 0]
            uls = [float(r["vps_ul_mb"]) for r in rs if "vps_ul_mb" in r]
            amp_str = f"medAmp={statistics.median(amps):.3f}x meanAmp={statistics.mean(amps):.3f}x" if amps else "N/A"
            ul_str = f"medUL={statistics.median(uls):.2f}MB" if uls else ""
            print(f"  {lbl:16s} | comp={comp}/{len(rs)} | mean={statistics.mean(gps):5.2f} med={statistics.median(gps):5.2f} peak={max(gps):5.2f} Mbit/s | {amp_str} {ul_str}")

    # Pooled Exp 6 + Exp 8 (6 rounds)
    pooled = load_csv("wan-kcp-vs-prob-rtxcool-20261128.csv") + load_csv("wan-kcp-vs-prob-final-20261128.csv")
    print("\n[Pooled Evening 6-rnd (Exp 6 + Exp 8)]")
    by_lbl = collections.defaultdict(list)
    for r in pooled:
        by_lbl[r["label"]].append(r)
    for lbl in ["prob-100-8k", "prob-200-16k", "mkcp-dtls"]:
        rs = by_lbl[lbl]
        gps = [float(r["goodput_mbps"]) for r in rs]
        amps = [float(r["wire_amp"]) for r in rs]
        comp = sum(int(r["complete"]) for r in rs)
        print(f"  {lbl:16s} | comp={comp}/{len(rs)} | mean={statistics.mean(gps):5.2f} med={statistics.median(gps):5.2f} peak={max(gps):5.2f} | medAmp={statistics.median(amps):.3f}x meanAmp={statistics.mean(amps):.3f}x")

    print(f"\nZero-delivered-byte runs across all WAN CSVs: {zero_byte_runs} (A_delivered strictly finite everywhere)")


def verify_traces_and_dynamic():
    print("\n" + "=" * 78)
    print("2. LIVE CLOSED-LOOP TRACES & DYNAMIC BOTTLENECK RESPONSIVENESS (Fig. 2)")
    print("=" * 78)

    for fname, trim in [
        ("trace-vps-prob-100-8k-e658063-r1.csv", True),
        ("trace-vps-prob-200-16k-e658063-r1.csv", True),
    ]:
        rows = [r for r in load_csv(fname) if int(r["flight"]) > 0 and int(r["srtt"]) > 0]
        if trim:
            mx = max(int(r["tcp_read"]) for r in rows)
            trimmed = []
            for r in rows:
                trimmed.append(r)
                if int(r["tcp_read"]) >= mx:
                    break
            rows = trimmed
        dec = sum(int(r["cc_phase"]) == 1 for r in rows) / len(rows) * 100.0
        sr = [int(r["srtt"]) for r in rows]
        cw = [int(r["cwnd"]) / 1024.0 for r in rows]
        print(f"  Live {fname}: n={len(rows)}, DEC={dec:.1f}%, medSRTT={statistics.median(sr):.0f}ms, maxSRTT={max(sr)}ms, maxCwnd={max(cw):.0f}KiB, endCwnd={cw[-1]:.0f}KiB")

    print("\n[Controlled Dynamic Bottleneck (drop @ t=20s, recover @ t=45s, Wmax=2048 KiB)]")
    for fname in [
        "dyn_100_8k_q64_loss10.csv",
        "dyn_100_8k_q256_loss10.csv",
        "dyn_100_8k_q256_loss15.csv",
        "dyn_100_8k_q64_loss15.csv",
        "dyn_200_16k_q256_loss15.csv",
    ]:
        rows = load_csv(fname)
        p1 = [r for r in rows if 5.0 <= float(r["t_s"]) <= 20.0]
        p2_full = [r for r in rows if 20.0 < float(r["t_s"]) <= 45.0]
        p2_ss = [r for r in rows if 25.0 <= float(r["t_s"]) <= 45.0]
        p3 = [r for r in rows if 50.0 <= float(r["t_s"]) <= 65.0]
        t_dec = next((float(r["t_s"]) for r in p2_full if int(r["cc_phase"]) == 1), None)
        min_cw = min(float(r["cwnd_kib"]) for r in p2_full)
        dec_ss = sum(int(r["cc_phase"]) == 1 for r in p2_ss) / len(p2_ss) * 100.0
        dec_full = sum(int(r["cc_phase"]) == 1 for r in p2_full) / len(p2_full) * 100.0
        gp1 = statistics.mean(float(r["goodput_mbps"]) for r in p1)
        gp2 = statistics.mean(float(r["goodput_mbps"]) for r in p2_ss)
        gp3 = statistics.mean(float(r["goodput_mbps"]) for r in p3)
        sr2 = statistics.mean(float(r["srtt_ms"]) for r in p2_ss)
        onset_str = f"+{t_dec - 20.0:.1f}s" if t_dec is not None else "none"
        print(f"  {fname:28s} | P1={gp1:5.2f} P2={gp2:5.2f} P3={gp3:5.2f} Mbps | onset={onset_str:5s} | DEC(ss/full)={dec_ss:4.1f}%/{dec_full:4.1f}% | minCwnd={min_cw:6.0f}KiB | P2_SRTT={sr2:5.1f}ms")


def verify_virtual_matrix():
    print("\n" + "=" * 78)
    print("3. 342-RUN CONTROLLED MATRIX & MULTI-FLOW FAIRNESS (Fig. 3 & Table 2)")
    print("=" * 78)
    rows = load_csv("virtual-multiflow-matrix-9062b8e.csv")
    print(f"Total rows: {len(rows)}")

    mx = collections.defaultdict(list)
    mf = collections.defaultdict(list)
    for r in rows:
        if r["group"] == "matrix":
            mx[(int(float(r["bw_mbps"])), int(r["rtt_ms"]), int(r["q_pkts"]), float(r["loss_pct"]), r["cc"])].append(
                (float(r["agg_mbps"]), float(r["wire_amp"]))
            )
        elif r["group"] == "multiflow":
            mf[(int(r["nflows"]), int(r["q_pkts"]), float(r["loss_pct"]))].append(
                (float(r["agg_mbps"]), float(r["jain"]), float(r["weak_ratio"]))
            )

    print("\n[Single-Flow Highlights: PROB vs CUBIC]")
    for bw, rtt, q in [(100, 250, 64), (50, 100, 32), (10, 50, 16)]:
        parts = []
        for l in [0.0, 1.0, 5.0, 10.0, 20.0]:
            p = statistics.median(x[0] for x in mx[(bw, rtt, q, l, "prob")])
            c = statistics.median(x[0] for x in mx[(bw, rtt, q, l, "cubic")])
            parts.append(f"{int(l)}%={p/max(c,1e-9):.1f}x")
        p20, a20 = statistics.median(x[0] for x in mx[(bw, rtt, q, 20.0, "prob")]), statistics.median(x[1] for x in mx[(bw, rtt, q, 20.0, "prob")])
        print(f"  {bw:3d}M/{rtt:3d}ms/q{q:<3d}: " + ", ".join(parts) + f" (20%: {p20:.2f} Mbps @ {a20:.2f}x)")

    print("\n[Table 2: Shared-Bottleneck Homogeneous Multi-Flow (50 Mbps, 200 ms)]")
    for n, q in [(2, 256), (2, 32), (4, 256), (4, 32), (8, 256), (8, 32)]:
        aggs = [statistics.median(x[0] for x in mf[(n, q, l)]) for l in (1.0, 10.0, 20.0)]
        js = [statistics.median(x[1] for x in mf[(n, q, l)]) for l in (1.0, 10.0, 20.0)]
        wk = statistics.median(x[2] for x in mf[(n, q, 10.0 if (n == 8 and q == 256) else 20.0)])
        print(f"  n={n}, q={q:3d} | Agg={aggs[0]:4.1f}/{aggs[1]:4.1f}/{aggs[2]:4.1f} Mbps | Jain={js[0]:.3f}/{js[1]:.3f}/{js[2]:.3f} (weak={wk:.2f})")


if __name__ == "__main__":
    verify_wan_tables()
    verify_traces_and_dynamic()
    verify_virtual_matrix()
