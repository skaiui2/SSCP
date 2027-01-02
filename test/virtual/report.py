import csv
import sys
from pathlib import Path
from statistics import median

_SWEEP_DIR = Path(__file__).resolve().parents[1] / "sweep"
if str(_SWEEP_DIR) not in sys.path:
    sys.path.insert(0, str(_SWEEP_DIR))
try:
    from analyze_plot import compute_operating_limits as _compute_operating_limits
except Exception:
    _compute_operating_limits = None

CC_NAMES = {0: "PROB", 1: "AIMD", 2: "CUBIC"}


def truth(value):
    return str(value).lower() == "true"


def passed(row):
    st = row.get("status")
    if st in ("PASS", "FAIL", "TIMEOUT", "INVALID", "SKIP"):
        return st == "PASS"
    return truth(row.get("success", False))


def row_status(row):
    st = row.get("status")
    if st in ("PASS", "FAIL", "TIMEOUT", "INVALID", "SKIP"):
        return st
    if str(row.get("exit_code", "")) == "wall_timeout" or "wall_timeout" in str(row.get("failure_reason", "")):
        return "TIMEOUT"
    return "PASS" if passed(row) else "FAIL"


def fval(row, key, default=0.0):
    val = row.get(key)
    return float(val) if val not in (None, "") else default


def ival(row, key, default=0):
    val = row.get(key)
    return int(float(val)) if val not in (None, "") else default


def cc_label(row):
    name = row.get("cc_name")
    if name:
        return str(name).upper()
    return CC_NAMES.get(ival(row, "cc", 1), "AIMD")


def case_key(row):
    return (
        cc_label(row),
        row.get("scenario", "network"),
        ival(row, "flows", 1),
        ival(row, "mbps"),
        ival(row, "rev_mbps", ival(row, "mbps")),
        ival(row, "delay_ms"),
        ival(row, "queue_packets"),
        ival(row, "queue_bytes", 0),
        ival(row, "queue_ms", 0),
        ival(row, "policer_burst"),
        row.get("jitter_mode") or "none",
        ival(row, "jitter_ms", 0),
        ival(row, "preserve_order", 0),
        row.get("bw_schedule") or "",
        ival(row, "bw_period_ms", 0),
        ival(row, "ge_loss_ppm", 0),
        ival(row, "ge_burst_ms", 0),
        ival(row, "rev_loss_ppm", ival(row, "loss_ppm")),
        ival(row, "sine_period_ms", 0),
        ival(row, "steady_s", 0),
        ival(row, "bytes"),
        ival(row, "seconds"),
        ival(row, "loss_ppm"),
        ival(row, "seed"),
    )


def env_key(row):
    return (
        cc_label(row),
        row.get("scenario", "network"),
        ival(row, "flows", 1),
        ival(row, "mbps"),
        ival(row, "rev_mbps", ival(row, "mbps")),
        ival(row, "delay_ms"),
        ival(row, "queue_packets"),
        ival(row, "queue_bytes", 0),
        ival(row, "queue_ms", 0),
        ival(row, "policer_burst"),
        row.get("jitter_mode") or "none",
        ival(row, "jitter_ms", 0),
        ival(row, "preserve_order", 0),
        row.get("bw_schedule") or "",
        ival(row, "bw_period_ms", 0),
        ival(row, "ge_loss_ppm", 0),
        ival(row, "ge_burst_ms", 0),
        ival(row, "rev_loss_ppm", ival(row, "loss_ppm")),
        ival(row, "sine_period_ms", 0),
        ival(row, "steady_s", 0),
        ival(row, "bytes"),
        ival(row, "seconds"),
        ival(row, "loss_ppm"),
    )


def fmt_delta_f(cur, prev, fmt=".2f", suffix=""):
    diff = cur - prev
    return f" ({diff:+{fmt}}{suffix})"


def fmt_delta_i(cur, prev):
    diff = cur - prev
    return f" ({diff:+d})"


def write_report(root, rows, expected=None, baseline_rows=None, baseline_label="previous run"):
    keys = list(dict.fromkeys(k for row in rows for k in row))
    with (root / "sweep.csv").open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=keys)
        writer.writeheader()
        writer.writerows(rows)

    count = sum(passed(row) for row in rows)
    total = expected or len(rows)
    counts = {"PASS": 0, "FAIL": 0, "TIMEOUT": 0, "INVALID": 0, "SKIP": 0}
    for row in rows:
        st = row_status(row)
        counts[st] = counts.get(st, 0) + 1

    lines = [
        f"# SSCP Network Sweep Report: {count}/{total} passed",
        "",
        f"Status breakdown: `PASS={counts['PASS']}`, `FAIL={counts['FAIL']}`, `TIMEOUT={counts['TIMEOUT']}`, `INVALID={counts['INVALID']}`.",
        "",
    ]
    if expected is not None and len(rows) != expected:
        lines += [f"**FAIL**: expected {expected} reports, received {len(rows)}.", ""]

    base_cases = {}
    base_envs = {}
    if _compute_operating_limits is not None and any(r.get("mode") for r in rows):
        limits = _compute_operating_limits(rows)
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

    if baseline_rows:
        for b in baseline_rows:
            base_cases[case_key(b)] = b
            base_envs.setdefault(env_key(b), []).append(b)
        recovered = sum(
            1 for r in rows
            if passed(r) and case_key(r) in base_cases and not passed(base_cases[case_key(r)])
        )
        regressed = sum(
            1 for r in rows
            if not passed(r) and case_key(r) in base_cases and passed(base_cases[case_key(r)])
        )
        paired = sum(
            1 for r in rows
            if passed(r) and case_key(r) in base_cases and passed(base_cases[case_key(r)])
        )
        base_timeouts = sum(
            1 for r in rows
            if case_key(r) in base_cases and row_status(base_cases[case_key(r)]) == "TIMEOUT"
        )
        lines += [
            f"Baseline `{baseline_label}` (seed-paired deltas on {paired} mutually passing cases; "
            f"status transitions: `+{recovered}` recovered, `-{regressed}` regressed; "
            f"timeouts: `{counts['TIMEOUT']}` vs baseline `{base_timeouts}`).",
            "",
        ]

    failed = [row for row in rows if not passed(row)]
    if failed:
        lines += [
            f"## Failed Cases ({len(failed)})",
            "",
            "| CC | Scenario | MiB | Link / RTT / Queue | Loss % | Seed | Status | Failure Reason | Time (s) | RTOs | Repro Command |",
            "|:---|:---|---:|:---|---:|---:|:---:|:---|---:|---:|:---|",
        ]
        for r in failed:
            mib = f"{ival(r, 'bytes') / 2**20:g}"
            env = f"{ival(r, 'mbps')}M / {ival(r, 'delay_ms') * 2}ms / q{ival(r, 'queue_packets')}"
            loss = f"{ival(r, 'loss_ppm') / 10000:g}%"
            st = row_status(r)
            reason = r.get("failure_reason") or "transfer failed"
            repro = "`" + r.get("repro_command", "unavailable") + "`"
            lines.append(
                f"| {cc_label(r)} | {r.get('scenario', 'network')} | {mib} | {env} | {loss} | {ival(r, 'seed')} "
                f"| {st} | {reason} | {fval(r, 'time_s'):.2f} | {ival(r, 'timeouts')} | {repro} |"
            )
        lines.append("")

    groups = {}
    for r in rows:
        groups.setdefault(env_key(r), []).append(r)

    title = f"## Environment Summary (vs {baseline_label}, seed-paired)" if baseline_rows else "## Environment Summary"
    lines += [
        title,
        "",
        "| Scenario (Flows / Link / RTT / Queue) | Loss % | CC | Pass | Time (s) [med (Δ) / max] | Goodput Mbps (Δ) | Jain | ZeroF | Retrans % (Δ) | RTOs [med (Δ) / max] | SRTT ms [avg (Δ) / max] |",
        "|:---|---:|:---|:---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    by_scen = sorted(groups.items(), key=lambda kv: (kv[0][1:], kv[0][0]))
    for key, group in by_scen:
        (cc_name, scen, flows, mbps, rev_mbps, delay, q, qbytes, qms, pburst,
         jmode, jms, pord, bwsched, bwper, ge_ppm, ge_bms, rev_lppm, sin_ms,
         steady_s, size, seconds, loss_ppm) = key
        ok_by_seed = {ival(r, "seed"): r for r in group if passed(r)}
        ok_group = list(ok_by_seed.values())
        active = ok_group or group
        q_str = f"pol{pburst}" if pburst else (f"qb{qbytes}" if qbytes else (f"qm{qms}" if qms else f"q{q}"))
        jit_str = f" / {jmode}:{jms}ms" if jms and jmode != "none" else ""
        bw_str = (f" / bw[{bwsched}]/p{bwper}" if bwper else f" / bw[{bwsched}]") if bwsched else ""
        rev_str = f" / rev{rev_mbps}M" if rev_mbps != mbps else ""
        sin_str = f" / sin{sin_ms}ms" if sin_ms else ""
        label = f"{scen} ({flows}F / {mbps}M / {2 * delay}ms / {q_str}{jit_str}{bw_str}{rev_str}{sin_str})"
        loss_str = f"GE {ge_ppm / 10000:g}%" if ge_ppm else f"{loss_ppm / 10000:g}%"
        pass_str = f"{len(ok_group)}/{len(group)}"

        med_t = median(fval(r, "time_s") for r in active)
        max_t = max(fval(r, "time_s") for r in active)
        med_g = median(fval(r, "goodput_mbps") for r in active)
        j_vals = [fval(r, "jain_index", -1.0) for r in active if r.get("jain_index") not in (None, "", "null")]
        jain_str = f"{median(j_vals):.3f}" if (flows > 1 and j_vals) else "-"
        zero_max = max(ival(r, "zero_delivery_flows") for r in active)
        zero_str = str(zero_max) if flows > 1 else "-"
        med_ret = median(fval(r, "retrans_pct") for r in active)
        med_rto = int(median(ival(r, "timeouts") for r in active))
        max_rto = max(ival(r, "timeouts") for r in active)
        med_srtt = median(fval(r, "srtt_avg_ms") for r in active)
        max_srtt = max(fval(r, "srtt_max_ms") for r in active)

        dt, dg, dret, drto, dsrtt = "", "", "", "", ""
        if key in base_envs:
            b_group = base_envs[key]
            b_ok_by_seed = {ival(r, "seed"): r for r in b_group if passed(r)}
            if len(b_ok_by_seed) != len(ok_by_seed) or len(b_group) != len(group):
                pass_str = f"{len(ok_by_seed)}/{len(group)} (was {len(b_ok_by_seed)}/{len(b_group)})"
            common_seeds = sorted(set(ok_by_seed) & set(b_ok_by_seed))
            if common_seeds:
                cur_p = [ok_by_seed[s] for s in common_seeds]
                base_p = [b_ok_by_seed[s] for s in common_seeds]
                dt = fmt_delta_f(
                    median(fval(r, "time_s") for r in cur_p),
                    median(fval(r, "time_s") for r in base_p),
                    ".2f", "s",
                )
                dg = fmt_delta_f(
                    median(fval(r, "goodput_mbps") for r in cur_p),
                    median(fval(r, "goodput_mbps") for r in base_p),
                    ".2f",
                )
                dret = fmt_delta_f(
                    median(fval(r, "retrans_pct") for r in cur_p),
                    median(fval(r, "retrans_pct") for r in base_p),
                    ".2f", "%",
                )
                drto = fmt_delta_i(
                    int(median(ival(r, "timeouts") for r in cur_p)),
                    int(median(ival(r, "timeouts") for r in base_p)),
                )
                dsrtt = fmt_delta_f(
                    median(fval(r, "srtt_avg_ms") for r in cur_p),
                    median(fval(r, "srtt_avg_ms") for r in base_p),
                    ".1f",
                )

        lines.append(
            f"| {label} | {loss_str} | {cc_name} | {pass_str} "
            f"| {med_t:.2f}{dt} / {max_t:.2f} "
            f"| {med_g:.2f}{dg} "
            f"| {jain_str} | {zero_str} "
            f"| {med_ret:.2f}%{dret} "
            f"| {med_rto}{drto} / {max_rto} "
            f"| {med_srtt:.1f}{dsrtt} / {max_srtt:.1f} |"
        )

    lines += [
        "",
        f"<details><summary>All individual runs ({len(rows)} cases)</summary>",
        "",
        "| Scenario | Flows | Target | Link / RTT / Queue | Loss % | CC | Seed | Result | Time (s) (Δ) | Goodput Mbps (Δ) | Jain | Retrans % (Δ) | RTOs (Δ) | SRTT ms [avg / max] |",
        "|:---|---:|---:|:---|---:|:---|---:|:---:|---:|---:|---:|---:|---:|---:|",
    ]
    for r in sorted(rows, key=lambda x: (x.get("scenario", ""), ival(x, "flows", 1), ival(x, "loss_ppm"), cc_label(x), ival(x, "seed"))):
        ok = passed(r)
        st = row_status(r)
        flows = ival(r, "flows", 1)
        secs = ival(r, "seconds")
        target = f"{secs}s" if secs else f"{ival(r, 'bytes') / 2**20:g} MiB"
        mbps = ival(r, "mbps")
        pburst = ival(r, "policer_burst")
        q_str = f"pol{pburst}" if pburst else f"q{ival(r, 'queue_packets')}"
        env = f"{mbps}M / {ival(r, 'delay_ms') * 2}ms / {q_str}"
        loss_str = f"{ival(r, 'loss_ppm') / 10000:g}%"
        cur_t = fval(r, "time_s")
        cur_g = fval(r, "goodput_mbps")
        cur_ret = fval(r, "retrans_pct")
        cur_rto = ival(r, "timeouts")
        j_raw = r.get("jain_index")
        j_str = f"{float(j_raw):.3f}" if (flows > 1 and j_raw not in (None, "", "null")) else "-"

        b = base_cases.get(case_key(r))
        can_diff = ok and b is not None and passed(b)
        dt = fmt_delta_f(cur_t, fval(b, "time_s"), ".2f", "s") if can_diff else ""
        dg = fmt_delta_f(cur_g, fval(b, "goodput_mbps"), ".2f") if can_diff else ""
        dret = fmt_delta_f(cur_ret, fval(b, "retrans_pct"), ".2f", "%") if can_diff else ""
        drto = fmt_delta_i(cur_rto, ival(b, "timeouts")) if can_diff else ""

        lines.append(
            f"| {r.get('scenario', 'network')} | {flows} | {target} | {env} | {loss_str} | {cc_label(r)} | {ival(r, 'seed')} "
            f"| {st} | {cur_t:.2f}{dt} | {cur_g:.2f}{dg} | {j_str} "
            f"| {cur_ret:.2f}%{dret} | {cur_rto}{drto} "
            f"| {fval(r, 'srtt_avg_ms'):.1f} / {fval(r, 'srtt_max_ms'):.1f} |"
        )
    lines += ["", "</details>"]
    (root / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return count
