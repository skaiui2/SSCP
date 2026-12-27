#!/usr/bin/env python3
"""Verify bit-for-bit deterministic event replay against live simulation."""
import json
import subprocess
import sys
from pathlib import Path

COMPARE_KEYS = (
    "success", "accepted_bytes", "received_bytes",
    "checksum_a", "checksum_b", "simulated_ticks",
    "timeouts", "timeouts_a", "timeouts_b",
    "retrans_packets", "packets", "wire_tx_bytes",
)

CASES = (
    ("single_loss", ["--bytes", "2097152", "--loss-ppm", "5000", "--seed", "7"]),
    ("mf4_loss", ["--flows", "4", "--cc", "0", "--seconds", "2",
                  "--mbps", "100", "--delay-ms", "25", "--queue-packets", "100",
                  "--loss-ppm", "10000", "--seed", "7"]),
)


def check_case(exe, work, name, extra_args):
    rec_dir = work / f"{name}_rec"
    rep_dir = work / f"{name}_rep"
    rec_dir.mkdir(parents=True, exist_ok=True)
    rep_dir.mkdir(parents=True, exist_ok=True)
    rec_bin = work / f"{name}.repro"

    subprocess.run([str(exe)] + extra_args + ["--record-events", str(rec_bin), "--trace-dir", str(rec_dir)],
                   cwd=rec_dir, check=True)
    subprocess.run([str(exe)] + extra_args + ["--replay-events", str(rec_bin), "--trace-dir", str(rep_dir)],
                   cwd=rep_dir, check=True)

    for fname in ("packets.csv", "state.csv", "delivery.csv"):
        a = (rec_dir / fname).read_bytes()
        b = (rep_dir / fname).read_bytes()
        if a != b:
            raise AssertionError(f"[{name}] {fname} mismatch: rec={len(a)}B rep={len(b)}B")

    sa = json.loads((rec_dir / "summary.json").read_text(encoding="utf-8"))
    sb = json.loads((rep_dir / "summary.json").read_text(encoding="utf-8"))
    for k in COMPARE_KEYS:
        if sa.get(k) != sb.get(k):
            raise AssertionError(f"[{name}] summary.{k} mismatch: rec={sa.get(k)} rep={sb.get(k)}")
    print(f"PASS replay {name}: ticks={sa['simulated_ticks']} pkts={sa['packets']} "
          f"retrans={sa['retrans_packets']} rto={sa['timeouts']}")


def check_corrupt(exe, work, rec_bin, extra_args):
    raw = rec_bin.read_bytes()
    bad_dir = work / "corrupt_rep"
    bad_dir.mkdir(parents=True, exist_ok=True)
    # 1. Partial header right after 4-byte magic (10 bytes < sizeof(vnet_rec_hdr)=24)
    trunc_hdr = work / "trunc_hdr.repro"
    trunc_hdr.write_bytes(raw[:14])
    r1 = subprocess.run([str(exe)] + extra_args + ["--replay-events", str(trunc_hdr)],
                        cwd=bad_dir, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if r1.returncode == 0:
        raise AssertionError("truncated replay header unexpectedly passed")
    # 2. Trailing partial header at end of a real recording (+7 garbage bytes)
    tail_hdr = work / "tail_hdr.repro"
    tail_hdr.write_bytes(raw + b"\x01\x02\x03\x04\x05\x06\x07")
    r2 = subprocess.run([str(exe)] + extra_args + ["--replay-events", str(tail_hdr)],
                        cwd=bad_dir, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if r2.returncode == 0:
        raise AssertionError("trailing partial replay header unexpectedly passed")
    # 3. Corrupted kind byte in first record header (offset 4 + 15)
    bad_kind = bytearray(raw)
    bad_kind[4 + 15] = 0xFF
    bad_kind_bin = work / "bad_kind.repro"
    bad_kind_bin.write_bytes(bad_kind)
    r3 = subprocess.run([str(exe)] + extra_args + ["--replay-events", str(bad_kind_bin)],
                        cwd=bad_dir, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if r3.returncode == 0:
        raise AssertionError("corrupted replay record kind unexpectedly passed")
    print("PASS replay corruption guards (trunc_hdr, tail_hdr, bad_kind)")


def main():
    if len(sys.argv) < 3:
        sys.exit("usage: check_replay.py <sscp_virtual> <work_dir>")
    exe = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]).resolve()
    for name, args in CASES:
        check_case(exe, work, name, args)
    check_corrupt(exe, work, work / "mf4_loss.repro", CASES[1][1])


if __name__ == "__main__":
    main()
