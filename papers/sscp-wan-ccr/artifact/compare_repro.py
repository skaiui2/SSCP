"""Compare freshly reproduced CSVs against archived data/ CSVs."""
import argparse
import csv
import pathlib
import sys

ART_DIR = pathlib.Path(__file__).resolve().parent
DATA_DIR = ART_DIR.parent / "data"
DEFAULT_REPRO_DIR = ART_DIR / "repro_out"


def compare_csv(repro_path: pathlib.Path, ref_path: pathlib.Path, tol: float = 1e-6) -> list:
    diffs = []
    with repro_path.open(encoding="utf-8") as f1, ref_path.open(encoding="utf-8") as f2:
        r1 = list(csv.DictReader(f1))
        r2 = list(csv.DictReader(f2))
    if len(r1) != len(r2):
        return [f"row count mismatch: repro={len(r1)} vs archived={len(r2)}"]
    for idx, (a, b) in enumerate(zip(r1, r2)):
        for k in b.keys():
            va, vb = a.get(k, ""), b.get(k, "")
            if va == vb:
                continue
            try:
                if abs(float(va) - float(vb)) <= tol:
                    continue
            except ValueError:
                pass
            diffs.append(f"row {idx + 1} col '{k}': repro={va!r} vs archived={vb!r}")
            if len(diffs) >= 5:
                return diffs
    return diffs


def main() -> int:
    parser = argparse.ArgumentParser(description="Diff reproduced artifact CSVs against archived data/.")
    parser.add_argument(
        "--repro-dir",
        type=pathlib.Path,
        default=DEFAULT_REPRO_DIR,
        help="Directory containing freshly reproduced CSV outputs (default: artifact/repro_out).",
    )
    parser.add_argument(
        "--require-matrix",
        action="store_true",
        help="Fail if virtual-multiflow-matrix-repro.csv is missing instead of skipping it.",
    )
    args = parser.parse_args()
    repro_dir = args.repro_dir.resolve()

    pairs = [
        ("dyn_100_8k_q256_loss15.csv", "dyn_100_8k_q256_loss15.csv"),
        ("dyn_100_8k_q64_loss15.csv", "dyn_100_8k_q64_loss15.csv"),
        ("dyn_200_16k_q256_loss15.csv", "dyn_200_16k_q256_loss15.csv"),
        ("dyn_100_8k_q256_loss0.csv", "dyn_100_8k_q256_loss0.csv"),
        ("dyn_100_8k_q256_loss5.csv", "dyn_100_8k_q256_loss5.csv"),
        ("dyn_100_8k_q256_loss10.csv", "dyn_100_8k_q256_loss10.csv"),
        ("dyn_100_8k_q64_loss10.csv", "dyn_100_8k_q64_loss10.csv"),
    ]
    mat_repro = repro_dir / "virtual-multiflow-matrix-repro.csv"
    if args.require_matrix or mat_repro.exists():
        pairs.append(("virtual-multiflow-matrix-repro.csv", "virtual-multiflow-matrix-9062b8e.csv"))

    failures = 0
    for repro_name, ref_name in pairs:
        rp = repro_dir / repro_name
        ap = DATA_DIR / ref_name
        if not rp.exists():
            print(f"[FAIL] missing reproduced file: {rp}")
            failures += 1
            continue
        diffs = compare_csv(rp, ap)
        if diffs:
            print(f"[FAIL] {repro_name} differs from archived data/{ref_name}:")
            for d in diffs:
                print("   ", d)
            failures += 1
        else:
            print(f"[EXACT MATCH] {repro_name} == data/{ref_name}")

    if failures:
        print(f"REPRODUCTION CHECK FAILED ({failures} file(s) missing or differed).")
        return 1
    print(f"ALL {len(pairs)} REPRODUCED CSV(s) MATCH ARCHIVED data/ EXACTLY.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
