"""Declarative SSCP-SWEEP-v2 specification loader and Cartesian expander."""
from __future__ import annotations

import hashlib
import itertools
import json
import math
from pathlib import Path
from typing import Any

SPEC_PATH = Path(__file__).with_name("sweep_spec.json")
SSCP_MODE_TO_CC = {"sscp-prob": 0, "sscp-aimd": 1, "sscp-cubic": 2}
CC_NAME_MAP = {0: "PROB", 1: "AIMD", 2: "CUBIC"}


SUPPORTED_SPECS = ("SSCP-SWEEP-v1", "SSCP-SWEEP-v2")


def load_spec(path: Path | None = None) -> dict[str, Any]:
    p = path or SPEC_PATH
    spec = json.loads(p.read_text(encoding="utf-8"))
    if spec.get("spec_version") not in SUPPORTED_SPECS:
        raise ValueError(f"Unsupported spec_version: {spec.get('spec_version')}")
    return spec


def _resolve_ref(spec: dict[str, Any], value: Any) -> Any:
    if isinstance(value, str) and value.startswith("@"):
        node: Any = spec
        for part in value[1:].split("."):
            node = node[part]
        return node
    return value


def _as_list(spec: dict[str, Any], value: Any, default: Any) -> list[Any]:
    val = default if value is None else _resolve_ref(spec, value)
    if isinstance(val, list):
        return val
    return [val]


def parse_queue_token(token: str, mbps: float, max_rtt_ms: int, unit_bytes: int = 1500) -> tuple[str, int, int, float]:
    """Return (qmode, queue_pkts, policer_burst, qbdp)."""
    kind, raw = token.split(":", 1)
    bdp_bytes = (mbps * 1e6 / 8.0) * (max_rtt_ms / 1000.0)
    bdp_pkts = bdp_bytes / float(unit_bytes)
    if kind == "policer":
        return ("policer", 0, int(raw), 0.0)
    if kind == "pkts":
        pkts = max(4, int(raw))
        return ("droptail", pkts, 0, round(pkts / max(bdp_pkts, 1e-6), 3))
    qbdp = float(raw)
    pkts = max(4, int(math.floor(bdp_pkts * qbdp + 0.5)))
    qmode = {"dt": "droptail", "fqcodel": "fqcodel", "pie": "pie"}[kind]
    return (qmode, pkts, 0, qbdp)


def canonical_case_id(case: dict[str, Any]) -> str:
    stable = {k: case[k] for k in sorted(case) if k not in ("id", "scenario")}
    blob = json.dumps(stable, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(blob).hexdigest()[:20]


def expand_profile(
    spec: dict[str, Any],
    profile: str,
    *,
    backend: str = "ns3",
    allowed_modes: set[str] | None = None,
    has_kcp: bool = True,
) -> list[dict[str, Any]]:
    if profile not in spec["profiles"]:
        raise ValueError(f"Unknown profile '{profile}'. Available: {sorted(spec['profiles'])}")

    defaults = spec["defaults"]
    unit_bytes = int(defaults.get("queue_unit_bytes", 1500))
    dedup_zero = bool(defaults.get("dedup_zero_loss_seed", True))
    seen: dict[str, dict[str, Any]] = {}

    for block in spec["profiles"][profile]:
        matrix = block["matrix"]
        scenario = block["scenario"]

        if "pairs" in block:
            pair_list = [tuple(p) for p in _as_list(spec, block["pairs"], [])]
        else:
            protos = _as_list(spec, block.get("protocols"), spec["W"]["P"])
            pair_list = [(m, "none") for m in protos]

        mbps_list = _as_list(spec, block.get("mbps"), [50])
        delay_list = _as_list(spec, block.get("delay_ms"), [50])
        delay2_list = _as_list(spec, block.get("delay2_ms"), [0])
        q_list = _as_list(spec, block.get("q"), ["dt:1.0"])
        flows_list = _as_list(spec, block.get("flows"), [1])
        loss_list = _as_list(spec, block.get("loss_pct"), [0])
        ge_list = _as_list(spec, block.get("ge_loss_pct"), [0])
        ge_burst_ms = float(block.get("ge_burst_ms", 20))
        jitter_mode = str(block.get("jitter_mode", "none"))
        jitter_ms_list = _as_list(spec, block.get("jitter_ms"), [0])
        po_list = _as_list(spec, block.get("preserve_order"), [0])
        sine_list = _as_list(spec, block.get("sine_period_s"), [0])
        sine_alpha = float(block.get("sine_alpha", 0.5))
        sine_cycles = int(block.get("sine_cycles", 8))
        sine_warm_cycles = int(block.get("sine_warmup_cycles", 2))
        bw_schedule = str(block.get("bw_schedule", ""))
        stagger_ms = int(block.get("stagger_ms", 0))
        seeds_all = [int(s) for s in _as_list(spec, block.get("seeds"), [1])]
        rev_mbps_cfg = block.get("rev_mbps")
        rev_sym_loss = bool(block.get("rev_sym_loss", False))

        for (
            (mode, mode2),
            mbps,
            d_ms,
            d2_ms,
            q_tok,
            flows,
            loss_pct,
            ge_pct,
            j_ms,
            po,
            sine_p,
        ) in itertools.product(
            pair_list,
            mbps_list,
            delay_list,
            delay2_list,
            q_list,
            flows_list,
            loss_list,
            ge_list,
            jitter_ms_list,
            po_list,
            sine_list,
        ):
            if not has_kcp and (mode.startswith("kcp-") or mode2.startswith("kcp-")):
                continue
            if allowed_modes is not None:
                if mode not in allowed_modes:
                    continue
                if mode2 != "none" and mode2 not in allowed_modes:
                    continue
            if backend == "virtual" and (mode not in SSCP_MODE_TO_CC or mode2 != "none"):
                continue

            rtt = int(2 * d_ms)
            rtt2 = int(2 * d2_ms) if d2_ms else 0
            max_rtt = max(rtt, rtt2)
            qmode, q_pkts, policer_burst, qbdp = parse_queue_token(q_tok, float(mbps), max_rtt, unit_bytes)
            if backend == "virtual" and qmode in ("fqcodel", "pie"):
                continue

            if sine_p > 0:
                duration_s = int(math.ceil(sine_cycles * float(sine_p)))
                steady_s = int(math.ceil(sine_warm_cycles * float(sine_p)))
            else:
                duration_s = int(block.get("duration_s", max(45, int(math.ceil(250 * max_rtt / 1000.0)))))
                steady_s = int(block.get("steady_s", max(15, duration_s // 3)))

            rev_mbps = int(rev_mbps_cfg) if rev_mbps_cfg is not None else int(mbps)
            loss_ppm = int(round(float(loss_pct) * 10000))
            ge_ppm = int(round(float(ge_pct) * 10000))
            rev_loss_ppm = loss_ppm if rev_sym_loss else 0

            has_rng = (loss_ppm > 0) or (ge_ppm > 0) or (rev_loss_ppm > 0) or (jitter_mode != "none" and float(j_ms) > 0)
            seeds = seeds_all if (has_rng or not dedup_zero) else seeds_all[:1]

            for seed in seeds:
                case = {
                    "matrix": matrix,
                    "scenario": scenario,
                    "mode": mode,
                    "mode2": mode2,
                    "flows": int(flows),
                    "mbps": int(mbps),
                    "rev_mbps": rev_mbps,
                    "delay_ms": int(d_ms),
                    "rtt": rtt,
                    "rtt2": rtt2,
                    "qmode": qmode,
                    "q_token": q_tok,
                    "queue_pkts": q_pkts,
                    "qbdp": qbdp,
                    "policer_burst": policer_burst,
                    "loss_ppm": loss_ppm,
                    "ge_loss_ppm": ge_ppm,
                    "ge_burst_ms": ge_burst_ms if ge_ppm > 0 else 0.0,
                    "rev_loss_ppm": rev_loss_ppm,
                    "jitter_mode": jitter_mode if float(j_ms) > 0 else "none",
                    "jitter_ms": float(j_ms) if jitter_mode != "none" else 0.0,
                    "preserve_order": int(po) if (jitter_mode != "none" and float(j_ms) > 0) else 0,
                    "sine_period_s": float(sine_p),
                    "sine_alpha": sine_alpha if float(sine_p) > 0 else 0.0,
                    "bw_schedule": bw_schedule,
                    "stagger_ms": stagger_ms,
                    "duration_s": duration_s,
                    "steady_s": steady_s,
                    "seed": int(seed),
                }
                cid = canonical_case_id(case)
                if cid not in seen:
                    case["id"] = cid
                    seen[cid] = case

    return list(seen.values())


def shard_cases(cases: list[dict[str, Any]], shard_index: int, shard_count: int) -> list[dict[str, Any]]:
    if shard_count < 1 or not (0 <= shard_index < shard_count):
        raise ValueError(f"Invalid shard {shard_index}/{shard_count}")
    # Order heavy cases first then round-robin distribute across shards for even wall-clock balance.
    def weight(c: dict[str, Any]) -> tuple[int, int, str]:
        cost = c["flows"] * c["mbps"] * c["duration_s"]
        return (-cost, -c["flows"], c["id"])

    ordered = sorted(cases, key=weight)
    return ordered[shard_index::shard_count]


if __name__ == "__main__":
    import argparse

    ap = argparse.ArgumentParser(description="Inspect SSCP-SWEEP-v1 expanded profiles.")
    ap.add_argument("--spec", type=Path, default=SPEC_PATH)
    ap.add_argument("--profile", default="ns3_quick")
    ap.add_argument("--backend", choices=("ns3", "virtual"), default="ns3")
    ap.add_argument("--no-kcp", action="store_true")
    args = ap.parse_args()
    spec = load_spec(args.spec)
    items = expand_profile(spec, args.profile, backend=args.backend, has_kcp=not args.no_kcp)
    by_m: dict[str, int] = {}
    for it in items:
        by_m[it["matrix"]] = by_m.get(it["matrix"], 0) + 1
    print(f"spec={spec['spec_version']} profile={args.profile} backend={args.backend} total={len(items)} breakdown={by_m}")
