"""SSCP-SWEEP-v2 ns-3 cross-protocol runner with C1-C5 gate, sharding, and OOM guard."""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import shlex
import statistics as stats
import subprocess
import sys
import threading
import time
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Any

from analyze_plot import (
    compute_bode_from_series,
    compute_step_from_series,
    effective_bw_mbps,
    fnum,
    inum,
    write_summary_report,
)
from spec_loader import SPEC_PATH, expand_profile, load_spec, shard_cases


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def build_command(exe: Path, c: dict[str, Any], series_csv: Path) -> list[str]:
    cmd = [
        str(exe),
        f"--mode={c['mode']}",
        f"--flows={c['flows']}",
        f"--mbps={c['mbps']}",
        f"--rev-mbps={c['rev_mbps']}",
        f"--rtt={c['rtt']}",
        f"--qmode={c['qmode']}",
        f"--duration={c['duration_s']}",
        f"--steady={c['steady_s']}",
        f"--run={c['seed']}",
        f"--csv={series_csv}",
    ]
    if c["mode2"] != "none":
        cmd.append(f"--mode2={c['mode2']}")
    if c["rtt2"]:
        cmd.append(f"--rtt2={c['rtt2']}")
    if c["qmode"] == "policer":
        cmd.append(f"--policer-burst={c['policer_burst']}")
    else:
        cmd.append(f"--queue={c['queue_pkts']}")
    if c["loss_ppm"]:
        cmd.append(f"--loss={c['loss_ppm'] / 10000:g}")
    if c["ge_loss_ppm"]:
        cmd.append(f"--ge-loss={c['ge_loss_ppm'] / 10000:g}")
        cmd.append(f"--ge-burst-ms={c['ge_burst_ms']:g}")
    if c["rev_loss_ppm"]:
        cmd.append(f"--rev-loss={c['rev_loss_ppm'] / 10000:g}")
    if c["jitter_mode"] != "none" and c["jitter_ms"] > 0:
        cmd.append(f"--jitter-mode={c['jitter_mode']}")
        cmd.append(f"--jitter-ms={c['jitter_ms']:g}")
        cmd.append(f"--preserve-order={c['preserve_order']}")
    if c["sine_period_s"] > 0:
        cmd.append(f"--sine-period-s={c['sine_period_s']:g}")
        cmd.append(f"--sine-alpha={c['sine_alpha']:g}")
    if c.get("bw_schedule"):
        cmd.append(f"--bw-schedule={c['bw_schedule']}")
    if c["stagger_ms"] > 0:
        cmd.append(f"--stagger-ms={c['stagger_ms']}")
    return cmd


def parse_bench_output(
    c: dict[str, Any], stdout_text: str, series_csv: Path
) -> tuple[str, str, dict[str, Any]]:
    cfg: dict[str, str] = {}
    flows: dict[int, list[str]] = {}
    queue: list[str] | None = None
    for line in stdout_text.splitlines():
        if line.startswith("config,"):
            for part in line.split(",")[1:]:
                if "=" in part:
                    k, v = part.split("=", 1)
                    cfg[k] = v
        elif line.startswith("flow,"):
            p = line.split(",")
            if len(p) != 14:
                return ("INVALID", "malformed_flow_line", {})
            flows[int(p[1])] = p
        elif line.startswith("queue_ms,"):
            queue = line.split(",")

    n = c["flows"]
    if not queue or len(queue) < 6 or int(queue[4]) != c["duration_s"] * 1000000 or set(flows) != set(range(n)):
        return ("INVALID", "incomplete_simulation_or_flows", {})

    win_s = float(c["duration_s"] - c["steady_s"])
    if win_s <= 0.0:
        return ("INVALID", "invalid_steady_window", {})

    rates: list[float] = []
    mode_rates: dict[str, float] = defaultdict(float)
    rtt_rates: dict[str, float] = defaultdict(float)
    rx = tx_pkts = tx_bytes = qdrops = qdrop_bytes = rdrops = 0
    for i in range(n):
        p = flows[i]
        base, end, pkts, wbytes, qd, qdb, rd = map(int, p[5:12])
        if end < base:
            return ("INVALID", f"negative_delta_flow_{i}", {})
        rate = (end - base) * 8e-6 / win_s
        rates.append(rate)
        mode_rates[p[2]] += rate
        rtt_rates[p[3]] += rate
        rx += (end - base)
        tx_pkts += pkts
        tx_bytes += wbytes
        qdrops += qd
        qdrop_bytes += qdb
        rdrops += rd

    total = sum(rates)
    eff_cap = effective_bw_mbps(
        float(c["mbps"]), str(c.get("bw_schedule", "")),
        float(c["steady_s"]), float(c["duration_s"]),
    )
    metrics: dict[str, Any] = {
        "steady_mbps": round(total, 4),
        "util_pct": round(total * 100.0 / eff_cap, 3) if eff_cap > 0.0 else 0.0,
        "jain": round((total * total) / (n * sum(v * v for v in rates)), 5) if total > 0.0 else None,
        "min_max_ratio": round(min(rates) / max(rates), 5) if (total > 0.0 and max(rates) > 0.0) else None,
        "zero_flows": sum(1 for v in rates if v <= 1e-6),
        "wire_amp": round(tx_bytes / rx, 4) if rx > 0 else None,
        "offer_amp": round((tx_bytes + qdrop_bytes) / rx, 4) if rx > 0 else None,
        "qdrop_pct": round(100.0 * qdrops / (tx_pkts + qdrops), 4) if (tx_pkts + qdrops) > 0 else 0.0,
        "qdrops": qdrops,
        "rdrops": rdrops,
        "qdelay_p50_ms": round(float(queue[1]), 3),
        "qdelay_p95_ms": round(float(queue[2]), 3),
        "qdelay_p99_ms": round(float(queue[3]), 3),
        "mean_cov": round(stats.mean(float(flows[i][12]) for i in range(n)), 5),
        "max_stall_ms": round(max(float(flows[i][13]) for i in range(n)), 3),
    }

    if c["mode2"] != "none":
        a_r, b_r = mode_rates[c["mode"]], mode_rates[c["mode2"]]
        metrics["a_mbps"] = round(a_r, 4)
        metrics["b_mbps"] = round(b_r, 4)
        metrics["a_share_pct"] = round(100.0 * a_r / (a_r + b_r), 3) if (a_r + b_r) > 0 else None
        metrics["b_share_pct"] = round(100.0 * b_r / (a_r + b_r), 3) if (a_r + b_r) > 0 else None
    elif c["rtt2"]:
        a_r, b_r = rtt_rates[str(c["rtt"])], rtt_rates[str(c["rtt2"])]
        metrics["a_mbps"] = round(a_r, 4)
        metrics["b_mbps"] = round(b_r, 4)
        metrics["a_share_pct"] = round(100.0 * a_r / (a_r + b_r), 3) if (a_r + b_r) > 0 else None
        metrics["b_share_pct"] = round(100.0 * b_r / (a_r + b_r), 3) if (a_r + b_r) > 0 else None

    if c["sine_period_s"] > 0:
        bode = compute_bode_from_series(
            series_csv, float(c["mbps"]), float(c["sine_alpha"]),
            float(c["sine_period_s"]), float(c["steady_s"]), float(c["duration_s"]),
        )
        metrics.update(bode)
        if bode["bode_gain_lin"] is None:
            return ("INVALID", "bode_demod_failed", metrics)

    if c.get("bw_schedule") or c.get("matrix") == "M8":
        step = compute_step_from_series(
            series_csv, float(c["mbps"]), str(c.get("bw_schedule", "")),
            int(c.get("stagger_ms", 0)), float(c["duration_s"]),
        )
        metrics.update(step)

    return ("PASS", "", metrics)


def verify_calibration(rows: list[dict[str, Any]]) -> list[tuple[str, bool, str]]:
    """Enforce SSCP-SWEEP-v1 Section 3 Step-0 Physical Calibration Gate (C1-C5)."""
    by_key = {(r.get("matrix"), r.get("mode"), inum(r, "loss_ppm")): r for r in rows}
    checks: list[tuple[str, bool, str]] = []

    def get_r(mat: str, mode: str, loss_ppm: int = 0) -> dict[str, Any] | None:
        return by_key.get((mat, mode, loss_ppm))

    for mode in ("sscp-prob", "sscp-cubic", "tcp-bbr", "tcp-cubic"):
        r = get_r("C1", mode, 0)
        mbps = fnum(r, "steady_mbps") if r and r.get("status") == "PASS" else None
        ok = mbps is not None and mbps >= 80.0
        checks.append((f"C1_uncapped_{mode}", ok, f"{mbps:.2f} Mbps >= 80" if mbps is not None else "missing/failed"))

    r_c2_cubic = get_r("C2", "tcp-cubic", 0)
    c2_cubic_qd = fnum(r_c2_cubic, "qdelay_p95_ms") if r_c2_cubic and r_c2_cubic.get("status") == "PASS" else None
    c2_cubic_r = fnum(r_c2_cubic, "steady_mbps") if r_c2_cubic and r_c2_cubic.get("status") == "PASS" else None
    checks.append((
        "C2_bloat_tcp-cubic",
        (c2_cubic_r is not None and c2_cubic_r >= 42.0 and c2_cubic_qd is not None and c2_cubic_qd >= 250.0),
        f"{c2_cubic_r:.2f}M, q95={c2_cubic_qd:.1f}ms" if (c2_cubic_r is not None and c2_cubic_qd is not None) else "missing/failed",
    ))
    for mode in ("tcp-bbr", "sscp-prob"):
        r = get_r("C2", mode, 0)
        mv = fnum(r, "steady_mbps") if r and r.get("status") == "PASS" else None
        qv = fnum(r, "qdelay_p95_ms") if r and r.get("status") == "PASS" else None
        checks.append((
            f"C2_lowq_{mode}",
            (mv is not None and mv >= 40.0 and qv is not None and qv <= 60.0),
            f"{mv:.2f}M, q95={qv:.1f}ms" if (mv is not None and qv is not None) else "missing/failed",
        ))

    r_bbr2, r_cub2 = get_r("C3", "tcp-bbr", 20000), get_r("C3", "tcp-cubic", 20000)
    bbr2 = fnum(r_bbr2, "steady_mbps") if r_bbr2 and r_bbr2.get("status") == "PASS" else None
    cub2 = fnum(r_cub2, "steady_mbps") if r_cub2 and r_cub2.get("status") == "PASS" else None
    checks.append((
        "C3_loss2pct_sep",
        (bbr2 is not None and cub2 is not None and bbr2 >= 20.0 and bbr2 > 3.0 * cub2),
        f"bbr={bbr2:.2f}M vs cubic={cub2:.2f}M" if (bbr2 is not None and cub2 is not None) else "missing/failed",
    ))

    r_prob14, r_bbr14, r_cub14, r_reno14 = (
        get_r("C3", "sscp-prob", 140000), get_r("C3", "tcp-bbr", 140000),
        get_r("C3", "tcp-cubic", 140000), get_r("C3", "tcp-reno", 140000),
    )
    p14 = fnum(r_prob14, "steady_mbps") if r_prob14 and r_prob14.get("status") == "PASS" else None
    b14 = fnum(r_bbr14, "steady_mbps") if r_bbr14 and r_bbr14.get("status") == "PASS" else None
    c14 = fnum(r_cub14, "steady_mbps") if r_cub14 and r_cub14.get("status") == "PASS" else None
    rn14 = fnum(r_reno14, "steady_mbps") if r_reno14 and r_reno14.get("status") == "PASS" else None
    checks.append((
        "C3_loss14pct_sep",
        (p14 is not None and b14 is not None and c14 is not None and rn14 is not None
         and p14 >= 30.0 and b14 >= 2.0 and c14 < 5.0 and rn14 < 5.0),
        f"prob={p14}M bbr={b14}M cubic={c14}M reno={rn14}M",
    ))

    r_c5 = get_r("C5", "tcp-cubic", 0)
    c5_qd = fnum(r_c5, "qdelay_p95_ms") if r_c5 and r_c5.get("status") == "PASS" else None
    c5_qdrops = inum(r_c5, "qdrops", 0) if r_c5 else 0
    checks.append((
        "C5_fqcodel_aqm",
        (c5_qd is not None and c2_cubic_qd is not None and c5_qd < 0.25 * c2_cubic_qd and c5_qdrops > 0),
        f"fqcodel q95={c5_qd}ms vs droptail {c2_cubic_qd}ms, qdrops={c5_qdrops}",
    ))
    return checks


def write_outputs(out_dir: Path, rows: list[dict[str, Any]], *, title: str,
                  baseline_rows: list[dict[str, Any]] | None = None,
                  baseline_label: str = "baseline",
                  cal_checks: list[tuple[str, bool, str]] | None = None,
                  with_plots: bool = True) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "results.jsonl").write_text(
        "".join(json.dumps(r, sort_keys=True) + "\n" for r in rows), encoding="utf-8"
    )
    keys = list(dict.fromkeys(k for r in rows for k in r))
    with (out_dir / "summary.csv").open("w", newline="", encoding="utf-8") as fp:
        w = csv.DictWriter(fp, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)
    write_summary_report(
        out_dir, rows, title=title, baseline_rows=baseline_rows,
        baseline_label=baseline_label, calibration_checks=cal_checks,
        plot_dir=(out_dir / "plots") if with_plots else None,
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Run SSCP-SWEEP-v2 ns-3 benchmark suite.")
    ap.add_argument("executable", nargs="?", type=Path, help="Path to sscp_ns3_bench binary")
    ap.add_argument("--merge", type=Path, help="Merge shard-* directories under this path")
    ap.add_argument("--spec", type=Path, default=SPEC_PATH)
    ap.add_argument("--profile", default="ns3_quick")
    ap.add_argument("--out", type=Path, default=Path("results/ns3"))
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--shard-index", type=int, default=0)
    ap.add_argument("--shard-count", type=int, default=1)
    ap.add_argument("--baseline", type=Path)
    ap.add_argument("--baseline-label", default="baseline")
    ap.add_argument("--check-calibration", action="store_true")
    ap.add_argument("--no-kcp", action="store_true")
    ap.add_argument("--no-plot", action="store_true")
    ap.add_argument("--list", action="store_true")
    args = ap.parse_args()

    if args.merge:
        root = args.merge
        rows: list[dict[str, Any]] = []
        expected = 0
        for d in sorted(root.glob("shard-*")):
            p = d / "plan.json"
            if p.exists():
                expected = max(expected, int(json.loads(p.read_text(encoding="utf-8")).get("total_cases", 0)))
            jl = d / "results.jsonl"
            if jl.exists():
                rows.extend(json.loads(line) for line in jl.read_text(encoding="utf-8").splitlines() if line.strip())
        if not rows:
            print("ERROR: No shard results found to merge", file=sys.stderr)
            return 1
        base_rows = None
        if args.baseline and args.baseline.exists():
            if args.baseline.suffix == ".jsonl":
                base_rows = [json.loads(l) for l in args.baseline.read_text(encoding="utf-8").splitlines() if l.strip()]
            else:
                with args.baseline.open(encoding="utf-8", newline="") as fp:
                    base_rows = list(csv.DictReader(fp))
        cal_checks = verify_calibration(rows) if args.check_calibration else None
        write_outputs(root, rows, title=f"SSCP-SWEEP-v2 ns-3 ({args.profile})",
                      baseline_rows=base_rows, baseline_label=args.baseline_label,
                      cal_checks=cal_checks, with_plots=not args.no_plot)
        ok_cases = all(r.get("status") in ("PASS", "SKIP") for r in rows)
        ok_count = (expected == 0 or len(rows) == expected)
        ok_cal = all(ok for _, ok, _ in (cal_checks or []))
        print(f"Merged {len(rows)}/{expected or len(rows)} ns-3 cases (ok_cases={ok_cases}, ok_cal={ok_cal})")
        return 0 if (ok_cases and ok_count and ok_cal) else 1

    spec = load_spec(args.spec)
    all_cases = expand_profile(spec, args.profile, backend="ns3", has_kcp=not args.no_kcp)
    cases = shard_cases(all_cases, args.shard_index, args.shard_count)
    print(f"ns-3 profile={args.profile}: total={len(all_cases)}, shard={args.shard_index}/{args.shard_count} ({len(cases)} cases)", flush=True)
    if args.list:
        return 0
    if not args.executable:
        ap.error("executable is required unless --list or --merge is used")

    exe = args.executable.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    bin_sha = file_sha256(exe)
    wall_timeout = int(spec["defaults"].get("ns3_wall_timeout_s", 7200))

    (out / "plan.json").write_text(json.dumps({
        "spec_version": spec["spec_version"],
        "profile": args.profile,
        "total_cases": len(all_cases),
        "shard_index": args.shard_index,
        "shard_count": args.shard_count,
        "shard_cases": len(cases),
        "binary_sha256": bin_sha,
    }, indent=2) + "\n", encoding="utf-8")

    heavy_lock = threading.Semaphore(1)

    def run_one(c: dict[str, Any]) -> dict[str, Any]:
        cdir = out / "runs" / c["id"]
        cdir.mkdir(parents=True, exist_ok=True)
        cache_file = cdir / "result.json"
        if cache_file.exists():
            try:
                cached = json.loads(cache_file.read_text(encoding="utf-8"))
                if cached.get("binary_sha256") == bin_sha and cached.get("status") == "PASS":
                    print(f"CACHE PASS {c['matrix']} {c['scenario']} {c['mode']} {cached.get('steady_mbps')}M", flush=True)
                    return cached
            except Exception:
                pass

        series_csv = cdir / "series.csv"
        cmd = build_command(exe, c, series_csv)
        repro = ("& " + subprocess.list2cmdline(cmd)) if os.name == "nt" else shlex.join(cmd)
        row: dict[str, Any] = dict(c, binary_sha256=bin_sha, repro_command=repro)

        def _exec() -> tuple[int | str, str, float]:
            t0 = time.perf_counter()
            try:
                proc = subprocess.run(
                    cmd, cwd=cdir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                    text=True, encoding="utf-8", errors="replace", timeout=wall_timeout,
                )
                return proc.returncode, proc.stdout, round(time.perf_counter() - t0, 3)
            except subprocess.TimeoutExpired as exc:
                out_txt = exc.stdout if isinstance(exc.stdout, str) else ""
                return "wall_timeout", out_txt, round(time.perf_counter() - t0, 3)

        if c["flows"] >= 64:
            with heavy_lock:
                rc, stdout_txt, wall_s = _exec()
        else:
            rc, stdout_txt, wall_s = _exec()

        row["exit_code"] = rc
        row["wall_s"] = wall_s
        (cdir / "bench.log").write_text(stdout_txt, encoding="utf-8")

        if rc == "wall_timeout":
            row["status"] = "TIMEOUT"
            row["failure_reason"] = "wall_timeout"
        elif rc != 0:
            row["status"] = "FAIL"
            row["failure_reason"] = f"exit_code={rc}"
        else:
            st, reason, metrics = parse_bench_output(c, stdout_txt, series_csv)
            row.update(metrics)
            row["status"] = st
            row["failure_reason"] = reason

        if row["status"] != "PASS":
            (cdir / "failure.log").write_text(stdout_txt + f"\nRepro: {repro}\n", encoding="utf-8")
        else:
            (cdir / "failure.log").unlink(missing_ok=True)
            # Keep series.csv only for M7 Bode to keep CI artifacts lean.
            if c["sine_period_s"] <= 0 and series_csv.exists():
                series_csv.unlink(missing_ok=True)

        cache_file.write_text(json.dumps(row, indent=2) + "\n", encoding="utf-8")
        print(
            f"{row['status']} {c['matrix']} {c['scenario']} {c['mode']} "
            f"F={c['flows']} {row.get('steady_mbps', '-')}M ({row.get('util_pct', '-')}%) "
            f"q95={row.get('qdelay_p95_ms', '-')}ms wall={wall_s}s",
            flush=True,
        )
        return row

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        rows = list(pool.map(run_one, cases))

    cal_checks = verify_calibration(rows) if args.check_calibration else None
    write_outputs(out, rows, title=f"SSCP-SWEEP-v2 ns-3 ({args.profile})",
                  cal_checks=cal_checks, with_plots=(args.shard_count == 1 and not args.no_plot))

    ok_cases = all(r.get("status") in ("PASS", "SKIP") for r in rows)
    ok_cal = all(ok for _, ok, _ in (cal_checks or []))
    return 0 if (ok_cases and ok_cal) else 1


if __name__ == "__main__":
    raise SystemExit(main())
