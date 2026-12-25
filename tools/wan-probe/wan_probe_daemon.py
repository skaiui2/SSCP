#!/usr/bin/env python3
"""
wan_probe_daemon.py — Unattended Auto-Reconnect WAN Observatory & ECMP Census Daemon

Stage 1/2 component of the SSCP WAN closed-loop framework:
  - Runs continuous 20 Hz bidirectional probing via wan_probe (auto-reconnecting on NIC/IP changes
    or stalls, rotating sessions every 6 hours, enforcing a hard storage cap).
  - Performs a lightweight 16-port ECMP slow-bucket census every 30 minutes via sig_probe's SGP1
    stateless echo protocol (~11.5 KB per snapshot, zero heavy waves).
  - Zero hardcoded hosts, credentials, or user-specific paths: configure via CLI args or env vars.

Example:
  python wan_probe_daemon.py --host "$WAN_PROBE_HOST" --out-dir ./data/auto_watch
"""

import argparse
import json
import os
import select
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time

NO_WIN = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0
_nic_tag_cache = {}


def log_msg(log_file, max_log_bytes, msg):
    ts = time.strftime("%Y-%m-%d %H:%M:%S")
    line = f"[{ts}] {msg}\n"
    try:
        sys.stdout.write(line)
        sys.stdout.flush()
    except Exception:
        pass
    try:
        if os.path.exists(log_file) and os.path.getsize(log_file) > max_log_bytes:
            bak = log_file + ".1"
            if os.path.exists(bak):
                os.remove(bak)
            os.replace(log_file, bak)
        with open(log_file, "a", encoding="utf-8") as f:
            f.write(line)
    except Exception:
        pass


def get_active_ip_fast(host, port):
    """Zero-subprocess outbound IPv4 lookup."""
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect((host, port))
        ip = s.getsockname()[0]
        s.close()
        if ip and not ip.startswith("127.") and not ip.startswith("169.254."):
            return ip
    except Exception:
        pass
    return ""


def get_nic_tag(ip):
    """Classify active interface once per IP (usb / wifi / tun / net)."""
    if not ip:
        return "net"
    if ip in _nic_tag_cache:
        return _nic_tag_cache[ip]
    tag = "net"
    if os.name == "nt":
        tag = "usb"
        try:
            ps = f"(Get-NetIPAddress -IPAddress '{ip}' -ErrorAction SilentlyContinue | Select-Object -First 1).InterfaceAlias"
            r = subprocess.run(
                ["powershell", "-NoProfile", "-WindowStyle", "Hidden", "-Command", ps],
                capture_output=True, text=True, timeout=5, creationflags=NO_WIN,
            )
            alias = r.stdout.strip().lower()
            if "wi-fi" in alias or "wlan" in alias or "wireless" in alias:
                tag = "wifi"
            elif "tun" in alias:
                tag = "tun"
            elif alias:
                tag = "usb"
        except Exception:
            pass
    _nic_tag_cache[ip] = tag
    return tag


def prune_storage(out_dir, max_dir_bytes, log_file, max_log_bytes):
    """Enforce hard storage ceiling on out_dir by pruning oldest CSV captures."""
    try:
        files = []
        total = 0
        for fn in os.listdir(out_dir):
            p = os.path.join(out_dir, fn)
            if os.path.isfile(p):
                sz = os.path.getsize(p)
                total += sz
                if fn.endswith(".csv"):
                    files.append((os.path.getmtime(p), sz, p))
        if total <= max_dir_bytes:
            return
        files.sort()
        target = int(max_dir_bytes * 0.80)
        for _, sz, p in files:
            if total <= target:
                break
            try:
                os.remove(p)
                total -= sz
                log_msg(log_file, max_log_bytes, f"Pruned old capture {os.path.basename(p)} ({sz/1e6:.1f} MB)")
            except Exception:
                pass
    except Exception:
        pass


def probe_reachable(wan_probe_bin, host, port, obfs):
    """Quick 1 s reachability check via wan_probe; returns True if >=1 echo arrives."""
    tmp_pref = os.path.join(tempfile.gettempdir(), f"wp_chk_{os.getpid()}")
    ping_csv = tmp_pref + "_ping.csv"
    try:
        if os.path.exists(ping_csv):
            os.remove(ping_csv)
        cmd = [
            wan_probe_bin, "client", host, str(port),
            "--obfs", obfs, "--pps", "10", "--bytes", "64",
            "--dur", "1", "--burst-every", "0", "--out", tmp_pref,
        ]
        subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=5, creationflags=NO_WIN)
        if os.path.exists(ping_csv):
            with open(ping_csv, encoding="utf-8", errors="ignore") as f:
                return sum(1 for _ in f) > 1
    except Exception:
        pass
    finally:
        for suf in ("_ping.csv", "_burst.csv", "_bipkt.csv", "_replay.csv"):
            p = tmp_pref + suf
            if os.path.exists(p):
                try:
                    os.remove(p)
                except Exception:
                    pass
    return False


def run_ecmp_census(host, census_port, nic_tag, bind_ip, census_file, log_file, max_log_bytes,
                    n_ports=16, n_probes=15):
    """Lightweight 1.1 s N-port ECMP slow-bucket census via sig_probe SGP1 echo (~11.5 KB)."""
    socks = []
    try:
        for _ in range(n_ports):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setblocking(False)
            if os.name == "nt":
                try:
                    s.ioctl(socket.SIO_UDP_CONNRESET, False)
                except Exception:
                    pass
            s.bind((bind_ip if bind_ip else "0.0.0.0", 0))
            socks.append(s)
        rx_seen = [set() for _ in range(n_ports)]
        rtts = [[] for _ in range(n_ports)]
        tx_ts = {}
        sid = int(time.time()) & 0xFFFFFFFF
        t0 = time.perf_counter()

        def drain(deadline):
            while time.perf_counter() < deadline:
                rd, _, _ = select.select(socks, [], [], max(0.002, deadline - time.perf_counter()))
                now_p = time.perf_counter()
                for s in rd:
                    idx = socks.index(s)
                    while True:
                        try:
                            data, _ = s.recvfrom(256)
                        except BlockingIOError:
                            break
                        except Exception:
                            break
                        if len(data) >= 48 and data[:4] == b"SGP1" and data[4] == 15:
                            _, _, _, _, rsid, ridx, rseq, _, _, _, _, _, _ = struct.unpack("!4sBBHIIIIIIIIQ", data[:48])
                            if rsid == sid and ridx == idx and rseq not in rx_seen[idx]:
                                rx_seen[idx].add(rseq)
                                t_sent = tx_ts.get((idx, rseq))
                                if t_sent is not None:
                                    rtts[idx].append((now_p - t_sent) * 1000.0)

        for r in range(n_probes):
            tx_us = int((time.perf_counter() - t0) * 1e6)
            for idx, s in enumerate(socks):
                tx_ts[(idx, r)] = time.perf_counter()
                pkt = struct.pack("!4sBBHIIIIIIIIQ", b"SGP1", 14, 0, 48, sid, idx, r, 0, 0, 0, 0, 0, tx_us)
                try:
                    s.sendto(pkt, (host, census_port))
                except Exception:
                    pass
            drain(time.perf_counter() + 0.035)
        drain(time.perf_counter() + 0.45)

        losses = [100.0 * (n_probes - len(rx_seen[i])) / n_probes for i in range(n_ports)]
        min_rtts = [min(rtts[i]) if rtts[i] else None for i in range(n_ports)]
        zero = sum(1 for l in losses if l == 0.0)
        fast_rtts = [min_rtts[i] for i in range(n_ports) if losses[i] < 15.0 and min_rtts[i] is not None]
        slow_losses = [losses[i] for i in range(n_ports) if losses[i] >= 20.0]
        slow_rtts = [min_rtts[i] for i in range(n_ports) if losses[i] >= 20.0 and min_rtts[i] is not None]
        rec = {
            "time_local": time.strftime("%Y-%m-%d %H:%M:%S"),
            "nic": nic_tag,
            "n_ports": n_ports,
            "zero_loss_ports": zero,
            "fast_ports": len(fast_rtts),
            "slow_ports": len(slow_losses),
            "fast_min_rtt_ms": round(min(fast_rtts), 1) if fast_rtts else None,
            "slow_med_loss_pct": round(statistics.median(slow_losses), 1) if slow_losses else None,
            "slow_med_rtt_ms": round(statistics.median(slow_rtts), 1) if slow_rtts else None,
        }
        with open(census_file, "a", encoding="utf-8") as f:
            f.write(json.dumps(rec) + "\n")
        log_msg(log_file, max_log_bytes,
                f"ECMP census ({nic_tag}): fast={len(fast_rtts)}/{n_ports} slow={len(slow_losses)} fast_min={rec['fast_min_rtt_ms']}ms")
    except Exception as e:
        log_msg(log_file, max_log_bytes, f"ECMP census err: {type(e).__name__}")
    finally:
        for s in socks:
            try:
                s.close()
            except Exception:
                pass


def parse_args():
    here = os.path.dirname(os.path.abspath(__file__))
    default_wp = os.path.join(here, "wan_probe.exe" if os.name == "nt" else "wan_probe")
    ap = argparse.ArgumentParser(description="Unattended auto-reconnect WAN probe & ECMP census daemon")
    ap.add_argument("--host", default=os.environ.get("WAN_PROBE_HOST", ""),
                    help="Target echo server IP/hostname (or set WAN_PROBE_HOST env var)")
    ap.add_argument("--port", type=int, default=31005, help="wan_probe UDP echo port (default: 31005)")
    ap.add_argument("--census-port", type=int, default=31006, help="sig_probe SGP1 UDP port (default: 31006)")
    ap.add_argument("--obfs", default="dtls", choices=["none", "dtls"], help="wan_probe obfs mode")
    ap.add_argument("--pps", type=int, default=20, help="Continuous probe rate in pps (default: 20)")
    ap.add_argument("--bipkt-gaps", default="1,2,5,10,20,50",
                    help="RFC 6534 bi-packet intra-pair gaps in ms (empty for uniform pps)")
    ap.add_argument("--wan-probe", default=default_wp, help="Path to wan_probe binary")
    ap.add_argument("--out-dir", default=os.path.join(here, "data", "auto_watch"), help="Output directory")
    ap.add_argument("--max-mb", type=int, default=200, help="Hard storage cap in MB (default: 200)")
    ap.add_argument("--census-interval", type=int, default=1800, help="ECMP census period in seconds (default: 1800)")
    ap.add_argument("--rotate-hours", type=float, default=6.0, help="Rotate CSV every N hours (default: 6)")
    ap.add_argument("--stall-timeout", type=float, default=25.0, help="Restart probe if CSV stalls for N s")
    return ap.parse_args()


def main():
    args = parse_args()
    if not args.host:
        sys.stderr.write("Error: --host or WAN_PROBE_HOST environment variable is required.\n")
        sys.exit(2)

    os.makedirs(args.out_dir, exist_ok=True)
    log_file = os.path.join(args.out_dir, "daemon.log")
    pid_file = os.path.join(args.out_dir, "daemon.pid")
    census_file = os.path.join(args.out_dir, "auto_ecmp_census.jsonl")
    max_dir_bytes = args.max_mb * 1024 * 1024
    max_log_bytes = 512 * 1024
    rotate_s = args.rotate_hours * 3600.0

    with open(pid_file, "w", encoding="utf-8") as f:
        f.write(str(os.getpid()))
    log_msg(log_file, max_log_bytes,
            f"WAN Observatory started (pid={os.getpid()}, pps={args.pps}, bipkt_gaps={args.bipkt_gaps or 'off'}, cap={args.max_mb}MB)")

    proc = None
    cur_ping_csv = None
    cur_ip = ""
    cur_nic = "net"
    session_start = 0.0
    last_growth_t = 0.0
    last_size = 0
    last_census_t = 0.0
    stall_streak = 0
    next_connect_t = 0.0

    def stop_probe(reason):
        nonlocal proc, cur_ping_csv
        if proc is not None:
            log_msg(log_file, max_log_bytes, f"Stopping wan_probe ({reason})")
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except Exception:
                proc.kill()
            proc = None
            cur_ping_csv = None

    try:
        while True:
            prune_storage(args.out_dir, max_dir_bytes, log_file, max_log_bytes)
            active_ip = get_active_ip_fast(args.host, args.port)
            nic_tag = get_nic_tag(active_ip) if active_ip else "net"

            if proc is None:
                if time.time() < next_connect_t:
                    time.sleep(5.0)
                    continue
                if active_ip and probe_reachable(args.wan_probe, args.host, args.port, args.obfs):
                    ts = time.strftime("%Y%m%d_%H%M%S")
                    pref = os.path.join(args.out_dir, f"auto_{ts}_{nic_tag}")
                    cur_ping_csv = pref + "_ping.csv"
                    cur_ip, cur_nic = active_ip, nic_tag
                    wp_cmd = [
                        args.wan_probe, "client", args.host, str(args.port), "--obfs", args.obfs,
                        "--pps", str(args.pps), "--bytes", "64", "--dur", "0", "--burst-every", "0",
                        "--out", pref,
                    ]
                    if args.bipkt_gaps:
                        wp_cmd += ["--bipkt-gaps", args.bipkt_gaps]
                    proc = subprocess.Popen(
                        wp_cmd,
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, creationflags=NO_WIN,
                    )
                    session_start = last_growth_t = time.time()
                    last_size = 0
                    log_msg(log_file, max_log_bytes, f"CONNECTED ({nic_tag}) -> {os.path.basename(pref)} (pid={proc.pid})")
                    # Skip multi-socket ECMP census while recovering from rapid stalls.
                    if stall_streak == 0 and args.census_port > 0 and time.time() - last_census_t >= args.census_interval:
                        run_ecmp_census(args.host, args.census_port, nic_tag, active_ip,
                                        census_file, log_file, max_log_bytes)
                        last_census_t = time.time()
                else:
                    time.sleep(5.0)
            else:
                time.sleep(5.0)
                now = time.time()
                if proc.poll() is not None:
                    log_msg(log_file, max_log_bytes, f"wan_probe exited (rc={proc.returncode}), reconnecting")
                    proc = None
                    continue
                if active_ip != cur_ip:
                    stall_streak = 0
                    next_connect_t = 0.0
                    stop_probe(f"NIC/IP changed ({cur_nic} -> {nic_tag})")
                    continue
                if now - session_start >= rotate_s:
                    stop_probe("session rotation")
                    continue
                sz = os.path.getsize(cur_ping_csv) if (cur_ping_csv and os.path.exists(cur_ping_csv)) else 0
                if sz > last_size:
                    last_size = sz
                    last_growth_t = now
                    if stall_streak > 0 and now - session_start >= 60.0:
                        stall_streak = 0
                elif now - last_growth_t >= args.stall_timeout:
                    quick_stall = (now - session_start) < 60.0
                    stop_probe(f"stalled {args.stall_timeout:.0f}s")
                    if quick_stall:
                        stall_streak += 1
                        wait_s = min(300.0, 15.0 * (2 ** min(stall_streak - 1, 5)))
                        next_connect_t = now + wait_s
                        log_msg(log_file, max_log_bytes,
                                f"Quick stall (streak={stall_streak}), backing off {wait_s:.0f}s")
                    continue
                if args.census_port > 0 and now - last_census_t >= args.census_interval:
                    run_ecmp_census(args.host, args.census_port, cur_nic, cur_ip,
                                    census_file, log_file, max_log_bytes)
                    last_census_t = now
    except KeyboardInterrupt:
        stop_probe("KeyboardInterrupt")
    finally:
        stop_probe("daemon exit")


if __name__ == "__main__":
    main()
