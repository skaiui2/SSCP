#!/usr/bin/env python3
"""Minimal 4-namespace Linux netns cross-protocol arena reusing sscp_udp directly.

Topology (pure leaf qdiscs so TBF buffer limits and FQ BBR pacing are exact):
  ns_srv (10.10.1.2, fq) <-> ns_bn (leaf tbf/police) <-> ns_imp (leaf netem) <-> ns_cli (10.10.3.2)
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

SAMPLE_RE = re.compile(r"sample t_mono_ms=(\d+) bytes=(\d+)")
NAMESPACES = ("sscp_srv", "sscp_bn", "sscp_imp", "sscp_cli")


def run_cmd(cmd, check=True):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, check=check)


def ns_cmd(ns, cmd):
    return ["ip", "netns", "exec", ns] + cmd


def cleanup_netns():
    for ns in NAMESPACES:
        subprocess.run(["ip", "netns", "del", ns], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def preflight():
    for tool in ("ip", "tc"):
        if not shutil.which(tool):
            return {"valid": False, "reason": f"missing {tool}"}
    if os.geteuid() != 0:
        return {"valid": False, "reason": "must run as root for ip netns"}
    subprocess.run(["modprobe", "tcp_bbr"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    cc_avail = run_cmd(["sysctl", "-n", "net.ipv4.tcp_available_congestion_control"], check=False).stdout.split()
    return {
        "valid": True,
        "bbr": "bbr" in cc_avail,
        "cubic": "cubic" in cc_avail,
        "picoquic": shutil.which("picoquicdemo") is not None,
    }


def setup_topology(rate_mbps, delay_ms, loss_pct, buffer_kb, policer=False):
    cleanup_netns()
    for ns in NAMESPACES:
        run_cmd(["ip", "netns", "add", ns])
        run_cmd(ns_cmd(ns, ["ip", "link", "set", "lo", "up"]))

    links = [
        ("v_sb", "sscp_srv", "10.10.1.2/24", "v_bs", "sscp_bn", "10.10.1.1/24"),
        ("v_bi", "sscp_bn", "10.10.2.1/24", "v_ib", "sscp_imp", "10.10.2.2/24"),
        ("v_ic", "sscp_imp", "10.10.3.1/24", "v_ci", "sscp_cli", "10.10.3.2/24"),
    ]
    for a_if, a_ns, a_ip, b_if, b_ns, b_ip in links:
        run_cmd(["ip", "link", "add", a_if, "type", "veth", "peer", "name", b_if])
        run_cmd(["ip", "link", "set", a_if, "netns", a_ns])
        run_cmd(["ip", "link", "set", b_if, "netns", b_ns])
        for ns, iface, ip_cidr in ((a_ns, a_if, a_ip), (b_ns, b_if, b_ip)):
            run_cmd(ns_cmd(ns, ["ip", "addr", "add", ip_cidr, "dev", iface]))
            run_cmd(ns_cmd(ns, ["ip", "link", "set", iface, "up"]))
            if shutil.which("ethtool"):
                run_cmd(ns_cmd(ns, ["ethtool", "-K", iface, "tso", "off", "gso", "off", "gro", "off"]), check=False)

    for ns in ("sscp_bn", "sscp_imp"):
        run_cmd(ns_cmd(ns, ["sysctl", "-q", "-w", "net.ipv4.ip_forward=1"]))
    run_cmd(ns_cmd("sscp_srv", ["ip", "route", "replace", "default", "via", "10.10.1.1"]))
    run_cmd(ns_cmd("sscp_bn", ["ip", "route", "replace", "10.10.3.0/24", "via", "10.10.2.2"]))
    run_cmd(ns_cmd("sscp_imp", ["ip", "route", "replace", "10.10.1.0/24", "via", "10.10.2.1"]))
    run_cmd(ns_cmd("sscp_cli", ["ip", "route", "replace", "default", "via", "10.10.3.1"]))

    # Leaf FQ on sender namespace for accurate Linux BBR pacing.
    run_cmd(ns_cmd("sscp_srv", ["tc", "qdisc", "replace", "dev", "v_sb", "root", "fq"]))

    # Leaf bottleneck on sscp_bn -> sscp_imp (v_bi egress).
    if policer:
        run_cmd(ns_cmd("sscp_bn", ["tc", "qdisc", "replace", "dev", "v_bs", "ingress"]))
        run_cmd(ns_cmd("sscp_bn", [
            "tc", "filter", "add", "dev", "v_bs", "parent", "ffff:", "protocol", "ip",
            "u32", "match", "u32", "0", "0", "police",
            "rate", f"{rate_mbps}mbit", "burst", f"{max(buffer_kb, 16)}kb", "drop",
        ]))
    else:
        limit_bytes = max(buffer_kb * 1024, 16384)
        run_cmd(ns_cmd("sscp_bn", [
            "tc", "qdisc", "replace", "dev", "v_bi", "root", "tbf",
            "rate", f"{rate_mbps}mbit", "burst", "32kb", "limit", str(limit_bytes),
        ]))

    # Leaf netem on sscp_imp (symmetric delay, forward loss).
    half_delay = f"{delay_ms}ms"
    fwd_netem = ["tc", "qdisc", "replace", "dev", "v_ic", "root", "netem", "delay", half_delay]
    if loss_pct > 0:
        fwd_netem += ["loss", f"{loss_pct}%"]
    run_cmd(ns_cmd("sscp_imp", fwd_netem))
    run_cmd(ns_cmd("sscp_imp", ["tc", "qdisc", "replace", "dev", "v_ib", "root", "netem", "delay", half_delay]))

    # Validate connectivity end-to-end.
    ping = run_cmd(ns_cmd("sscp_srv", ["ping", "-c", "1", "-W", "2", "10.10.3.2"]), check=False)
    if ping.returncode != 0:
        raise RuntimeError(f"INVALID topology: ping failed: {ping.stderr}")


def parse_window_mbps(log_text, t_start_ms, t_end_ms):
    """Compute goodput over the fixed shared [t_start_ms, t_end_ms] denominator.

    Returns (mbps, sample_status):
      - (None, 'missing_samples') when no samples exist inside the measurement window.
      - (None, 'incomplete_samples') when sampling starts too late or stops early.
      - (0.0, 'zero_delivery') when samples cover the full window with zero bytes.
      - (mbps, 'ok') otherwise.
    """
    window_s = (t_end_ms - t_start_ms) / 1000.0
    if window_s <= 0.1:
        return None, "invalid_window"
    pts = sorted((int(m.group(1)), int(m.group(2))) for m in SAMPLE_RE.finditer(log_text))
    if not pts:
        return None, "missing_samples"
    in_win = [p for p in pts if t_start_ms <= p[0] <= t_end_ms]
    if not in_win:
        return None, "missing_samples"
    # Require sampling to cover both the start and the end of the window (within 1.5 s slack).
    if pts[0][0] > t_start_ms + 1500 or pts[-1][0] < t_end_ms - 1500:
        return None, "incomplete_samples"
    before = [p for p in pts if p[0] <= t_start_ms]
    after = [p for p in pts if p[0] <= t_end_ms]
    b0 = before[-1][1] if before else 0
    b1 = after[-1][1]
    delta = max(0, b1 - b0)
    if delta == 0:
        return 0.0, "zero_delivery"
    return round(delta * 8.0 / (window_s * 1e6), 3), "ok"


def spawn_flow(proto, port, duration, sscp_udp, tcp_bench, stagger_s=0):
    if proto.startswith("sscp:"):
        cc = proto.split(":", 1)[1]
        rx_cmd = ns_cmd("sscp_cli", [str(sscp_udp), "B", "10.10.1.2", str(duration), cc, "--port", str(port), "--seconds", str(duration)])
        tx_cmd = ns_cmd("sscp_srv", [str(sscp_udp), "A", "10.10.3.2", str(duration), cc, "--port", str(port), "--seconds", str(duration)])
    elif proto.startswith("tcp:"):
        cc = proto.split(":", 1)[1]
        rx_cmd = ns_cmd("sscp_cli", [sys.executable, str(tcp_bench), "B", "--port", str(port), "--seconds", str(duration)])
        tx_cmd = ns_cmd("sscp_srv", [sys.executable, str(tcp_bench), "A", "--host", "10.10.3.2", "--port", str(port), "--seconds", str(duration), "--cc", cc])
    else:
        raise ValueError(f"unsupported proto: {proto}")
    rx = subprocess.Popen(rx_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    time.sleep(0.15)
    if stagger_s > 0:
        time.sleep(stagger_s)
    tx = subprocess.Popen(tx_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    return rx, tx


def run_case(name, env, flows, duration, warmup, sscp_udp, tcp_bench, caps):
    for f in flows:
        if f["proto"] == "tcp:bbr" and not caps["bbr"]:
            return {"name": name, "status": "SKIP", "reason": "tcp_bbr unavailable"}
    setup_topology(**env)
    procs = []
    t_launch_ms = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)
    for idx, f in enumerate(flows):
        rx, tx = spawn_flow(f["proto"], 6100 + idx * 10, duration, sscp_udp, tcp_bench, f.get("stagger", 0))
        procs.append((f, rx, tx))
    t_meas_start = t_launch_ms + int(warmup * 1000)
    t_meas_end = t_meas_start + int((duration - warmup) * 1000)

    flow_results = []
    any_fail = False
    any_timeout = False
    any_invalid = False
    any_missing = False
    for f, rx, tx in procs:
        timed_out = False
        try:
            tx_out, _ = tx.communicate(timeout=duration + 40)
        except subprocess.TimeoutExpired:
            tx.kill()
            tx_out, _ = tx.communicate()
            timed_out = True
        try:
            rx_out, _ = rx.communicate(timeout=duration + 40)
        except subprocess.TimeoutExpired:
            rx.kill()
            rx_out, _ = rx.communicate()
            timed_out = True
        mbps, sample_status = parse_window_mbps(rx_out, t_meas_start, t_meas_end)
        early_disc = (tx.returncode == 2 or rx.returncode == 2
                      or '"early_disconnect"' in tx_out or '"early_disconnect"' in rx_out)
        if timed_out:
            any_timeout = True
            flow_status = "TIMEOUT"
        elif early_disc:
            any_invalid = True
            flow_status = "INVALID"
            sample_status = "early_disconnect"
            mbps = None
        elif tx.returncode != 0 or rx.returncode != 0:
            any_fail = True
            flow_status = "FAIL"
        elif mbps is None:
            any_invalid = True
            flow_status = "INVALID"
        else:
            flow_status = "PASS"
        if mbps is None:
            any_missing = True
        flow_results.append({
            "proto": f["proto"],
            "status": flow_status,
            "goodput_mbps": mbps,
            "sample_status": sample_status,
            "tx_rc": tx.returncode,
            "rx_rc": rx.returncode,
        })
    vals = [r["goodput_mbps"] for r in flow_results if r["goodput_mbps"] is not None]
    s = sum(vals)
    s2 = sum(v * v for v in vals)
    if any_missing or any_invalid or any_fail or any_timeout or s2 <= 0.0:
        jain = None
    elif len(vals) > 1:
        jain = round((s * s) / (len(vals) * s2), 4)
    else:
        jain = 1.0
    if any_fail:
        case_status = "FAIL"
    elif any_timeout:
        case_status = "TIMEOUT"
    elif any_invalid:
        case_status = "INVALID"
    else:
        case_status = "PASS"
    return {
        "name": name,
        "status": case_status,
        "total_mbps": round(s, 3),
        "jain": jain,
        "flows": flow_results,
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument("sscp_udp", type=Path)
    p.add_argument("--out", type=Path, default=Path("results/arena"))
    p.add_argument("--duration", type=int, default=12)
    p.add_argument("--warmup", type=int, default=3)
    args = p.parse_args()

    args.out.mkdir(parents=True, exist_ok=True)
    caps = preflight()
    if not caps["valid"]:
        print(f"INVALID: {caps['reason']}", file=sys.stderr)
        sys.exit(2)

    tcp_bench = Path(__file__).with_name("tcp_bench.py")
    fifo_50m = dict(rate_mbps=50, delay_ms=25, loss_pct=0.0, buffer_kb=128, policer=False)
    loss_50m = dict(rate_mbps=50, delay_ms=25, loss_pct=1.0, buffer_kb=128, policer=False)
    policer_50m = dict(rate_mbps=50, delay_ms=25, loss_pct=0.0, buffer_kb=32, policer=True)

    suite = [
        ("solo_prob_fifo", fifo_50m, [{"proto": "sscp:prob"}]),
        ("solo_cubic_fifo", fifo_50m, [{"proto": "tcp:cubic"}]),
        ("solo_bbr_fifo", fifo_50m, [{"proto": "tcp:bbr"}]),
        ("solo_prob_loss1pct", loss_50m, [{"proto": "sscp:prob"}]),
        ("coex_prob_vs_prob_fifo", fifo_50m, [{"proto": "sscp:prob"}, {"proto": "sscp:prob"}]),
        ("coex_prob_vs_cubic_fifo", fifo_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),
        ("coex_prob_vs_bbr_fifo", fifo_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:bbr"}]),
        ("coex_prob_vs_cubic_policer", policer_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),
        ("dyn_stagger_prob_vs_cubic", fifo_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic", "stagger": 2}]),
    ]

    results = []
    try:
        for name, env, flows in suite:
            res = run_case(name, env, flows, args.duration, args.warmup, args.sscp_udp.resolve(), tcp_bench, caps)
            print(json.dumps(res), flush=True)
            results.append(res)
    finally:
        cleanup_netns()

    (args.out / "results.json").write_text(json.dumps({"caps": caps, "results": results}, indent=2), encoding="utf-8")
    lines = [
        "# Linux netns Cross-Protocol Arena",
        "",
        f"Capabilities: `bbr={caps['bbr']}`, `cubic={caps['cubic']}`, `picoquic={caps['picoquic']}`",
        "",
        "| Case | Status | Total Mbps | Jain | Per-Flow Goodput |",
        "|:---|:---:|---:|---:|:---|",
    ]
    for r in results:
        if r["status"] == "SKIP":
            lines.append(f"| {r['name']} | SKIP | - | - | {r.get('reason', '')} |")
        else:
            pf = ", ".join(
                f"{f['proto']}={'-' if f['goodput_mbps'] is None else str(f['goodput_mbps']) + 'M'}"
                + (f"({f['sample_status']})" if f.get("sample_status") != "ok" else "")
                for f in r["flows"]
            )
            j_str = "N/A" if r["jain"] is None else str(r["jain"])
            lines.append(f"| {r['name']} | {r['status']} | {r['total_mbps']} | {j_str} | {pf} |")
    (args.out / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    any_bad = any(r["status"] in ("FAIL", "TIMEOUT", "INVALID") for r in results)
    sys.exit(1 if any_bad else 0)


if __name__ == "__main__":
    main()
