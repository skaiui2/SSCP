#!/usr/bin/env python3
"""4-namespace Linux netns cross-protocol arena reusing sscp_udp directly.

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
import tempfile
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
        "reno": "reno" in cc_avail,
        "picoquic": shutil.which("picoquicdemo") is not None,
    }


def setup_topology(rate_mbps, delay_ms, loss_pct=0.0, buffer_kb=128,
                   policer=False, jitter_ms=0, gemodel=None):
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
    for ns in ("sscp_srv", "sscp_cli"):
        run_cmd(ns_cmd(ns, ["sysctl", "-q", "-w", "net.core.rmem_max=16777216"]), check=False)
        run_cmd(ns_cmd(ns, ["sysctl", "-q", "-w", "net.core.wmem_max=16777216"]), check=False)
        run_cmd(ns_cmd(ns, ["sysctl", "-q", "-w", "net.ipv4.tcp_rmem=4096 131072 16777216"]), check=False)
        run_cmd(ns_cmd(ns, ["sysctl", "-q", "-w", "net.ipv4.tcp_wmem=4096 131072 16777216"]), check=False)

    run_cmd(ns_cmd("sscp_srv", ["ip", "route", "replace", "default", "via", "10.10.1.1"]))
    run_cmd(ns_cmd("sscp_bn", ["ip", "route", "replace", "10.10.3.0/24", "via", "10.10.2.2"]))
    run_cmd(ns_cmd("sscp_imp", ["ip", "route", "replace", "10.10.1.0/24", "via", "10.10.2.1"]))
    run_cmd(ns_cmd("sscp_cli", ["ip", "route", "replace", "default", "via", "10.10.3.1"]))

    # Leaf FQ on sender namespace for accurate Linux BBR pacing.
    run_cmd(ns_cmd("sscp_srv", ["tc", "qdisc", "replace", "dev", "v_sb", "root", "fq"]))

    # Leaf bottleneck on sscp_bn -> sscp_imp.
    if policer:
        run_cmd(ns_cmd("sscp_bn", ["tc", "qdisc", "replace", "dev", "v_bs", "ingress"]))
        run_cmd(ns_cmd("sscp_bn", [
            "tc", "filter", "add", "dev", "v_bs", "parent", "ffff:", "protocol", "ip",
            "u32", "match", "u32", "0", "0", "police",
            "rate", f"{rate_mbps}mbit", "burst", f"{max(buffer_kb, 16)}kb", "drop",
        ]))
    else:
        burst_kb = max(32, int(rate_mbps * 0.6))
        limit_bytes = max(buffer_kb * 1024, (burst_kb + 16) * 1024)
        run_cmd(ns_cmd("sscp_bn", [
            "tc", "qdisc", "replace", "dev", "v_bi", "root", "tbf",
            "rate", f"{rate_mbps}mbit", "burst", f"{burst_kb}kb", "limit", str(limit_bytes),
        ]))

    # Leaf netem on sscp_imp (symmetric delay/jitter, forward exogenous loss, high internal limit).
    fwd_netem = ["tc", "qdisc", "replace", "dev", "v_ic", "root", "netem",
                 "limit", "10000", "delay", f"{delay_ms}ms"]
    if jitter_ms > 0:
        fwd_netem.append(f"{jitter_ms}ms")
    if gemodel:
        p_gb, r_bg, loss_b, loss_g = gemodel
        fwd_netem += ["loss", "gemodel", f"{p_gb}%", f"{r_bg}%", f"{loss_b}%", f"{loss_g}%"]
    elif loss_pct > 0:
        fwd_netem += ["loss", f"{loss_pct}%"]
    run_cmd(ns_cmd("sscp_imp", fwd_netem))

    rev_netem = ["tc", "qdisc", "replace", "dev", "v_ib", "root", "netem",
                 "limit", "10000", "delay", f"{delay_ms}ms"]
    if jitter_ms > 0:
        rev_netem.append(f"{jitter_ms}ms")
    run_cmd(ns_cmd("sscp_imp", rev_netem))

    # Validate connectivity end-to-end (5 probes so even 20% random loss does not flake).
    ping = run_cmd(ns_cmd("sscp_srv", ["ping", "-c", "5", "-i", "0.2", "-W", "3", "10.10.3.2"]), check=False)
    if ping.returncode != 0:
        raise RuntimeError(f"INVALID topology: ping failed: {ping.stderr}")


def parse_window_mbps(log_text, t_start_ms, t_end_ms):
    """Compute goodput over the fixed shared [t_start_ms, t_end_ms] denominator."""
    window_s = (t_end_ms - t_start_ms) / 1000.0
    if window_s <= 0.1:
        return None, "invalid_window"
    pts = sorted((int(m.group(1)), int(m.group(2))) for m in SAMPLE_RE.finditer(log_text))
    if not pts:
        return None, "missing_samples"
    in_win = [p for p in pts if t_start_ms <= p[0] <= t_end_ms]
    if not in_win:
        return None, "missing_samples"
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


def read_log(fp):
    try:
        fp.seek(0)
        return fp.read()
    finally:
        fp.close()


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
    rx_log = tempfile.TemporaryFile(mode="w+", encoding="utf-8", errors="replace")
    tx_log = tempfile.TemporaryFile(mode="w+", encoding="utf-8", errors="replace")
    try:
        rx = subprocess.Popen(rx_cmd, stdout=rx_log, stderr=subprocess.STDOUT)
        time.sleep(0.12)
        if stagger_s > 0:
            time.sleep(stagger_s)
        tx = subprocess.Popen(tx_cmd, stdout=tx_log, stderr=subprocess.STDOUT)
    except Exception:
        rx_log.close()
        tx_log.close()
        raise
    return rx, tx, rx_log, tx_log


def run_case(group, name, env, flows, duration, warmup, sscp_udp, tcp_bench, caps):
    for f in flows:
        if f["proto"].startswith("tcp:"):
            cc = f["proto"].split(":", 1)[1]
            if not caps.get(cc, False):
                return {"group": group, "name": name, "status": "SKIP", "reason": f"tcp_{cc} unavailable"}
    setup_topology(**env)
    procs = []
    t_launch_ms = int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)
    for idx, f in enumerate(flows):
        rx, tx, rx_log, tx_log = spawn_flow(f["proto"], 6100 + idx * 10, duration, sscp_udp, tcp_bench, f.get("stagger", 0))
        procs.append((f, rx, tx, rx_log, tx_log))
    t_meas_start = t_launch_ms + int(warmup * 1000)
    t_meas_end = t_meas_start + int((duration - warmup) * 1000)

    flow_results = []
    any_fail = False
    any_timeout = False
    any_invalid = False
    any_missing = False
    for f, rx, tx, rx_log, tx_log in procs:
        timed_out = False
        try:
            try:
                tx.wait(timeout=duration + 360)
            except subprocess.TimeoutExpired:
                tx.kill()
                tx.wait()
                timed_out = True
            try:
                rx.wait(timeout=duration + 360)
            except subprocess.TimeoutExpired:
                rx.kill()
                rx.wait()
                timed_out = True
        finally:
            tx_out = read_log(tx_log)
            rx_out = read_log(rx_log)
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
        if flow_status != "PASS":
            tx_tail = "\n".join(tx_out.splitlines()[-20:])
            rx_tail = "\n".join(rx_out.splitlines()[-20:])
            print(
                f"[ARENA_DIAG] {name} {f['proto']} status={flow_status} "
                f"tx_rc={tx.returncode} rx_rc={rx.returncode} sample={sample_status}\n"
                f"--- tx tail ---\n{tx_tail}\n--- rx tail ---\n{rx_tail}\n",
                file=sys.stderr, flush=True,
            )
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
        "group": group,
        "name": name,
        "status": case_status,
        "total_mbps": round(s, 3),
        "jain": jain,
        "flows": flow_results,
    }


def nflows(proto, n):
    return [{"proto": proto} for _ in range(n)]


def build_suite(profile):
    wan_50m = dict(rate_mbps=50, delay_ms=25, loss_pct=0.0, buffer_kb=128, policer=False)
    wan_loss1 = dict(rate_mbps=50, delay_ms=25, loss_pct=1.0, buffer_kb=128, policer=False)
    wan_loss5 = dict(rate_mbps=50, delay_ms=25, loss_pct=5.0, buffer_kb=128, policer=False)
    wan_policer = dict(rate_mbps=50, delay_ms=25, loss_pct=0.0, buffer_kb=32, policer=True)

    if profile == "core":
        return [
            ("WAN 50M/50ms", "solo_prob_fifo", wan_50m, [{"proto": "sscp:prob"}]),
            ("WAN 50M/50ms", "solo_sscp_cubic_fifo", wan_50m, [{"proto": "sscp:cubic"}]),
            ("WAN 50M/50ms", "solo_tcp_cubic_fifo", wan_50m, [{"proto": "tcp:cubic"}]),
            ("WAN 50M/50ms", "solo_tcp_bbr_fifo", wan_50m, [{"proto": "tcp:bbr"}]),
            ("WAN 50M/50ms 1% loss", "solo_prob_loss1pct", wan_loss1, [{"proto": "sscp:prob"}]),
            ("WAN 50M/50ms", "coex_prob_vs_prob_fifo", wan_50m, nflows("sscp:prob", 2)),
            ("WAN 50M/50ms", "coex_prob_vs_cubic_fifo", wan_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),
            ("WAN 50M/50ms", "coex_prob_vs_bbr_fifo", wan_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:bbr"}]),
            ("WAN 50M/50ms Policer", "coex_prob_vs_cubic_policer", wan_policer, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),
            ("WAN 50M/50ms", "dyn_stagger_prob_vs_cubic", wan_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic", "stagger": 2}]),
        ]

    # Dataset-grounded full suite (homogeneous RTT, all 3 SSCP CCs vs Linux TCP)
    lan_100m = dict(rate_mbps=100, delay_ms=5, loss_pct=0.0, buffer_kb=256, policer=False)
    r01_clean = dict(rate_mbps=100, delay_ms=90, loss_pct=0.0, buffer_kb=2048, policer=False)
    r14_ripple = dict(rate_mbps=50, delay_ms=90, jitter_ms=15, loss_pct=3.5, buffer_kb=1024, policer=False)
    r08_ge = dict(rate_mbps=50, delay_ms=90, gemodel=(2.1, 20.0, 85.0, 1.0), buffer_kb=1024, policer=False)
    r44_iid14 = dict(rate_mbps=50, delay_ms=90, loss_pct=14.0, buffer_kb=1024, policer=False)
    r40_iid20 = dict(rate_mbps=50, delay_ms=90, loss_pct=20.0, buffer_kb=1024, policer=False)
    p1_policer = dict(rate_mbps=30, delay_ms=90, loss_pct=0.0, buffer_kb=32, policer=True)
    s1_shallow = dict(rate_mbps=50, delay_ms=90, loss_pct=0.0, buffer_kb=50, policer=False)
    r25_bloat = dict(rate_mbps=30, delay_ms=90, loss_pct=0.0, buffer_kb=4096, policer=False)

    return [
        # 1. LAN 100M / 10ms RTT — same-CC stack comparison + multi-flow
        ("1. LAN 100M/10ms", "lan_solo_sscp_prob", lan_100m, [{"proto": "sscp:prob"}]),
        ("1. LAN 100M/10ms", "lan_solo_sscp_cubic", lan_100m, [{"proto": "sscp:cubic"}]),
        ("1. LAN 100M/10ms", "lan_solo_sscp_aimd", lan_100m, [{"proto": "sscp:aimd"}]),
        ("1. LAN 100M/10ms", "lan_solo_tcp_cubic", lan_100m, [{"proto": "tcp:cubic"}]),
        ("1. LAN 100M/10ms", "lan_solo_tcp_bbr", lan_100m, [{"proto": "tcp:bbr"}]),
        ("1. LAN 100M/10ms", "lan_solo_tcp_reno", lan_100m, [{"proto": "tcp:reno"}]),
        ("1. LAN 100M/10ms", "lan_4f_sscp_prob", lan_100m, nflows("sscp:prob", 4)),
        ("1. LAN 100M/10ms", "lan_coex_2sscp_cubic_vs_2tcp_cubic", lan_100m, nflows("sscp:cubic", 2) + nflows("tcp:cubic", 2)),

        # 2. WAN 50M / 50ms RTT — clean baseline, same-CC & multi-flow fairness
        ("2. WAN 50M/50ms", "wan_solo_sscp_prob", wan_50m, [{"proto": "sscp:prob"}]),
        ("2. WAN 50M/50ms", "wan_solo_sscp_cubic", wan_50m, [{"proto": "sscp:cubic"}]),
        ("2. WAN 50M/50ms", "wan_solo_sscp_aimd", wan_50m, [{"proto": "sscp:aimd"}]),
        ("2. WAN 50M/50ms", "wan_solo_tcp_cubic", wan_50m, [{"proto": "tcp:cubic"}]),
        ("2. WAN 50M/50ms", "wan_solo_tcp_bbr", wan_50m, [{"proto": "tcp:bbr"}]),
        ("2. WAN 50M/50ms", "wan_solo_tcp_reno", wan_50m, [{"proto": "tcp:reno"}]),
        ("2. WAN 50M/50ms", "wan_2f_sscp_prob", wan_50m, nflows("sscp:prob", 2)),
        ("2. WAN 50M/50ms", "wan_4f_sscp_prob", wan_50m, nflows("sscp:prob", 4)),
        ("2. WAN 50M/50ms", "wan_8f_sscp_prob", wan_50m, nflows("sscp:prob", 8)),
        ("2. WAN 50M/50ms", "wan_coex_prob_vs_tcp_cubic", wan_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),
        ("2. WAN 50M/50ms", "wan_coex_prob_vs_tcp_bbr", wan_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:bbr"}]),
        ("2. WAN 50M/50ms", "wan_coex_sscp_cubic_vs_tcp_cubic", wan_50m, [{"proto": "sscp:cubic"}, {"proto": "tcp:cubic"}]),
        ("2. WAN 50M/50ms", "wan_coex_2prob_vs_2tcp_cubic", wan_50m, nflows("sscp:prob", 2) + nflows("tcp:cubic", 2)),
        ("2. WAN 50M/50ms", "wan_stagger_prob_vs_tcp_cubic", wan_50m, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic", "stagger": 2}]),

        # 3. Intercontinental Clean 5G (mirrors R01: 100M, 180ms RTT, 0% loss)
        ("3. R01 Clean 100M/180ms", "r01_solo_sscp_prob", r01_clean, [{"proto": "sscp:prob"}]),
        ("3. R01 Clean 100M/180ms", "r01_solo_sscp_cubic", r01_clean, [{"proto": "sscp:cubic"}]),
        ("3. R01 Clean 100M/180ms", "r01_solo_sscp_aimd", r01_clean, [{"proto": "sscp:aimd"}]),
        ("3. R01 Clean 100M/180ms", "r01_solo_tcp_cubic", r01_clean, [{"proto": "tcp:cubic"}]),
        ("3. R01 Clean 100M/180ms", "r01_solo_tcp_bbr", r01_clean, [{"proto": "tcp:bbr"}]),
        ("3. R01 Clean 100M/180ms", "r01_4f_sscp_prob", r01_clean, nflows("sscp:prob", 4)),
        ("3. R01 Clean 100M/180ms", "r01_coex_sscp_cubic_vs_tcp_cubic", r01_clean, [{"proto": "sscp:cubic"}, {"proto": "tcp:cubic"}]),
        ("3. R01 Clean 100M/180ms", "r01_coex_prob_vs_tcp_cubic", r01_clean, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),

        # 4. Wireless Ripple + Light Loss (mirrors R14: 50M, 180ms ± 30ms, 3.5% loss)
        ("4. R14 WiFi Jitter+3.5%", "r14_solo_sscp_prob", r14_ripple, [{"proto": "sscp:prob"}]),
        ("4. R14 WiFi Jitter+3.5%", "r14_solo_sscp_cubic", r14_ripple, [{"proto": "sscp:cubic"}]),
        ("4. R14 WiFi Jitter+3.5%", "r14_solo_sscp_aimd", r14_ripple, [{"proto": "sscp:aimd"}]),
        ("4. R14 WiFi Jitter+3.5%", "r14_solo_tcp_cubic", r14_ripple, [{"proto": "tcp:cubic"}]),
        ("4. R14 WiFi Jitter+3.5%", "r14_solo_tcp_bbr", r14_ripple, [{"proto": "tcp:bbr"}]),
        ("4. R14 WiFi Jitter+3.5%", "r14_4f_sscp_prob", r14_ripple, nflows("sscp:prob", 4)),
        ("4. R14 WiFi Jitter+3.5%", "r14_coex_prob_vs_tcp_cubic", r14_ripple, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),

        # 5. Peak Bursty GE Loss (mirrors R08/R63: 50M, 180ms RTT, ~9% GE bursts)
        ("5. R08/R63 GE Burst ~9%", "r08_ge_solo_sscp_prob", r08_ge, [{"proto": "sscp:prob"}]),
        ("5. R08/R63 GE Burst ~9%", "r08_ge_solo_sscp_cubic", r08_ge, [{"proto": "sscp:cubic"}]),
        ("5. R08/R63 GE Burst ~9%", "r08_ge_solo_tcp_cubic", r08_ge, [{"proto": "tcp:cubic"}]),
        ("5. R08/R63 GE Burst ~9%", "r08_ge_solo_tcp_bbr", r08_ge, [{"proto": "tcp:bbr"}]),
        ("5. R08/R63 GE Burst ~9%", "r08_ge_2f_sscp_prob", r08_ge, nflows("sscp:prob", 2)),

        # 6. Corporate 5G WiFi 14% Pure i.i.d. Loss (mirrors R44 — SSCP-PROB showcase)
        ("6. R44 14% i.i.d. 180ms", "r44_14pct_solo_sscp_prob", r44_iid14, [{"proto": "sscp:prob"}]),
        ("6. R44 14% i.i.d. 180ms", "r44_14pct_solo_sscp_cubic", r44_iid14, [{"proto": "sscp:cubic"}]),
        ("6. R44 14% i.i.d. 180ms", "r44_14pct_solo_sscp_aimd", r44_iid14, [{"proto": "sscp:aimd"}]),
        ("6. R44 14% i.i.d. 180ms", "r44_14pct_solo_tcp_cubic", r44_iid14, [{"proto": "tcp:cubic"}]),
        ("6. R44 14% i.i.d. 180ms", "r44_14pct_solo_tcp_bbr", r44_iid14, [{"proto": "tcp:bbr"}]),
        ("6. R44 14% i.i.d. 180ms", "r44_14pct_2f_sscp_prob", r44_iid14, nflows("sscp:prob", 2)),
        ("6. R44 14% i.i.d. 180ms", "r44_14pct_coex_prob_vs_tcp_bbr", r44_iid14, [{"proto": "sscp:prob"}, {"proto": "tcp:bbr"}]),

        # 7. Pre-Dawn Heavy 20% Pure Loss (mirrors R40/R61)
        ("7. R40 20% i.i.d. 180ms", "r40_20pct_solo_sscp_prob", r40_iid20, [{"proto": "sscp:prob"}]),
        ("7. R40 20% i.i.d. 180ms", "r40_20pct_solo_tcp_cubic", r40_iid20, [{"proto": "tcp:cubic"}]),
        ("7. R40 20% i.i.d. 180ms", "r40_20pct_solo_tcp_bbr", r40_iid20, [{"proto": "tcp:bbr"}]),

        # 8. Mid-RTT 50ms Loss Ladder (1% & 5%)
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss1_sscp_prob", wan_loss1, [{"proto": "sscp:prob"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss1_sscp_cubic", wan_loss1, [{"proto": "sscp:cubic"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss1_tcp_cubic", wan_loss1, [{"proto": "tcp:cubic"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss1_tcp_bbr", wan_loss1, [{"proto": "tcp:bbr"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss1_coex_prob_vs_tcp_cubic", wan_loss1, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss5_sscp_prob", wan_loss5, [{"proto": "sscp:prob"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss5_sscp_cubic", wan_loss5, [{"proto": "sscp:cubic"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss5_tcp_cubic", wan_loss5, [{"proto": "tcp:cubic"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss5_tcp_bbr", wan_loss5, [{"proto": "tcp:bbr"}]),
        ("8. WAN 50ms 1% & 5% Loss", "wan_loss5_4f_sscp_prob", wan_loss5, nflows("sscp:prob", 4)),

        # 9. Zero-Buffer Policer (mirrors P1/P2 + WAN policer)
        ("9. P1/P2 Policer", "p1_policer_sscp_prob", p1_policer, [{"proto": "sscp:prob"}]),
        ("9. P1/P2 Policer", "p1_policer_sscp_cubic", p1_policer, [{"proto": "sscp:cubic"}]),
        ("9. P1/P2 Policer", "p1_policer_tcp_cubic", p1_policer, [{"proto": "tcp:cubic"}]),
        ("9. P1/P2 Policer", "p1_policer_tcp_bbr", p1_policer, [{"proto": "tcp:bbr"}]),
        ("9. P1/P2 Policer", "p2_policer_2f_sscp_prob", p1_policer, nflows("sscp:prob", 2)),
        ("9. P1/P2 Policer", "wan_policer_coex_prob_vs_tcp_cubic", wan_policer, [{"proto": "sscp:prob"}, {"proto": "tcp:cubic"}]),
        ("9. P1/P2 Policer", "wan_policer_4f_sscp_prob", wan_policer, nflows("sscp:prob", 4)),

        # 10. Shallow Buffer (S1) & Cellular Bufferbloat (R25)
        ("10. S1 Shallow & R25 Bloat", "s1_shallow_sscp_prob", s1_shallow, [{"proto": "sscp:prob"}]),
        ("10. S1 Shallow & R25 Bloat", "s1_shallow_sscp_cubic", s1_shallow, [{"proto": "sscp:cubic"}]),
        ("10. S1 Shallow & R25 Bloat", "s1_shallow_tcp_cubic", s1_shallow, [{"proto": "tcp:cubic"}]),
        ("10. S1 Shallow & R25 Bloat", "s1_shallow_2f_sscp_prob", s1_shallow, nflows("sscp:prob", 2)),
        ("10. S1 Shallow & R25 Bloat", "r25_bloat_sscp_prob", r25_bloat, [{"proto": "sscp:prob"}]),
        ("10. S1 Shallow & R25 Bloat", "r25_bloat_sscp_cubic", r25_bloat, [{"proto": "sscp:cubic"}]),
        ("10. S1 Shallow & R25 Bloat", "r25_bloat_tcp_cubic", r25_bloat, [{"proto": "tcp:cubic"}]),
        ("10. S1 Shallow & R25 Bloat", "r25_bloat_tcp_bbr", r25_bloat, [{"proto": "tcp:bbr"}]),
    ]


def main():
    p = argparse.ArgumentParser()
    p.add_argument("sscp_udp", type=Path)
    p.add_argument("--out", type=Path, default=Path("results/arena"))
    p.add_argument("--profile", choices=["core", "full"], default="full")
    p.add_argument("--duration", type=int, default=15)
    p.add_argument("--warmup", type=int, default=4)
    p.add_argument("--list", action="store_true")
    args = p.parse_args()

    suite = build_suite(args.profile)
    if args.list:
        print(f"Profile {args.profile}: {len(suite)} cases")
        for grp, name, env, flows in suite:
            protos = ",".join(f["proto"] for f in flows)
            print(f"  [{grp}] {name}: {protos} | {env}")
        return

    args.out.mkdir(parents=True, exist_ok=True)
    caps = preflight()
    if not caps["valid"]:
        print(f"INVALID: {caps['reason']}", file=sys.stderr)
        sys.exit(2)

    tcp_bench = Path(__file__).with_name("tcp_bench.py")
    results = []
    try:
        for grp, name, env, flows in suite:
            res = run_case(grp, name, env, flows, args.duration, args.warmup, args.sscp_udp.resolve(), tcp_bench, caps)
            print(json.dumps(res), flush=True)
            results.append(res)
    finally:
        cleanup_netns()

    (args.out / "results.json").write_text(json.dumps({"profile": args.profile, "caps": caps, "results": results}, indent=2), encoding="utf-8")
    lines = [
        f"# Linux netns Cross-Protocol Arena (`{args.profile}`, {len(results)} cases)",
        "",
        f"Capabilities: `bbr={caps['bbr']}`, `cubic={caps['cubic']}`, `reno={caps['reno']}`, `picoquic={caps['picoquic']}`",
        "",
        "| Group | Case | Status | Total Mbps | Jain | Per-Flow Goodput |",
        "|:---|:---|:---:|---:|---:|:---|",
    ]
    for r in results:
        grp = r.get("group", "-")
        if r["status"] == "SKIP":
            lines.append(f"| {grp} | {r['name']} | SKIP | - | - | {r.get('reason', '')} |")
        else:
            pf = ", ".join(
                f"{f['proto']}={'-' if f['goodput_mbps'] is None else str(f['goodput_mbps']) + 'M'}"
                + (f"({f['sample_status']})" if f.get("sample_status") != "ok" else "")
                for f in r["flows"]
            )
            j_str = "N/A" if r["jain"] is None else str(r["jain"])
            lines.append(f"| {grp} | {r['name']} | {r['status']} | {r['total_mbps']} | {j_str} | {pf} |")
    (args.out / "report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    any_bad = any(r["status"] in ("FAIL", "TIMEOUT", "INVALID") for r in results)
    sys.exit(1 if any_bad else 0)


if __name__ == "__main__":
    main()
