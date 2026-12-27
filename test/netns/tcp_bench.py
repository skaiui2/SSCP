#!/usr/bin/env python3
"""Minimal Linux TCP sender/receiver with verified TCP_CONGESTION and CLOCK_MONOTONIC delivery samples."""
import argparse
import json
import socket
import struct
import sys
import time

TCP_CONGESTION = 13
TCP_INFO = 11


def mono_ms():
    return int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1000)


def set_and_verify_cc(sock, cc):
    sock.setsockopt(socket.IPPROTO_TCP, TCP_CONGESTION, cc.encode("ascii"))
    actual = sock.getsockopt(socket.IPPROTO_TCP, TCP_CONGESTION, 32).split(b"\x00", 1)[0].decode("ascii", "replace")
    if actual != cc:
        raise RuntimeError(f"TCP_CONGESTION mismatch: requested={cc}, actual={actual}")


def read_tcp_info(sock):
    try:
        raw = sock.getsockopt(socket.IPPROTO_TCP, TCP_INFO, 192)
        if len(raw) >= 104:
            rtt_us = struct.unpack_from("I", raw, 68)[0]
            total_retrans = struct.unpack_from("I", raw, 100)[0]
            return {"rtt_ms": round(rtt_us / 1000.0, 3), "total_retrans": total_retrans}
    except OSError:
        pass
    return {"rtt_ms": 0.0, "total_retrans": 0}


def run_receiver(port, seconds):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", port))
    srv.listen(4)
    srv.settimeout(seconds + 30)
    conn, _ = srv.accept()
    conn.settimeout(0.5)
    total = 0
    t_start = mono_ms()
    last_sample = t_start
    deadline = t_start + int((seconds + 5) * 1000)
    eof_seen = False
    err = None
    print(f"[B][TCP] sample t_mono_ms={t_start} bytes=0", flush=True)
    try:
        while mono_ms() < deadline:
            try:
                chunk = conn.recv(65536)
            except socket.timeout:
                now = mono_ms()
                if now - last_sample >= 200:
                    print(f"[B][TCP] sample t_mono_ms={now} bytes={total}", flush=True)
                    last_sample = now
                continue
            except OSError as exc:
                err = str(exc)
                break
            if not chunk:
                eof_seen = True
                break
            total += len(chunk)
            now = mono_ms()
            if now - last_sample >= 200:
                print(f"[B][TCP] sample t_mono_ms={now} bytes={total}", flush=True)
                last_sample = now
        now = mono_ms()
        print(f"[B][TCP] sample t_mono_ms={now} bytes={total}", flush=True)
    finally:
        conn.close()
        srv.close()
    elapsed = max((mono_ms() - t_start) / 1000.0, 1e-6)
    min_expected = max(seconds - 1.5, seconds * 0.8)
    if err is not None:
        status = "early_disconnect" if elapsed < min_expected else "error"
        rc = 2 if status == "early_disconnect" else 1
    elif eof_seen and elapsed < min_expected:
        status = "early_disconnect"
        rc = 2
    else:
        status = "success" if total > 0 else "zero_delivery"
        rc = 0
    print(json.dumps({
        "type": "tcp_receiver",
        "bytes": total,
        "seconds": round(elapsed, 3),
        "goodput_mbps": round(total * 8.0 / (elapsed * 1e6), 4),
        "status": status,
        "error": err,
    }), flush=True)
    return rc


def run_sender(host, port, seconds, cc):
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    set_and_verify_cc(sock, cc)
    deadline_conn = time.monotonic() + 10.0
    while True:
        try:
            sock.connect((host, port))
            break
        except OSError:
            if time.monotonic() >= deadline_conn:
                raise
            time.sleep(0.05)
    sock.settimeout(2.0)
    payload = b"\x5a" * 65536
    t0 = time.monotonic()
    sent = 0
    err = None
    while time.monotonic() - t0 < seconds:
        try:
            n = sock.send(payload)
        except socket.timeout:
            continue
        except OSError as exc:
            err = str(exc)
            break
        if n <= 0:
            err = "send returned 0"
            break
        sent += n
    info = read_tcp_info(sock)
    sock.close()
    elapsed = max(time.monotonic() - t0, 1e-6)
    min_expected = max(seconds - 1.5, seconds * 0.8)
    if err is not None:
        status = "early_disconnect" if elapsed < min_expected else "error"
        rc = 2 if status == "early_disconnect" else 1
    elif elapsed < min_expected:
        status = "early_disconnect"
        rc = 2
    else:
        status = "success" if sent > 0 else "zero_delivery"
        rc = 0
    print(json.dumps({
        "type": "tcp_sender",
        "cc": cc,
        "bytes": sent,
        "seconds": round(elapsed, 3),
        "goodput_mbps": round(sent * 8.0 / (elapsed * 1e6), 4),
        "rtt_ms": info["rtt_ms"],
        "total_retrans": info["total_retrans"],
        "status": status,
        "error": err,
    }), flush=True)
    return rc


def main():
    p = argparse.ArgumentParser()
    p.add_argument("role", choices=["A", "B"])
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--seconds", type=int, default=10)
    p.add_argument("--cc", default="cubic")
    args = p.parse_args()
    if args.role == "B":
        sys.exit(run_receiver(args.port, args.seconds))
    sys.exit(run_sender(args.host, args.port, args.seconds, args.cc))


if __name__ == "__main__":
    main()
