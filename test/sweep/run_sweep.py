#!/usr/bin/env python3
"""Unified SSCP-SWEEP-v2 runner (virtual + ns-3), shard merger, and CI archive helper."""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import shlex
import shutil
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
from spec_loader import CC_NAME_MAP, SPEC_PATH, SSCP_MODE_TO_CC, expand_profile, load_spec, shard_cases

CC_CHOICES = {
    "0": [0], "1": [1], "2": [2],
    "prob": [0], "aimd": [1], "cubic": [2],
    "both": [1, 2], "all": [0, 1, 2],
}
CC_ID_TO_MODE = {0: "sscp-prob", 1: "sscp-aimd", 2: "sscp-cubic"}


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def load_rows(path: Path) -> list[dict[str, Any]]:
    if path.suffix == ".jsonl":
        return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]
    with path.open(encoding="utf-8", newline="") as fp:
        return list(csv.DictReader(fp))


def build_virtual_cmd(exe: Path, c: dict[str, Any], series_csv: Path, sim_timeout_ms: int) -> list[str]:
    cc_id = SSCP_MODE_TO_CC[c["mode"]]
    cmd = [
        str(exe),
        "--flows", str(c["flows"]), "--mbps", str(c["mbps"]),
        "--delay-ms", str(c["delay_ms"]), "--loss-ppm", str(c["loss_ppm"]),
        "--seed", str(c["seed"]), "--timeout-ms", str(sim_timeout_ms),
        "--queue-packets", str(c["queue_pkts"]), "--cc", str(cc_id),
        "--seconds", str(c["duration_s"]),
    ]
    if c["steady_s"]:
        cmd += ["--steady-s", str(c["steady_s"])]
    if c["policer_burst"]:
        cmd += ["--policer-burst", str(c["policer_burst"])]
    if c["jitter_mode"] != "none" and c["jitter_ms"] > 0:
        cmd += ["--jitter-mode", str(c["jitter_mode"]), "--jitter-ms", str(int(round(c["jitter_ms"]))),
                "--preserve-order", str(c["preserve_order"])]
    if c["ge_loss_ppm"]:
        cmd += ["--ge-loss-ppm", str(c["ge_loss_ppm"]), "--ge-burst-ms", str(int(round(c["ge_burst_ms"])))]
    if c["rev_mbps"] != c["mbps"]:
        cmd += ["--rev-mbps", str(c["rev_mbps"])]
    if c["rev_loss_ppm"] != c["loss_ppm"]:
        cmd += ["--rev-loss-ppm", str(c["rev_loss_ppm"])]
    if c["sine_period_s"] > 0:
        cmd += ["--sine-period-ms", str(int(round(c["sine_period_s"] * 1000))),
                "--sine-alpha-pct", str(int(round(c["sine_alpha"] * 100))),
                "--series-csv", str(series_csv)]
    elif c.get("bw_schedule"):
        cmd += ["--bw-schedule", str(c["bw_schedule"]), "--series-csv", str(series_csv)]
    return cmd


def build_ns3_cmd(exe: Path, c: dict[str, Any], series_csv: Path) -> list[str]:
    cmd = [
        str(exe), f"--mode={c['mode']}", f"--flows={c['flows']}",
        f"--mbps={c['mbps']}", f"--rev-mbps={c['rev_mbps']}", f"--rtt={c['rtt']}",
        f"--qmode={c['qmode']}", f"--duration={c['duration_s']}",
        f"--steady={c['steady_s']}", f"--run={c['seed']}", f"--csv={series_csv}",
    ]
    if c["mode2"] != "none":
        cmd.append(f"--mode2={c['mode2']}")
    if c["rtt2"]:
        cmd.append(f"--rtt2={c['rtt2']}")
    cmd.append(f"--policer-burst={c['policer_burst']}" if c["qmode"] == "policer" else f"--queue={c['queue_pkts']}")
    if c["loss_ppm"]:
        cmd.append(f"--loss={c['loss_ppm'] / 10000:g}")
    if c["ge_loss_ppm"]:
        cmd += [f"--ge-loss={c['ge_loss_ppm'] / 10000:g}", f"--ge-burst-ms={c['ge_burst_ms']:g}"]
    if c["rev_loss_ppm"]:
        cmd.append(f"--rev-loss={c['rev_loss_ppm'] / 10000:g}")
    if c["jitter_mode"] != "none" and c["jitter_ms"] > 0:
        cmd += [f"--jitter-mode={c['jitter_mode']}", f"--jitter-ms={c['jitter_ms']:g}",
                f"--preserve-order={c['preserve_order']}"]
    if c["sine_period_s"] > 0:
        cmd += [f"--sine-period-s={c['sine_period_s']:g}", f"--sine-alpha={c['sine_alpha']:g}"]
    if c.get("bw_schedule"):
        cmd.append(f"--bw-schedule={c['bw_schedule']}")
    if c["stagger_ms"] > 0:
        cmd.append(f"--stagger-ms={c['stagger_ms']}")
    return cmd


def parse_virtual_output(c: dict[str, Any], rc: int | str, summary_path: Path, series_csv: Path) -> tuple[str, str, dict[str, Any]]:
    if rc == "wall_timeout":
        return ("TIMEOUT", "wall_timeout", {})
    if not summary_path.exists():
        return ("FAIL" if rc != 0 else "INVALID", f"exit_code={rc}" if rc != 0 else "missing_summary", {})
    try:
        data = json.loads(summary_path.read_text(encoding="utf-8"))
        if not isinstance(data, dict):
            return ("INVALID", "invalid_summary", {})
    except (ValueError, TypeError):
        return ("INVALID", "invalid_summary", {})

    failures = [f for f in ("success", "checksum_ok", "sequence_ok", "cleanup_ok") if data.get(f) is not True]
    if rc != 0:
        failures.append(f"exit_code={rc}")
    status = "PASS" if not failures else "FAIL"

    eff_cap = effective_bw_mbps(float(c["mbps"]), str(c.get("bw_schedule", "")),
                                float(c["steady_s"]), float(c["duration_s"]))
    steady_mbps = round(float(data.get("steady_goodput_mbps", 0.0)), 4)
    metrics: dict[str, Any] = {
        "cc": SSCP_MODE_TO_CC[c["mode"]],
        "cc_name": CC_NAME_MAP[SSCP_MODE_TO_CC[c["mode"]]],
        "steady_mbps": steady_mbps,
        "goodput_mbps": round(steady_mbps, 2),
        "util_pct": round(steady_mbps * 100.0 / eff_cap, 3) if eff_cap > 0.0 else 0.0,
        "jain": data.get("steady_jain_index") if c["steady_s"] else data.get("jain_index"),
        "zero_flows": data.get("steady_zero_delivery_flows", 0) if c["steady_s"] else data.get("zero_delivery_flows", 0),
        "wire_amp": data.get("wire_amplification"),
        "offer_amp": data.get("offer_amp"),
        "qdelay_p50_ms": data.get("qdelay_p50_ms"),
        "qdelay_p95_ms": data.get("qdelay_p95_ms"),
        "qdelay_p99_ms": data.get("qdelay_p99_ms"),
        "timeouts": data.get("timeouts", 0),
        "retrans_packets": data.get("retrans_packets", 0),
        "srtt_avg_ms": data.get("srtt_avg_ms"),
        "srtt_max_ms": data.get("srtt_max_ms"),
    }
    if status == "PASS" and c["sine_period_s"] > 0:
        bode = compute_bode_from_series(series_csv, float(c["mbps"]), float(c["sine_alpha"]),
                                        float(c["sine_period_s"]), float(c["steady_s"]), float(c["duration_s"]))
        metrics.update(bode)
        if bode["bode_gain_lin"] is None:
            return ("INVALID", "bode_demod_failed", metrics)
    if status == "PASS" and c.get("bw_schedule"):
        metrics.update(compute_step_from_series(series_csv, float(c["mbps"]), str(c["bw_schedule"]), 0, float(c["duration_s"])))
    return (status, ", ".join(failures), metrics)


def parse_ns3_output(c: dict[str, Any], stdout_text: str, series_csv: Path) -> tuple[str, str, dict[str, Any]]:
    flows: dict[int, list[str]] = {}
    queue: list[str] | None = None
    for line in stdout_text.splitlines():
        if line.startswith("flow,"):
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
        rx += end - base
        tx_pkts += pkts
        tx_bytes += wbytes
        qdrops += qd
        qdrop_bytes += qdb
        rdrops += rd

    total = sum(rates)
    eff_cap = effective_bw_mbps(float(c["mbps"]), str(c.get("bw_schedule", "")),
                                float(c["steady_s"]), float(c["duration_s"]))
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
    if c["mode2"] != "none" or c["rtt2"]:
        a_r, b_r = (mode_rates[c["mode"]], mode_rates[c["mode2"]]) if c["mode2"] != "none" else (rtt_rates[str(c["rtt"])], rtt_rates[str(c["rtt2"])])
        metrics.update(a_mbps=round(a_r, 4), b_mbps=round(b_r, 4),
                       a_share_pct=round(100.0 * a_r / (a_r + b_r), 3) if (a_r + b_r) > 0 else None,
                       b_share_pct=round(100.0 * b_r / (a_r + b_r), 3) if (a_r + b_r) > 0 else None)
    if c["sine_period_s"] > 0:
        bode = compute_bode_from_series(series_csv, float(c["mbps"]), float(c["sine_alpha"]),
                                        float(c["sine_period_s"]), float(c["steady_s"]), float(c["duration_s"]))
        metrics.update(bode)
        if bode["bode_gain_lin"] is None:
            return ("INVALID", "bode_demod_failed", metrics)
    if c.get("bw_schedule") or c.get("matrix") == "M8":
        metrics.update(compute_step_from_series(series_csv, float(c["mbps"]), str(c.get("bw_schedule", "")),
                                                int(c.get("stagger_ms", 0)), float(c["duration_s"])))
    return ("PASS", "", metrics)


def verify_calibration(rows: list[dict[str, Any]]) -> list[tuple[str, bool, str]]:
    """Enforce SSCP-SWEEP-v2 Step-0 Physical Calibration Gate (C1-C5)."""
    by_key = {(r.get("matrix"), r.get("mode"), inum(r, "loss_ppm")): r for r in rows}
    checks: list[tuple[str, bool, str]] = []

    def val(mat: str, mode: str, loss_ppm: int, field: str) -> float | None:
        r = by_key.get((mat, mode, loss_ppm))
        return fnum(r, field) if r and r.get("status") == "PASS" else None

    for mode in ("sscp-prob", "sscp-cubic", "tcp-bbr", "tcp-cubic"):
        mbps = val("C1", mode, 0, "steady_mbps")
        checks.append((f"C1_uncapped_{mode}", mbps is not None and mbps >= 80.0,
                       f"{mbps:.2f} Mbps >= 80" if mbps is not None else "missing/failed"))

    c2_r, c2_qd = val("C2", "tcp-cubic", 0, "steady_mbps"), val("C2", "tcp-cubic", 0, "qdelay_p95_ms")
    checks.append(("C2_bloat_tcp-cubic",
                   c2_r is not None and c2_r >= 42.0 and c2_qd is not None and c2_qd >= 250.0,
                   f"{c2_r:.2f}M, q95={c2_qd:.1f}ms" if (c2_r is not None and c2_qd is not None) else "missing/failed"))
    for mode in ("tcp-bbr", "sscp-prob"):
        mv, qv = val("C2", mode, 0, "steady_mbps"), val("C2", mode, 0, "qdelay_p95_ms")
        checks.append((f"C2_lowq_{mode}",
                       mv is not None and mv >= 40.0 and qv is not None and qv <= 60.0,
                       f"{mv:.2f}M, q95={qv:.1f}ms" if (mv is not None and qv is not None) else "missing/failed"))

    bbr2, cub2 = val("C3", "tcp-bbr", 20000, "steady_mbps"), val("C3", "tcp-cubic", 20000, "steady_mbps")
    checks.append(("C3_loss2pct_sep",
                   bbr2 is not None and cub2 is not None and bbr2 >= 20.0 and bbr2 > 3.0 * cub2,
                   f"bbr={bbr2:.2f}M vs cubic={cub2:.2f}M" if (bbr2 is not None and cub2 is not None) else "missing/failed"))

    p14 = val("C3", "sscp-prob", 140000, "steady_mbps")
    b14 = val("C3", "tcp-bbr", 140000, "steady_mbps")
    c14 = val("C3", "tcp-cubic", 140000, "steady_mbps")
    rn14 = val("C3", "tcp-reno", 140000, "steady_mbps")
    checks.append(("C3_loss14pct_sep",
                   None not in (p14, b14, c14, rn14) and p14 >= 30.0 and b14 >= 2.0 and c14 < 5.0 and rn14 < 5.0,
                   f"prob={p14}M bbr={b14}M cubic={c14}M reno={rn14}M"))

    r_c5 = by_key.get(("C5", "tcp-cubic", 0))
    c5_qd = val("C5", "tcp-cubic", 0, "qdelay_p95_ms")
    c5_qdrops = inum(r_c5, "qdrops", 0) if r_c5 else 0
    checks.append(("C5_fqcodel_aqm",
                   c5_qd is not None and c2_qd is not None and c5_qd < 0.25 * c2_qd and c5_qdrops > 0,
                   f"fqcodel q95={c5_qd}ms vs droptail {c2_qd}ms, qdrops={c5_qdrops}"))
    return checks


def write_outputs(
    out_dir: Path,
    rows: list[dict[str, Any]],
    *,
    backend: str,
    title: str,
    expected: int | None = None,
    baseline_rows: list[dict[str, Any]] | None = None,
    baseline_label: str = "baseline",
    cal_checks: list[tuple[str, bool, str]] | None = None,
    with_plots: bool = True,
) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "results.jsonl").write_text("".join(json.dumps(r, sort_keys=True) + "\n" for r in rows), encoding="utf-8")
    keys = list(dict.fromkeys(k for r in rows for k in r))
    csv_name = "sweep.csv" if backend == "virtual" else "summary.csv"
    with (out_dir / csv_name).open("w", newline="", encoding="utf-8") as fp:
        w = csv.DictWriter(fp, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)
    write_summary_report(
        out_dir, rows, title=title, expected=expected, baseline_rows=baseline_rows,
        baseline_label=baseline_label, calibration_checks=cal_checks,
        plot_dir=(out_dir / "plots") if with_plots else None,
    )


def cmd_fetch_baseline(kind: str, meta_out: Path, out_dir: Path, cc_input: str, profile_input: str) -> int:
    patterns = {
        "wan": "wan/results.json",
        "quick": "quick/sweep.csv",
        "sweep": "sweep/sweep.csv",
        "ns3": "ns3/results.jsonl",
    }
    rel_glob = patterns[kind]
    out_dir.mkdir(parents=True, exist_ok=True)
    meta_out.parent.mkdir(parents=True, exist_ok=True)
    parent_sha = os.environ.get("PARENT_SHA", "")
    if not parent_sha:
        p = subprocess.run(["git", "rev-parse", "HEAD^"], capture_output=True, text=True)
        parent_sha = p.stdout.strip() if p.returncode == 0 else ""
    cur_run_id = os.environ.get("GITHUB_RUN_ID", "0")
    parent_short = parent_sha[:7] or "none"

    runs: list[tuple[str, str]] = []
    res = subprocess.run(
        ["gh", "run", "list", "--workflow", "ci.yml", "--branch", "main",
         "--status", "completed", "--limit", "25", "--json", "databaseId,headSha,conclusion"],
        capture_output=True, text=True,
    )
    if res.returncode == 0 and res.stdout.strip():
        for item in json.loads(res.stdout):
            if str(item.get("databaseId")) != str(cur_run_id) and item.get("conclusion") in ("success", "failure"):
                runs.append((str(item["databaseId"]), str(item.get("headSha", ""))))

    match_kind, match_sha, match_label, cand_path = "none", "", "", ""

    def try_run(prev_id: str, prev_full: str, mkind: str) -> bool:
        nonlocal match_kind, match_sha, match_label, cand_path
        for child in out_dir.iterdir():
            if child.is_dir():
                shutil.rmtree(child)
            else:
                child.unlink()
        dl = subprocess.run(["gh", "run", "download", prev_id, "-p", "sscp-version*", "-D", str(out_dir)],
                            capture_output=True, text=True)
        if dl.returncode != 0:
            return False
        cands = sorted(out_dir.rglob(rel_glob))
        if not cands:
            return False
        mfs = sorted(out_dir.rglob("manifest.json"))
        if mfs and kind in ("wan", "quick", "sweep"):
            try:
                m = json.loads(mfs[0].read_text(encoding="utf-8"))
                if m.get("cc", "all") != cc_input:
                    return False
                if kind == "sweep" and m.get("profile", "scenarios") != profile_input:
                    return False
            except Exception:
                pass
        match_kind, match_sha, cand_path = mkind, prev_full, str(cands[0])
        prev_short = prev_full[:7]
        match_label = (f"parent-{prev_short}(run-{prev_id})" if mkind == "parent"
                       else f"fallback-{prev_short}(parent-{parent_short}-unavailable,run-{prev_id})")
        return True

    if parent_sha:
        for rid, sha in runs:
            if sha == parent_sha and try_run(rid, sha, "parent"):
                break
    if match_kind == "none":
        for rid, sha in runs:
            if try_run(rid, sha, "fallback"):
                break

    meta_out.write_text(json.dumps({
        "parent_sha": parent_sha,
        "baseline_sha": match_sha,
        "baseline_match": match_kind,
        "baseline_label": match_label,
    }, indent=2) + "\n", encoding="utf-8")

    gh_env = os.environ.get("GITHUB_ENV")
    if cand_path and gh_env:
        with open(gh_env, "a", encoding="utf-8") as fp:
            fp.write(f"BASELINE_ARGS=--baseline {cand_path} --baseline-label {match_label}\n")
    print(f"[baseline:{kind}] match={match_kind} label={match_label or 'none'} path={cand_path or '-'}")
    return 0


def cmd_ci_manifest(root: Path) -> int:
    jobs = {
        "verify": os.environ.get("RES_VERIFY", "skipped"),
        "coverage": os.environ.get("RES_COVERAGE", "skipped"),
        "wan-baseline": os.environ.get("RES_WAN", "skipped"),
        "quick-sweep": os.environ.get("RES_QUICK", "skipped"),
        "sweep": os.environ.get("RES_SWEEP", "skipped"),
        "scale-stress": os.environ.get("RES_SCALE", "skipped"),
        "netns-arena": os.environ.get("RES_ARENA", "skipped"),
        "ns3-sdk": os.environ.get("RES_NS3_SDK", "skipped"),
        "ns3-sweep": os.environ.get("RES_NS3_SWEEP", "skipped"),
    }
    if jobs["sweep"] != "skipped":
        jobs["sweep-merge"] = "success" if os.environ.get("MERGE_RC", "0") == "0" else "failure"
    if jobs["ns3-sweep"] != "skipped":
        jobs["ns3-merge"] = "success" if os.environ.get("NS3_MERGE_RC", "0") == "0" else "failure"

    req_map = {
        "verify": ["verify/status.json"],
        "coverage": ["coverage/summary.json", "coverage/lines.txt"],
        "wan-baseline": ["wan/results.json", "wan/results.csv", "wan/report.md"],
        "quick-sweep": ["quick/sweep.csv", "quick/report.md"],
        "sweep": ["sweep/sweep.csv", "sweep/report.md"],
        "netns-arena": ["arena/results.json", "arena/report.md"],
        "ns3-sdk": ["ns3-cal/results.jsonl", "ns3-cal/report.md"],
        "ns3-sweep": ["ns3/results.jsonl", "ns3/summary.csv", "ns3/report.md"],
    }
    missing = [rel for j, rels in req_map.items() if jobs[j] != "skipped" for rel in rels if not (root / rel).exists()]
    if jobs["scale-stress"] != "skipped":
        if not list((root / "transfers" / "stress").glob("*.json")):
            missing.append("transfers/stress/*.json")
        if not list((root / "transfers" / "transfers").glob("*/report.md")):
            missing.append("transfers/transfers/*/report.md")
    jobs["archive-integrity"] = "success" if not missing else "failure"

    baselines = {mod: json.loads((root / mod / "baseline_meta.json").read_text(encoding="utf-8"))
                 for mod in ("wan", "quick", "sweep", "ns3") if (root / mod / "baseline_meta.json").exists()}
    metrics: dict[str, Any] = {}
    if (root / "verify" / "status.json").exists():
        metrics["verify"] = json.loads((root / "verify" / "status.json").read_text(encoding="utf-8"))
    if (root / "coverage" / "summary.json").exists():
        cov = json.loads((root / "coverage" / "summary.json").read_text(encoding="utf-8"))
        metrics["coverage"] = {k: cov.get(k) for k in ("line_percent", "function_percent", "branch_percent", "line_covered", "line_total")}
    for name in ("quick", "sweep"):
        sp = root / name / "sweep.csv"
        if sp.exists():
            rows = load_rows(sp)
            c = {"PASS": 0, "FAIL": 0, "TIMEOUT": 0, "INVALID": 0}
            for r in rows:
                st = r.get("status") or ("PASS" if str(r.get("success", "")).lower() == "true" else "FAIL")
                c[st] = c.get(st, 0) + 1
            metrics[name] = {"passed": c["PASS"], "total": len(rows), "counts": c}
    if (root / "wan" / "results.json").exists():
        wd = json.loads((root / "wan" / "results.json").read_text(encoding="utf-8"))
        res_m = wd.get("results", {})
        if isinstance(res_m, dict):
            metrics["wan"] = {"scenarios": len(res_m), "ccs": wd.get("ccs", []),
                              "total_runs": sum(len(v) for v in res_m.values() if isinstance(v, dict)),
                              "failed_tasks": len(wd.get("failed", []))}
    if (root / "arena" / "results.json").exists():
        cases = json.loads((root / "arena" / "results.json").read_text(encoding="utf-8")).get("results", [])
        metrics["arena"] = {"total": len(cases), **{s.lower(): sum(1 for c in cases if c.get("status") == s)
                                                    for s in ("PASS", "SKIP", "FAIL", "TIMEOUT", "INVALID")}}

    manifest = {
        "spec_version": "SSCP-SWEEP-v2",
        "commit": os.environ.get("GITHUB_SHA", ""),
        "short_sha": os.environ.get("SHORT_SHA", ""),
        "parent_sha": os.environ.get("PARENT_SHA", ""),
        "ref": os.environ.get("GITHUB_REF", ""),
        "event": os.environ.get("GITHUB_EVENT_NAME", ""),
        "run_id": os.environ.get("GITHUB_RUN_ID", ""),
        "run_number": os.environ.get("GITHUB_RUN_NUMBER", ""),
        "timestamp_utc": os.environ.get("TIMESTAMP_UTC", ""),
        "scope": os.environ.get("SCOPE", "full"),
        "profile": os.environ.get("PROFILE", "scenarios"),
        "cc": os.environ.get("CC", "all"),
        "baseline_ref": os.environ.get("BASELINE_REF", ""),
        "baselines": baselines,
        "jobs": jobs,
        "archive_missing": missing,
        "metrics": metrics,
    }
    (root / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    if gh_out := os.environ.get("GITHUB_OUTPUT"):
        with open(gh_out, "a", encoding="utf-8") as fp:
            fp.write(f"archive_ok={'true' if not missing else 'false'}\narchive_missing={','.join(missing)}\n")
    return 0


def cmd_ci_summary(root: Path) -> int:
    manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    short_sha = os.environ.get("SHORT_SHA", manifest.get("short_sha", ""))
    archive_url = os.environ.get("ARCHIVE_URL", "")
    parent_short = (manifest.get("parent_sha") or "")[:7] or "none"
    parts = [
        f"# SSCP CI Version Report (`{short_sha}`)\n",
        f"- **Commit**: `{manifest['commit']}` | **Parent**: `{parent_short}` | "
        f"**Ref**: `{manifest['ref']}` | **Scope**: `{manifest['scope']}` | **UTC**: `{manifest['timestamp_utc']}`\n",
    ]
    if archive_url:
        parts.append(f"- **Unified Version Archive (90d)**: [Download `sscp-version-{short_sha}`]({archive_url})\n")
    if manifest.get("baselines"):
        parts += ["\n### Baseline Provenance\n", "| Module | Match | Baseline SHA | Label |", "|:---|:---:|:---|:---|"]
        for mod, info in manifest["baselines"].items():
            bsha = (info.get("baseline_sha") or "")[:7] or "none"
            parts.append(f"| `{mod}` | `{info.get('baseline_match', 'none')}` | `{bsha}` | `{info.get('baseline_label', '') or '-'}` |")
    if manifest.get("archive_missing"):
        parts.append("\n> [!CAUTION]\n> Missing required archive artifacts: `" + "`, `".join(manifest["archive_missing"]) + "`\n")

    badge = {"success": "PASS", "failure": "FAIL", "cancelled": "CANCELLED", "skipped": "SKIPPED"}
    parts += ["\n## Module Status\n", "| Module | Result |", "|:---|:---:|"]
    parts += [f"| `{k}` | **{badge.get(v, v)}** |" for k, v in manifest["jobs"].items()]

    if vstat := manifest.get("metrics", {}).get("verify"):
        parts += ["\n### Verify Breakdown\n", "| Check | Result |", "|:---|:---:|"]
        parts += [f"| `{k}` | **{badge.get(v, v)}** |" for k, v in vstat.items()]
    if (root / "coverage" / "summary.json").exists():
        cov = json.loads((root / "coverage" / "summary.json").read_text(encoding="utf-8"))
        parts += ["\n## Coverage (`sscp.c` + `lib/`)\n", "| Source | Lines | Functions | Branches |", "|:---|---:|---:|---:|"]
        for row in cov["files"] + [dict(cov, filename="Total")]:
            cells = [f"{row[k + '_covered']}/{row[k + '_total']} ({row[k + '_percent']}%)" for k in ("line", "function", "branch")]
            parts.append(f"| {row['filename']} | " + " | ".join(cells) + " |")

    def append_md(title: str, rel: str) -> None:
        p = root / rel
        if p.exists():
            parts.append(f"\n---\n\n## {title}\n\n" + p.read_text(encoding="utf-8").strip() + "\n")

    append_md("Real-WAN Dataset Baseline", "wan/report.md")
    if manifest["jobs"].get("sweep") != "skipped":
        if (root / "sweep" / "report.md").exists():
            append_md("Full Network Sweep", "sweep/report.md")
        else:
            parts.append("\n---\n\n## Full Network Sweep\n\nFAIL: merged sweep report was not produced.\n")
    append_md("Quick Network Sweep", "quick/report.md")

    stress_dir, transfer_dir = root / "transfers" / "stress", root / "transfers" / "transfers"
    if stress_dir.exists() or transfer_dir.exists():
        parts.append("\n---\n\n## Scale & Multi-Flow Stress\n")
        if stress_dir.exists():
            parts += ["| Case | OK | Flows | Received (MiB) | Jain | Wire | RTOs |", "|:---|:---:|---:|---:|---:|---:|---:|"]
            for p in sorted(stress_dir.glob("*.json")):
                d = json.loads(p.read_text(encoding="utf-8"))
                j = d.get("jain_index")
                parts.append(
                    f"| {p.stem} | {'PASS' if d.get('success') else 'FAIL'} | {d.get('flows', 1)} | "
                    f"{d.get('received_bytes', 0) / 2**20:.2f} | {'N/A' if j is None else f'{j:.3f}'} | "
                    f"{d.get('wire_amplification', 1.0):.3f}x | {d.get('timeouts', 0)} |"
                )
        if transfer_dir.exists():
            for r in sorted(transfer_dir.glob("*/report.md")):
                parts.append("\n" + r.read_text(encoding="utf-8").strip() + "\n")

    append_md("Linux netns Cross-Protocol Arena", "arena/report.md")
    append_md("ns-3 Step-0 Physical Calibration (C1-C5)", "ns3-cal/report.md")
    append_md("ns-3 Cross-Protocol Sweep (SSCP-SWEEP-v2)", "ns3/report.md")

    text = "\n".join(parts) + "\n"
    raw = text.encode("utf-8")
    if len(raw) > 900 * 1024:
        text = raw[:900 * 1024].decode("utf-8", errors="ignore") + (
            "\n\n> Summary truncated to stay within GitHub Step Summary 1 MiB limit. "
            "Download the unified version archive above for full reports.\n"
        )
    if summary_path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(summary_path, "a", encoding="utf-8") as fp:
            fp.write(text)

    failed = [f"{k}={v}" for k, v in manifest["jobs"].items() if v not in ("success", "skipped")]
    if failed:
        print(f"ERROR: CI failed modules: {' '.join(failed)}", file=sys.stderr)
        return 1
    print("All executed CI modules succeeded.")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Unified SSCP-SWEEP-v2 runner (virtual & ns-3) and CI helper.")
    ap.add_argument("executable", nargs="?", type=Path, help="sscp_virtual or sscp_ns3_bench binary")
    ap.add_argument("--backend", choices=("virtual", "ns3"), default="virtual")
    ap.add_argument("--merge", type=Path, help="Merge shard-* directories under this path")
    ap.add_argument("--fetch-baseline", choices=("wan", "quick", "sweep", "ns3"))
    ap.add_argument("--meta-out", type=Path, help="Output baseline_meta.json path for --fetch-baseline")
    ap.add_argument("--ci-manifest", type=Path, help="Build manifest.json inside archive dir")
    ap.add_argument("--ci-summary", type=Path, help="Publish GITHUB_STEP_SUMMARY and check status")
    ap.add_argument("--spec", "--config", dest="spec", type=Path, default=SPEC_PATH)
    ap.add_argument("--profile", default="quick")
    ap.add_argument("--cc", default="all", choices=list(CC_CHOICES))
    ap.add_argument("--out", type=Path, default=Path("results/sweep"))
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

    if args.fetch_baseline:
        if not args.meta_out:
            ap.error("--meta-out is required with --fetch-baseline")
        return cmd_fetch_baseline(args.fetch_baseline, args.meta_out, args.out, args.cc, args.profile)
    if args.ci_manifest:
        return cmd_ci_manifest(args.ci_manifest)
    if args.ci_summary:
        return cmd_ci_summary(args.ci_summary)

    if args.merge:
        root = args.merge
        rows: list[dict[str, Any]] = []
        expected = 0
        for d in sorted(root.glob("shard-*")):
            if (d / "plan.json").exists():
                expected = max(expected, int(json.loads((d / "plan.json").read_text(encoding="utf-8")).get("total_cases", 0)))
            if (d / "results.jsonl").exists():
                rows.extend(load_rows(d / "results.jsonl"))
            elif (d / "sweep.csv").exists():
                rows.extend(load_rows(d / "sweep.csv"))
        if not rows:
            print("ERROR: No shard results found to merge", file=sys.stderr)
            return 1
        base_rows = load_rows(args.baseline) if (args.baseline and args.baseline.exists()) else None
        cal_checks = verify_calibration(rows) if args.check_calibration else None
        write_outputs(root, rows, backend=args.backend, title=f"SSCP-SWEEP-v2 {args.backend} ({args.profile})",
                      expected=expected or None, baseline_rows=base_rows, baseline_label=args.baseline_label,
                      cal_checks=cal_checks, with_plots=not args.no_plot)
        ok_cases = all(r.get("status") in ("PASS", "SKIP") for r in rows)
        ok_count = (expected == 0 or len(rows) == expected)
        ok_cal = all(ok for _, ok, _ in (cal_checks or []))
        print(f"Merged {len(rows)}/{expected or len(rows)} {args.backend} cases (ok_cases={ok_cases}, ok_cal={ok_cal})")
        return 0 if (ok_cases and ok_count and ok_cal) else 1

    spec = load_spec(args.spec)
    allowed = {CC_ID_TO_MODE[cid] for cid in CC_CHOICES[args.cc]} if args.backend == "virtual" else None
    all_cases = expand_profile(spec, args.profile, backend=args.backend, allowed_modes=allowed,
                               has_kcp=(args.backend == "ns3" and not args.no_kcp))
    cases = shard_cases(all_cases, args.shard_index, args.shard_count)
    print(f"{args.backend} profile={args.profile}: total={len(all_cases)}, shard={args.shard_index}/{args.shard_count} ({len(cases)} cases)", flush=True)
    if args.list:
        return 0
    if not args.executable:
        ap.error("executable is required unless --list or --merge is used")

    exe = args.executable.resolve()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    bin_sha = file_sha256(exe)
    sim_timeout_ms = int(spec["defaults"].get("simulated_timeout_ms", 36000000))
    wall_timeout = int(spec["defaults"].get("ns3_wall_timeout_s" if args.backend == "ns3" else "wall_timeout_s", 1200))

    (out / "plan.json").write_text(json.dumps({
        "spec_version": spec["spec_version"], "backend": args.backend, "profile": args.profile,
        "total_cases": len(all_cases), "shard_index": args.shard_index, "shard_count": args.shard_count,
        "shard_cases": len(cases), "binary_sha256": bin_sha,
    }, indent=2) + "\n", encoding="utf-8")

    heavy_lock = threading.Semaphore(1)

    def run_one(c: dict[str, Any]) -> dict[str, Any]:
        cdir = out / "runs" / c["id"]
        cdir.mkdir(parents=True, exist_ok=True)
        cache_file = cdir / "result.json"
        if args.backend == "ns3" and cache_file.exists():
            try:
                cached = json.loads(cache_file.read_text(encoding="utf-8"))
                if cached.get("binary_sha256") == bin_sha and cached.get("status") == "PASS":
                    print(f"CACHE PASS {c['matrix']} {c['scenario']} {c['mode']} {cached.get('steady_mbps')}M", flush=True)
                    return cached
            except Exception:
                pass

        series_csv = cdir / "series.csv"
        cmd = (build_ns3_cmd(exe, c, series_csv) if args.backend == "ns3"
               else build_virtual_cmd(exe, c, series_csv, sim_timeout_ms))
        repro = ("& " + subprocess.list2cmdline(cmd)) if os.name == "nt" else shlex.join(cmd)
        row: dict[str, Any] = dict(c, binary_sha256=bin_sha, repro_command=repro)
        summary_path = cdir / "summary.json"
        summary_path.unlink(missing_ok=True)

        def _exec() -> tuple[int | str, str, float]:
            t0 = time.perf_counter()
            try:
                proc = subprocess.run(cmd, cwd=cdir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      text=True, encoding="utf-8", errors="replace", timeout=wall_timeout)
                return proc.returncode, proc.stdout, round(time.perf_counter() - t0, 3)
            except subprocess.TimeoutExpired as exc:
                return "wall_timeout", exc.stdout if isinstance(exc.stdout, str) else "", round(time.perf_counter() - t0, 3)

        if args.backend == "ns3" and c["flows"] >= 64:
            with heavy_lock:
                rc, stdout_txt, wall_s = _exec()
        else:
            rc, stdout_txt, wall_s = _exec()

        row["exit_code"] = rc
        row["wall_s"] = wall_s
        if args.backend == "ns3":
            (cdir / "bench.log").write_text(stdout_txt, encoding="utf-8")
            if rc == "wall_timeout":
                st, reason, metrics = "TIMEOUT", "wall_timeout", {}
            elif rc != 0:
                st, reason, metrics = "FAIL", f"exit_code={rc}", {}
            else:
                st, reason, metrics = parse_ns3_output(c, stdout_txt, series_csv)
        else:
            st, reason, metrics = parse_virtual_output(c, rc, summary_path, series_csv)

        row.update(metrics)
        row["status"] = st
        row["failure_reason"] = reason
        if st != "PASS":
            (cdir / "failure.log").write_text(stdout_txt + f"\nRepro: {repro}\n", encoding="utf-8")
        else:
            (cdir / "failure.log").unlink(missing_ok=True)
            if (args.backend == "virtual" or c["sine_period_s"] <= 0) and series_csv.exists():
                series_csv.unlink(missing_ok=True)
        if args.backend == "ns3":
            cache_file.write_text(json.dumps(row, indent=2) + "\n", encoding="utf-8")
        print(f"{st} {c['matrix']} {c['scenario']} {c['mode']} F={c['flows']} "
              f"{row.get('steady_mbps', '-')}M ({row.get('util_pct', '-')}%) "
              f"q95={row.get('qdelay_p95_ms', '-')}ms wall={wall_s}s", flush=True)
        return row

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        rows = list(pool.map(run_one, cases))

    base_rows = load_rows(args.baseline) if (args.baseline and args.baseline.exists()) else None
    cal_checks = verify_calibration(rows) if args.check_calibration else None
    write_outputs(out, rows, backend=args.backend, title=f"SSCP-SWEEP-v2 {args.backend} ({args.profile})",
                  baseline_rows=base_rows, baseline_label=args.baseline_label,
                  cal_checks=cal_checks, with_plots=(args.shard_count == 1 and not args.no_plot))

    ok_cases = all(r.get("status") in ("PASS", "SKIP") for r in rows)
    ok_cal = all(ok for _, ok, _ in (cal_checks or []))
    return 0 if (ok_cases and ok_cal) else 1


if __name__ == "__main__":
    raise SystemExit(main())
