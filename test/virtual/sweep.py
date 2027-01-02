import argparse
import csv
import hashlib
import itertools
import json
import os
import shlex
import subprocess
import sys
import time
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from threading import Timer

from report import write_report

SWEEP_DIR = Path(__file__).resolve().parents[1] / "sweep"
if str(SWEEP_DIR) not in sys.path:
    sys.path.insert(0, str(SWEEP_DIR))
from analyze_plot import (  # noqa: E402
    compute_bode_from_series,
    compute_step_from_series,
    effective_bw_mbps,
    render_plots,
)
from spec_loader import CC_NAME_MAP, SSCP_MODE_TO_CC, expand_profile, shard_cases  # noqa: E402

CC_NAMES = {0: "PROB", 1: "AIMD", 2: "CUBIC"}
CC_CHOICES = {"0": [0], "1": [1], "2": [2], "prob": [0], "aimd": [1], "cubic": [2], "both": [1, 2], "all": [0, 1, 2]}
CC_ID_TO_MODE = {0: "sscp-prob", 1: "sscp-aimd", 2: "sscp-cubic"}

if len(sys.argv) >= 3 and sys.argv[1] == "--merge":
    merge_parser = argparse.ArgumentParser()
    merge_parser.add_argument("--merge", type=Path, required=True)
    merge_parser.add_argument("--baseline", type=Path)
    merge_parser.add_argument("--baseline-label", default="previous run")
    margs = merge_parser.parse_args()
    root = margs.merge
    rows, expected, total_planned = [], 0, 0
    for directory in sorted(root.glob("shard-*")):
        plan = directory / "plan.json"
        if plan.exists():
            metadata = json.loads(plan.read_text(encoding="utf-8"))
            expected += len(metadata["cases"])
            total_planned = max(total_planned, metadata.get("total_cases", 0))
        path = directory / "sweep.csv"
        if path.exists():
            with path.open(encoding="utf-8") as f:
                rows.extend(csv.DictReader(f))
    if not rows:
        raise SystemExit("No completed shard reports found")
    baseline_rows = None
    if margs.baseline and margs.baseline.exists():
        with margs.baseline.open(encoding="utf-8") as f:
            baseline_rows = list(csv.DictReader(f))
    expected = total_planned or expected
    passed = write_report(root, rows, expected, baseline_rows=baseline_rows, baseline_label=margs.baseline_label)
    render_plots(rows, root / "plots")
    raise SystemExit(0 if passed == expected else 1)

default_cfg = SWEEP_DIR / "sweep_spec.json"
if not default_cfg.exists():
    default_cfg = Path(__file__).with_name("network_sweep.json")

parser = argparse.ArgumentParser()
parser.add_argument("executable", type=Path)
parser.add_argument("--out", type=Path, default=Path("results/sweep"))
parser.add_argument("--jobs", type=int, default=2)
parser.add_argument("--config", type=Path, default=default_cfg)
parser.add_argument("--profile", default="quick")
parser.add_argument("--cc", default="all", choices=list(CC_CHOICES))
parser.add_argument("--baseline", type=Path)
parser.add_argument("--baseline-label", default="baseline")
parser.add_argument("--shard-index", type=int, default=0)
parser.add_argument("--shard-count", type=int, default=1)
parser.add_argument("--list", action="store_true")
args = parser.parse_args()
exe = args.executable.resolve()
out = args.out.resolve()
out.mkdir(parents=True, exist_ok=True)
config = json.loads(args.config.read_text(encoding="utf-8"))
settings = config["defaults"]
sim_timeout_ms = int(settings.get("simulated_timeout_ms", 36000000))
wall_timeout_s = int(settings.get("wall_timeout_seconds", settings.get("wall_timeout_s", 1200)))
cc_list = CC_CHOICES[str(args.cc).lower()]

cases = []
if config.get("spec_version") in ("SSCP-SWEEP-v1", "SSCP-SWEEP-v2"):
    allowed = {CC_ID_TO_MODE[cid] for cid in cc_list}
    expanded = expand_profile(config, args.profile, backend="virtual", allowed_modes=allowed, has_kcp=False)
    for c in expanded:
        cid = SSCP_MODE_TO_CC[c["mode"]]
        cases.append({
            "matrix": c["matrix"],
            "scenario": c["scenario"],
            "mode": c["mode"],
            "mode2": "none",
            "cc": cid,
            "cc_name": CC_NAME_MAP[cid],
            "mbps": c["mbps"],
            "rev_mbps": c["rev_mbps"],
            "delay_ms": c["delay_ms"],
            "rtt": c["rtt"],
            "rtt2": 0,
            "qmode": c["qmode"],
            "q_token": c["q_token"],
            "qbdp": c["qbdp"],
            "queue_packets": c["queue_pkts"],
            "queue_bytes": 0,
            "queue_ms": 0,
            "policer_burst": c["policer_burst"],
            "loss_ppm": c["loss_ppm"],
            "ge_loss_ppm": c["ge_loss_ppm"],
            "ge_burst_ms": int(round(c["ge_burst_ms"])),
            "rev_loss_ppm": c["rev_loss_ppm"],
            "jitter_mode": c["jitter_mode"],
            "jitter_ms": int(round(c["jitter_ms"])),
            "preserve_order": c["preserve_order"],
            "bw_schedule": c.get("bw_schedule", ""),
            "bw_period_ms": 0,
            "sine_period_s": c["sine_period_s"],
            "sine_period_ms": int(round(c["sine_period_s"] * 1000)),
            "sine_alpha_pct": int(round(c["sine_alpha"] * 100)) if c["sine_period_s"] > 0 else 50,
            "bytes": 0,
            "seconds": c["duration_s"],
            "duration_s": c["duration_s"],
            "steady_s": c["steady_s"],
            "flows": c["flows"],
            "seed": c["seed"],
            "id": c["id"],
            "require_zero_rto": False,
        })
    if args.shard_count < 1 or not 0 <= args.shard_index < args.shard_count:
        parser.error("Invalid shard index/count")
    total_cases = len(cases)
    cases = shard_cases(cases, args.shard_index, args.shard_count)
else:
    fields = ("mbps", "delay_ms", "loss_ppm", "bytes", "seconds", "flows", "seed",
              "queue_packets", "queue_bytes", "queue_ms", "policer_burst",
              "jitter_mode", "jitter_ms", "preserve_order", "bw_schedule", "bw_period_ms")
    defaults_by_field = {"flows": 1, "seconds": 0, "bytes": 0, "policer_burst": 0,
                         "queue_packets": 0, "queue_bytes": 0, "queue_ms": 0,
                         "jitter_mode": "none", "jitter_ms": 0, "preserve_order": 0,
                         "bw_schedule": "", "bw_period_ms": 0}
    for cc_id in cc_list:
        for grid in config["profiles"][args.profile]:
            for values in itertools.product(*(grid.get(k, [defaults_by_field.get(k, 0)]) for k in fields)):
                item = dict(zip(fields, values), cc=cc_id, cc_name=CC_NAMES[cc_id],
                            mode=CC_ID_TO_MODE[cc_id], mode2="none", matrix="LEGACY",
                            scenario=grid.get("scenario", "network"),
                            rev_mbps=values[0], rev_loss_ppm=values[2],
                            ge_loss_ppm=0, ge_burst_ms=20, steady_s=0,
                            sine_period_s=0.0, sine_period_ms=0, sine_alpha_pct=50,
                            rtt=2 * values[1], rtt2=0, qmode="policer" if values[10] else "droptail",
                            q_token=f"pkts:{values[7]}", qbdp=1.0, duration_s=values[4],
                            require_zero_rto=grid.get("require_zero_rto", False))
                if item["loss_ppm"] == 0 and item["jitter_ms"] == 0:
                    item["seed"] = grid.get("seed", [1])[0]
                cases.append(item)
    cases = list({tuple(c.items()): c for c in cases}.values())
    if args.shard_count < 1 or not 0 <= args.shard_index < args.shard_count:
        parser.error("Invalid shard index/count")
    total_cases = len(cases)
    cases = cases[args.shard_index::args.shard_count]

print(f"Profile {args.profile}: {total_cases} cases; shard {args.shard_index}/{args.shard_count}: {len(cases)} cases", flush=True)
if args.list:
    raise SystemExit(0)
source = Path(__file__).resolve().parents[2]
metadata = dict(settings=settings, spec_version=config.get("spec_version", "legacy"),
                cases=cases, total_cases=total_cases, profile=args.profile,
                executable=str(exe), binary_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
                source_sha=subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=source, text=True).strip(),
                source_dirty=bool(subprocess.check_output(['git', 'status', '--porcelain'], cwd=source, text=True).strip()))
(out / "plan.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")


def effective_rate_mbps(base_mbps, bw_schedule, bw_period_ms, sim_ms):
    if not bw_schedule or sim_ms <= 0:
        return float(base_mbps)
    segs = []
    for part in str(bw_schedule).split(","):
        t_s, r_s = part.strip().split(":", 1)
        segs.append((float(t_s), float(r_s)))
    if not segs:
        return float(base_mbps)

    def integral_up_to(limit_ms):
        area = 0.0
        cur_t = 0.0
        cur_r = float(base_mbps)
        for t_ms, r_mbps in segs:
            if t_ms >= limit_ms:
                break
            if t_ms > cur_t:
                area += cur_r * (t_ms - cur_t)
                cur_t = t_ms
            cur_r = r_mbps
        if limit_ms > cur_t:
            area += cur_r * (limit_ms - cur_t)
        return area

    period = float(bw_period_ms) if bw_period_ms else 0.0
    if period > 0.0:
        full = int(sim_ms // period)
        rem = sim_ms - full * period
        total = full * integral_up_to(period) + integral_up_to(rem)
    else:
        total = integral_up_to(sim_ms)
    return total / sim_ms


def run(case):
    rate, delay, loss, size, seconds, flows, seed, cc_id, pburst, jmode, jms, pord, qbytes, qms, bwsched, bwper = (
        case[k] for k in ("mbps", "delay_ms", "loss_ppm", "bytes", "seconds", "flows", "seed",
                          "cc", "policer_burst", "jitter_mode", "jitter_ms", "preserve_order",
                          "queue_bytes", "queue_ms", "bw_schedule", "bw_period_ms")
    )
    steady_s = int(case.get("steady_s", 0))
    rev_mbps = int(case.get("rev_mbps", rate))
    rev_loss_ppm = int(case.get("rev_loss_ppm", loss))
    ge_loss_ppm = int(case.get("ge_loss_ppm", 0))
    ge_burst_ms = int(case.get("ge_burst_ms", 20))
    sine_ms = int(case.get("sine_period_ms", 0))
    sine_alpha_pct = int(case.get("sine_alpha_pct", 50))

    cc_tag = case.get("cc_name", CC_NAMES.get(cc_id, "CC")).lower()
    dur_tag = f"sec{seconds}" if seconds else f"bytes{size}"
    pol_tag = f"_pol{pburst}" if pburst else ""
    jit_tag = f"_jit{jmode}{jms}o{pord}" if jms and jmode != "none" else ""
    bw_tag = "_bw" + bwsched.replace(":", "-").replace(",", "_") + (f"_p{bwper}" if bwper else "") if bwsched else ""
    ge_tag = f"_ge{ge_loss_ppm}b{ge_burst_ms}" if ge_loss_ppm else ""
    rev_tag = f"_rm{rev_mbps}" if rev_mbps != rate else ""
    rl_tag = f"_rl{rev_loss_ppm}" if rev_loss_ppm != loss else ""
    sin_tag = f"_sin{sine_ms}" if sine_ms else ""
    qb_tag = f"_qb{qbytes}" if qbytes else ""
    qm_tag = f"_qm{qms}" if qms else ""
    directory = out / (
        case.get("scenario", "network")
        + f"_{cc_tag}_f{flows}_{dur_tag}_rate{rate}_delay{delay}_loss{loss}_queue{case['queue_packets']}"
        + f"{qb_tag}{qm_tag}{pol_tag}{jit_tag}{bw_tag}{ge_tag}{rev_tag}{rl_tag}{sin_tag}_seed{seed}"
    )
    directory.mkdir(exist_ok=True)
    row = dict(case)
    series_csv = directory / "series.csv"
    command = [str(exe), "--flows", str(flows), "--mbps", str(rate),
               "--delay-ms", str(delay), "--loss-ppm", str(loss), "--seed", str(seed),
               "--timeout-ms", str(sim_timeout_ms),
               "--queue-packets", str(case["queue_packets"]),
               "--cc", str(cc_id)]
    if seconds:
        command += ["--seconds", str(seconds)]
        if steady_s:
            command += ["--steady-s", str(steady_s)]
    else:
        command += ["--bytes", str(size)]
    if qbytes:
        command += ["--queue-bytes", str(qbytes)]
    if qms:
        command += ["--queue-ms", str(qms)]
    if pburst:
        command += ["--policer-burst", str(pburst)]
    if jms and jmode != "none":
        command += ["--jitter-mode", str(jmode), "--jitter-ms", str(jms), "--preserve-order", str(pord)]
    if bwsched:
        command += ["--bw-schedule", str(bwsched)]
        if bwper:
            command += ["--bw-period-ms", str(bwper)]
        if not sine_ms:
            command += ["--series-csv", str(series_csv)]
    if ge_loss_ppm:
        command += ["--ge-loss-ppm", str(ge_loss_ppm), "--ge-burst-ms", str(ge_burst_ms)]
    if rev_mbps != rate:
        command += ["--rev-mbps", str(rev_mbps)]
    if rev_loss_ppm != loss:
        command += ["--rev-loss-ppm", str(rev_loss_ppm)]
    if sine_ms:
        command += ["--sine-period-ms", str(sine_ms), "--sine-alpha-pct", str(sine_alpha_pct),
                    "--series-csv", str(series_csv)]

    row["repro_command"] = ("& " + subprocess.list2cmdline(command)) if os.name == "nt" else shlex.join(command)
    (directory / "config.json").write_text(json.dumps(row, indent=2), encoding="utf-8")
    summary = directory / "summary.json"
    if summary.exists():
        summary.unlink()
    start = time.perf_counter()
    tail = deque(maxlen=32)
    expired = []
    with subprocess.Popen(command, cwd=directory, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace") as process:
        def stop():
            if process.poll() is None:
                expired.append(True)
                process.kill()
        timer = Timer(wall_timeout_s, stop)
        timer.start()
        try:
            for line in process.stdout:
                tail.append(line.rstrip())
            row["exit_code"] = process.wait()
        finally:
            timer.cancel()
    if expired:
        row["exit_code"] = "wall_timeout"
    row["wall_seconds"] = round(time.perf_counter() - start, 3)
    summary_data = None
    summary_err = None
    if summary.exists():
        try:
            parsed = json.loads(summary.read_text(encoding="utf-8"))
            if isinstance(parsed, dict):
                summary_data = parsed
                row.update(summary_data)
            else:
                summary_err = "Invalid summary: root is not a JSON object"
                tail.append(summary_err)
        except (ValueError, TypeError) as error:
            summary_err = f"Invalid summary: {error}"
            tail.append(summary_err)

    failures = []
    if expired:
        row["status"] = "TIMEOUT"
        for field in ("checksum_ok", "sequence_ok", "cleanup_ok"):
            row.setdefault(field, "UNKNOWN")
        row["transfer_success"] = "UNKNOWN"
        failures.append("wall_timeout")
    elif summary_err is not None:
        row["status"] = "INVALID"
        for field in ("checksum_ok", "sequence_ok", "cleanup_ok"):
            row.setdefault(field, "UNKNOWN")
        row["transfer_success"] = "UNKNOWN"
        failures.append("invalid_summary")
        if row["exit_code"] != 0:
            failures.append(f"exit_code={row['exit_code']}")
    elif summary_data is None:
        row["status"] = "FAIL" if row["exit_code"] != 0 else "INVALID"
        for field in ("checksum_ok", "sequence_ok", "cleanup_ok"):
            row[field] = "UNKNOWN"
        row["transfer_success"] = "UNKNOWN"
        failures.append(f"exit_code={row['exit_code']}" if row["exit_code"] != 0 else "missing_summary")
    else:
        for field in ("success", "checksum_ok", "sequence_ok", "cleanup_ok"):
            if row.get(field) is not True:
                failures.append(field)
        if row["exit_code"] != 0:
            failures.append(f"exit_code={row['exit_code']}")
        row["transfer_success"] = row.get("success", False)
        row["status"] = "PASS" if not failures else "FAIL"

    if sine_ms and row["status"] == "PASS":
        bode = compute_bode_from_series(
            series_csv, float(rate), float(sine_alpha_pct) / 100.0,
            float(sine_ms) / 1000.0, float(steady_s), float(seconds),
        )
        row.update(bode)
        if bode["bode_gain_lin"] is None:
            row["status"] = "INVALID"
            failures.append("bode_demod_failed")

    if bwsched and row["status"] == "PASS":
        step = compute_step_from_series(
            series_csv, float(rate), str(bwsched), 0, float(seconds),
        )
        row.update(step)

    if row["status"] == "PASS" and series_csv.exists():
        series_csv.unlink(missing_ok=True)

    row["success"] = (row["status"] == "PASS")
    row["failure_reason"] = ", ".join(failures)
    if failures:
        (directory / "failure.log").write_text("\n".join(tail) + "\nRepro: " + row['repro_command'] + "\n", encoding="utf-8")
        print("Repro: " + row['repro_command'], flush=True)
    else:
        (directory / "failure.log").unlink(missing_ok=True)
    ms = row.get("simulated_ms", 0)
    retrans = row.get("retrans_packets", 0)
    data_tx = row.get("data_tx_packets", 0)
    if bwsched and not bwper and steady_s and seconds > steady_s:
        eff_rate = effective_bw_mbps(float(rate), str(bwsched), float(steady_s), float(seconds))
    else:
        eff_rate = effective_rate_mbps(rate, bwsched, bwper, ms)
    eff_bytes = row.get("received_bytes", 0) if seconds else (size * flows)
    new_pkts = (eff_bytes + 1429) // 1430 if eff_bytes else 0
    row["time_s"] = round(ms / 1000, 3) if ms else 0
    if steady_s and row.get("steady_goodput_mbps") is not None:
        row["goodput_mbps"] = round(float(row["steady_goodput_mbps"]), 2)
        row["steady_mbps"] = round(float(row["steady_goodput_mbps"]), 4)
        row["jain"] = row.get("steady_jain_index")
        row["zero_flows"] = row.get("steady_zero_delivery_flows", 0)
    else:
        row["goodput_mbps"] = round(row.get("received_bytes", 0) * 8 / (ms * 1000), 2) if ms else 0
        row["steady_mbps"] = row["goodput_mbps"]
        row["jain"] = row.get("jain_index")
        row["zero_flows"] = row.get("zero_delivery_flows", 0)
    row["wire_amp"] = row.get("wire_amplification")
    row["effective_mbps"] = round(eff_rate, 2) if eff_rate else 0
    row["util_pct"] = round(row["goodput_mbps"] / eff_rate * 100, 1) if eff_rate and ms else 0
    if data_tx:
        row["retrans_pct"] = round(retrans / data_tx * 100, 2)
    else:
        row["retrans_pct"] = round(retrans / (new_pkts + retrans) * 100, 2) if (new_pkts + retrans) else 0
    jain_v = row.get("jain")
    jain_tag = f" jain={jain_v:.3f}" if isinstance(jain_v, (int, float)) and flows > 1 else ""
    zero_tag = f" zero={row.get('zero_flows', 0)}" if flows > 1 else ""
    qd95 = row.get("qdelay_p95_ms")
    qd_tag = f" q95={float(qd95):.1f}ms" if isinstance(qd95, (int, float)) else ""
    bode_tag = f" bode={row['bode_gain_db']:+.1f}dB/{row['bode_phase_deg']:+.0f}deg" if row.get("bode_gain_db") is not None else ""
    print(f"{row['status']} {directory.name} {row['time_s']}s {row['goodput_mbps']} Mbps ({row['util_pct']}%){qd_tag}{jain_tag}{zero_tag}{bode_tag} retrans={row['retrans_pct']}% rto={row.get('timeouts', 0)}", flush=True)
    return row


with ThreadPoolExecutor(max_workers=args.jobs) as pool:
    rows = list(pool.map(run, cases))
baseline_rows = None
if args.baseline and args.baseline.exists():
    with args.baseline.open(encoding="utf-8") as f:
        baseline_rows = list(csv.DictReader(f))
passed = write_report(out, rows, baseline_rows=baseline_rows, baseline_label=args.baseline_label)
if args.shard_count == 1:
    render_plots(rows, out / "plots")
print(f"Completed: {passed}/{len(rows)} passed. Report: {out / 'report.md'}")
raise SystemExit(0 if passed == len(rows) else 1)
