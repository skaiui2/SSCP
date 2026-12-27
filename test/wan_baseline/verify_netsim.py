#!/usr/bin/env python3
"""
verify_netsim.py — Zero-dependency self-verification suite for netsim.h and v2 WAN traces.

Compiles netsim_probe.c and verifies 8 mathematical, physical, and trace invariants:
  T1: Bit-for-bit reproducibility & directional RNG isolation
  T2: Bernoulli i.i.d. mean, geometric run-length PMF, flat P(L(t+d)|L(t))
  T3: Continuous-Time 2-State Gilbert-Elliott closed-form analytical curve
  T4: CTMC-GE rate invariance across 1..100 Mbps & linear outage packet scaling
  T5: DropTail FIFO queueing physics (goodput, drop rate, queue depth)
  T6: Zero-buffer Token Bucket Policer physics (q_max=0, burst allowance, drop rate)
  T7: Mahimahi delivery-opportunity step-capacity tracking
  T8: Real v2 trace hygiene (R43 direction split, R44 i.i.d. anti-blackout, R25 delay interp)
"""
import argparse
import hashlib
import math
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TRACES = HERE / "traces"


def find_cc():
    for cand in [
        os.environ.get("CC"),
        "gcc",
        "clang",
        "cc",
        r"C:\Program Files\JetBrains\CLion 2024.1.5\bin\mingw\bin\gcc.exe",
    ]:
        if not cand:
            continue
        found = shutil.which(cand) or (cand if os.path.exists(cand) else None)
        if found:
            return found
    raise RuntimeError("No C compiler (gcc/clang) found in PATH")


def build_probe(out_dir: Path) -> Path:
    cc = find_cc()
    ext = ".exe" if platform.system() == "Windows" else ""
    exe = out_dir / f"netsim_probe{ext}"
    sim_dir = HERE.parent / "sim"
    cmd = [
        cc, "-std=gnu99", "-O3", "-Wall", "-Wextra", "-Werror",
        "-Wdeclaration-after-statement",
        f"-I{sim_dir}",
        str(HERE / "netsim_probe.c"),
        str(sim_dir / "trace.c"),
        str(sim_dir / "netlink.c"),
        "-lm", "-o", str(exe),
    ]
    env = os.environ.copy()
    if platform.system() == "Windows":
        env["PATH"] = str(Path(cc).parent) + os.pathsep + env.get("PATH", "")
    subprocess.run(cmd, env=env, check=True)
    return exe


def run_probe(exe: Path, args):
    res = subprocess.run([str(exe)] + [str(a) for a in args],
                         capture_output=True, text=True, check=True)
    line = res.stdout.strip().splitlines()[-1]
    kv = {}
    for tok in line.split()[1:]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            try:
                kv[k] = float(v)
            except ValueError:
                kv[k] = v
    return kv


def cond_loss(bits: bytes, dt_ms: float, lags_ms):
    n = len(bits)
    out = []
    for d in lags_ms:
        k = max(1, int(round(d / dt_ms)))
        if k >= n:
            out.append(None)
            continue
        n11 = 0
        n1 = 0
        for i in range(n - k):
            if bits[i]:
                n1 += 1
                if bits[i + k]:
                    n11 += 1
        out.append((n11 / n1) if n1 > 0 else None)
    return out


def run_lengths(bits: bytes):
    runs = []
    cur = 0
    for b in bits:
        if b:
            cur += 1
        elif cur:
            runs.append(cur)
            cur = 0
    if cur:
        runs.append(cur)
    return runs


def ctmc_ge_exact(lags_ms, p_bar, tau_b, p_b, p_g):
    pi_b = (p_bar - p_g) / (p_b - p_g)
    tau_g = tau_b * (1.0 - pi_b) / pi_b
    lam = (1.0 / tau_b) + (1.0 / tau_g)
    amp = (pi_b * (1.0 - pi_b) * (p_b - p_g) ** 2) / p_bar
    return [p_bar + amp * math.exp(-d * lam) for d in lags_ms]


def linear_r2(xs, ys):
    mx = sum(xs) / len(xs)
    my = sum(ys) / len(ys)
    num = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    dx = sum((x - mx) ** 2 for x in xs)
    dy = sum((y - my) ** 2 for y in ys)
    if dx <= 0 or dy <= 0:
        return 0.0
    r = num / math.sqrt(dx * dy)
    return r * r


def main():
    ap = argparse.ArgumentParser(description="Verify netsim.h math, physics, and v2 traces")
    ap.add_argument("--work-dir", default="", help="Optional temp directory (default: auto tempdir)")
    args = ap.parse_args()

    tmp_ctx = None
    if args.work_dir:
        work = Path(args.work_dir)
        work.mkdir(parents=True, exist_ok=True)
    else:
        tmp_ctx = tempfile.TemporaryDirectory(prefix="sscp_netsim_")
        work = Path(tmp_ctx.name)

    try:
        exe = build_probe(work)
        failures = 0

        def check(tid, name, ok, detail):
            nonlocal failures
            tag = "PASS" if ok else "FAIL"
            print(f"[{tag}] {tid} {name}: {detail}")
            if not ok:
                failures += 1

        # T1: Bit-for-bit reproducibility & directional RNG isolation
        b1, b2 = work / "t1a.bin", work / "t1b.bin"
        run_probe(exe, ["trace", TRACES / "R44_office_wifi_iid14pct.csv", 0, 0, 0.85, 0.01, 40, 20, b1, 1])
        run_probe(exe, ["trace", TRACES / "R44_office_wifi_iid14pct.csv", 0, 0, 0.85, 0.01, 40, 20, b2, 1])
        h1 = hashlib.sha256(b1.read_bytes()).hexdigest()
        h2 = hashlib.sha256(b2.read_bytes()).hexdigest()

        b3, b4 = work / "t1c.bin", work / "t1d.bin"
        run_probe(exe, ["trace", TRACES / "R43_office_wifi_ul_burst.csv", 0, 0, 0.85, 0.01, 40, 20, b3, 1])
        run_probe(exe, ["trace", TRACES / "R43_office_wifi_ul_burst.csv", 0, 0, 0.85, 0.01, 40, 20, b4, 10])
        h3 = hashlib.sha256(b3.read_bytes()).hexdigest()
        h4 = hashlib.sha256(b4.read_bytes()).hexdigest()
        check("T1", "Reproducibility & Dir-RNG Isolation", h1 == h2 and h3 == h4,
              f"repeat={h1==h2} ({h1[:10]}), dir_iso={h3==h4} ({h3[:10]})")

        # T2: Bernoulli i.i.d.
        lags_u = [0.24, 1.0, 5.0, 20.0, 50.0]
        t2_ok = True
        t2_parts = []
        for p_true in (0.05, 0.14, 0.50):
            bp = work / f"t2_{int(p_true*100)}.bin"
            kv = run_probe(exe, ["synth", p_true, 0.0, 0.85, 0.01, 40.0, 30.0, "0xA1B2C3D4E5F60708", bp])
            bits = bp.read_bytes()
            n = len(bits)
            p_hat = sum(bits) / n
            z = abs(p_hat - p_true) / math.sqrt(p_true * (1.0 - p_true) / n)
            curve = cond_loss(bits, kv["dt_ms"], lags_u)
            flat_err = max(abs(c - p_true) for c in curve if c is not None)
            runs = run_lengths(bits)
            geom_err = max(
                abs(sum(1 for r in runs if r == k) / len(runs) - (1.0 - p_true) * (p_true ** (k - 1)))
                for k in range(1, 6)
            )
            t2_ok = t2_ok and (z < 3.5) and (flat_err < 0.018) and (geom_err < 0.015)
            t2_parts.append(f"p={p_true:.2f}:{p_hat:.4f}(flat={flat_err:.4f})")
        check("T2", "Bernoulli i.i.d. Statistics", t2_ok, ", ".join(t2_parts))

        # T3: CTMC-GE closed-form analytical verification
        p_bar_ge, tau_b_ge, p_b_ge, p_g_ge = 0.12, 12.0, 0.85, 0.01
        bp_ge = work / "t3_ge.bin"
        kv_ge = run_probe(exe, ["synth", p_bar_ge, tau_b_ge, p_b_ge, p_g_ge, 40.0, 90.0, "0x1122334455667788", bp_ge])
        bits_ge = bp_ge.read_bytes()
        p_hat_ge = sum(bits_ge) / len(bits_ge)
        lags_ge = [0.24, 1.0, 2.0, 5.0, 10.0, 20.0, 50.0, 100.0]
        emp_ge = cond_loss(bits_ge, kv_ge["dt_ms"], lags_ge)
        theo_ge = ctmc_ge_exact(lags_ge, p_bar_ge, tau_b_ge, p_b_ge, p_g_ge)
        rmse_ge = math.sqrt(sum((a - b) ** 2 for a, b in zip(emp_ge, theo_ge)) / len(lags_ge))
        check("T3", "CTMC-GE Closed-Form Analytical Curve",
              abs(p_hat_ge - p_bar_ge) < 0.012 and rmse_ge < 0.025,
              f"p_hat={p_hat_ge:.4f} (target {p_bar_ge:.2f}), RMSE={rmse_ge:.4f}")

        # T4: Rate invariance (1..100 Mbps)
        rates = [1.0, 10.0, 20.0, 40.0, 100.0]
        ri_means = []
        ri_out_runs = []
        ri_10ms = []
        for r in rates:
            dur = 200.0 if r <= 2.0 else (80.0 if r <= 20.0 else 40.0)
            bp = work / f"t4_r{int(r)}.bin"
            kv = run_probe(exe, ["synth", p_bar_ge, tau_b_ge, p_b_ge, p_g_ge, r, dur, "0x5566778899AABBCC", bp])
            bits = bp.read_bytes()
            ri_means.append(sum(bits) / len(bits))
            if r >= 10.0:
                ri_10ms.append(cond_loss(bits, kv["dt_ms"], [10.0])[0])

            bp_out = work / f"t4_out{int(r)}.bin"
            run_probe(exe, ["synth", 0.12, 12.0, 1.0, 0.0, r, dur, "0x5566778899AABBCC", bp_out])
            runs_out = run_lengths(bp_out.read_bytes())
            ri_out_runs.append(sum(runs_out) / len(runs_out))

        loss_spread = max(ri_means) - min(ri_means)
        c10_spread = max(ri_10ms) - min(ri_10ms)
        r2 = linear_r2(rates, ri_out_runs)
        check("T4", "CTMC-GE Rate-Invariance (1..100 Mbps)",
              loss_spread < 0.025 and c10_spread < 0.04 and r2 > 0.995,
              f"loss_spread={loss_spread:.4f}, P(L+10ms|L)_spread={c10_spread:.4f}, R2={r2:.5f}")

        # T5: DropTail FIFO
        f_under = run_probe(exe, ["fifo", 100.0, 50.0, 80.0, 10.0])
        f_over = run_probe(exe, ["fifo", 100.0, 50.0, 150.0, 10.0])
        t5_ok = (
            f_under["q_drops"] == 0 and abs(f_under["goodput"] - 80.0) < 0.5
            and abs(f_over["goodput"] - 100.0) < 0.6
            and abs(f_over["drop_rate"] - (1.0 - 100.0 / 150.0)) < 0.008
            and abs(f_over["q_avg"] - 50.0) < 1.5
        )
        check("T5", "DropTail FIFO Physics", t5_ok,
              f"80M->{f_under['goodput']:.2f}M (qdrops=0), 150M->{f_over['goodput']:.2f}M drop={f_over['drop_rate']:.4f} q={f_over['q_avg']:.2f}ms")

        # T6: Token Bucket Policer
        p_under = run_probe(exe, ["policer", 30.0, 32.0, 20.0, 10.0])
        p_over = run_probe(exe, ["policer", 30.0, 32.0, 60.0, 10.0])
        t6_ok = (
            p_under["drop_rate"] == 0.0 and p_over["q_max"] < 1e-6
            and abs(p_over["goodput"] - 30.0) < 0.4
            and abs(p_over["drop_rate"] - 0.5) < 0.008
            and p_over["first_drop_pkt"] >= 32
        )
        check("T6", "Token Bucket Policer Physics", t6_ok,
              f"q_max={p_over['q_max']:.4f}ms, 60M->{p_over['goodput']:.2f}M drop={p_over['drop_rate']:.4f}")

        # T7: Mahimahi step replay
        kv_mm = run_probe(exe, ["mahimahi", 50.0, 80.0, 30.0])
        m1 = sum(kv_mm[f"s{s}"] for s in range(2, 9)) / 7.0
        m2 = sum(kv_mm[f"s{s}"] for s in range(12, 19)) / 7.0
        m3 = sum(kv_mm[f"s{s}"] for s in range(22, 29)) / 7.0
        check("T7", "Mahimahi Delivery-Opportunity Replay",
              abs(m1 - 20.0) < 0.6 and abs(m2 - 60.0) < 0.6 and abs(m3 - 10.0) < 0.6,
              f"20M->{m1:.2f}M, 60M->{m2:.2f}M, 10M->{m3:.2f}M")

        # T8: Real v2 traces (R43 direction split, R44 i.i.d. anti-blackout, R08 CTMC-GE header)
        kv_r43 = run_probe(exe, ["trace", TRACES / "R43_office_wifi_ul_burst.csv", 0, 0, 0.85, 0.01, 40, 120, "-", 1])
        b_r44 = work / "t8_r44.bin"
        kv_r44 = run_probe(exe, ["trace", TRACES / "R44_office_wifi_iid14pct.csv", 0, 0, 0.85, 0.01, 40, 60, b_r44, 1])
        r44_1ms = cond_loss(b_r44.read_bytes(), kv_r44["dt_ms"], [1.0])[0]
        b_r08 = work / "t8_r08.bin"
        kv_r08 = run_probe(exe, ["trace", TRACES / "R08_office_wifi_peak.csv", 0, 0, 0.85, 0.01, 40, 60, b_r08, 1])
        r08_1ms = cond_loss(b_r08.read_bytes(), kv_r08["dt_ms"], [1.0])[0]
        t8_ok = (
            kv_r43["dn_loss"] < 0.006 and 0.035 < kv_r43["up_loss"] < 0.065
            and r44_1ms < 0.16 and r08_1ms > 0.65
        )
        check("T8", "Real v2 Traces (R43 split, R44 i.i.d., R08 CTMC-GE)", t8_ok,
              f"R43 dn/up={kv_r43['dn_loss']*100:.2f}%/{kv_r43['up_loss']*100:.2f}%, R44@1ms={r44_1ms*100:.1f}%, R08@1ms={r08_1ms*100:.1f}%")

        # T9: Outer wan_bench clamps zero-order-hold downward delay steps to preserve per-flow FIFO
        from run_wan_baseline import build_bench, parse_kv
        bench_exe = build_bench(work, tick_scale=1000)
        step_trace = work / "t9_zoh_step_v2.csv"
        trace_lines = ["# v2 synthetic delay-step trace seed=0x12345678\n", "t_ms,dn_ms,up_ms,p_dn,p_up,blk_dn,blk_up\n"]
        for step in range(40):
            t_ms = step * 50.0
            # Alternating 140 ms -> 30 ms delay steps would fabricate reordering without per-flow FIFO clamp
            dn_d = 140.0 if (step % 2 == 0) else 30.0
            trace_lines.append(f"{t_ms:.1f},{dn_d:.1f},40.0,0.0,0.0,0,0\n")
        step_trace.write_text("".join(trace_lines), encoding="utf-8")
        t9_res = subprocess.run(
            [str(bench_exe), "single", str(step_trace), "3", "50", "aimd"],
            capture_output=True, text=True, check=True,
        )
        t9_kv = {}
        for line in t9_res.stdout.splitlines():
            if line.startswith("RESULT "):
                t9_kv = parse_kv(line)
                break
        t9_clamped = int(t9_kv.get("fifo_clamped", 0))
        t9_gp = float(t9_kv.get("goodput_mbps", 0.0))
        t9_qdrops = int(t9_kv.get("qdrops", 0))
        check("T9", "Outer wan_bench Per-Flow FIFO Clamps ZOH Delay Steps",
              t9_clamped > 0 and t9_gp > 0.0 and t9_qdrops == 0,
              f"fifo_clamped={t9_clamped}, aimd_goodput={t9_gp:.2f}M, qdrops={t9_qdrops}")

        # T10: Continuous random jitter (uniform & exponential) + per-flow FIFO toggle
        ju = run_probe(exe, ["jitter", "uniform", 20.0, 0, 50000, "12345678"])
        je = run_probe(exe, ["jitter", "exp", 15.0, 0, 50000, "12345678"])
        jf = run_probe(exe, ["jitter", "exp", 15.0, 1, 50000, "12345678"])
        t10_ok = (
            9.7 <= ju["mean_ms"] <= 10.3 and ju["min_ms"] >= 0.0
            and ju["max_ms"] <= 20.001 and ju["ooo"] > 0
            and 14.5 <= je["mean_ms"] <= 15.5 and je["min_ms"] >= 0.0
            and je["p95_ms"] > 40.0 and je["ooo"] > 0
            and jf["ooo"] == 0 and jf["fifo_clamped"] > 0
        )
        check("T10", "Continuous Random Jitter (Uniform/Exp) & Per-Flow FIFO Toggle", t10_ok,
              f"uni_mean={ju['mean_ms']:.2f}ms(max={ju['max_ms']:.2f},ooo={int(ju['ooo'])}), "
              f"exp_mean={je['mean_ms']:.2f}ms(p95={je['p95_ms']:.1f}), "
              f"fifo_ooo={int(jf['ooo'])}(clamped={int(jf['fifo_clamped'])})")

        # T11: Piecewise time-varying B(t) (Sec 5.2 80ms overflow + 3-step + >1024-period wrap)
        bd = run_probe(exe, ["bwstep", "drop52"])
        bs = run_probe(exe, ["bwstep", "step3"])
        bp = run_probe(exe, ["bwstep", "periodic"])
        b1 = sum(bs[f"s{s}"] for s in range(2, 9)) / 7.0
        b2 = sum(bs[f"s{s}"] for s in range(12, 19)) / 7.0
        b3 = sum(bs[f"s{s}"] for s in range(22, 29)) / 7.0
        t11_ok = (
            78.0 <= bd["first_drop_ms"] <= 82.0 and abs(bd["ss_mbps"] - 20.0) < 0.4
            and bd["q_drops"] > 0
            and abs(b1 - 20.0) < 0.6 and abs(b2 - 60.0) < 0.6 and abs(b3 - 10.0) < 0.6
            and int(bp["rc1"]) == 0 and abs(bp["ser1_ms"] - 1168.0) < 0.01
            and int(bp["rc2"]) == 0 and abs(bp["ser2_ms"] - 1167.5) < 0.01
        )
        check("T11", "Piecewise Time-Varying B(t) Integral Conservation", t11_ok,
              f"drop52={bd['first_drop_ms']:.1f}ms(ss={bd['ss_mbps']:.2f}M), "
              f"step3={b1:.2f}M/{b2:.2f}M/{b3:.2f}M, "
              f"per={bp['ser1_ms']:.1f}ms/{bp['ser2_ms']:.1f}ms")

        print(f"\n[verify_netsim] {11 - failures}/11 PASSED")
        return 1 if failures else 0
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


if __name__ == "__main__":
    sys.exit(main())
