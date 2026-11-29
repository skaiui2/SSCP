#!/usr/bin/env bash
# One-click Tier-1 & Tier-2 Artifact Reproduction (Linux / macOS / MSYS2)
# Reproduces:
#   1. Controlled Dynamic Bottleneck traces (Fig. 2b + matched-Wmax ablation)
#   2. Optional 342-run Multi-Topology & Multi-Flow Matrix (Fig. 3 + Table 2)
#   3. Full CSV-to-Table verification (verify_tables.py)
#   4. Vector PDF figure regeneration (build_figures.py)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PAPER_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
REPO_ROOT="${REPO_ROOT:-$(cd "${PAPER_DIR}/../.." && pwd)}"
RUN_MATRIX="${RUN_MATRIX:-0}"   # set RUN_MATRIX=1 to re-run all 342 matrix sims (~90s)

WAN_FLAGS=(
  -O3 -std=c99
  -DMTU=1280 -DCWND_WIN_MAX=2097152 -DRETRANS_GAP_MAX=24
  -DSSCP_ACK_BATCH_MAX=4U -DSSCP_ACK_DELAY_MS=8U
  -DSSCP_SACK_RTX_COOL_ENABLE=1 -DSSCP_RTO_LOSS_RECOVER_ENABLE=1
  -DSSCP_RTT_BASE_EXPIRE_MS=10000U -DSSCP_CWND_MIN_SEGS=8U
  -DSSCP_RTO_INIT=350U -DSSCP_RTO_MAX=1000U -DSSCP_RTO_FAST_BACKOFF=1
)

LIB_SRCS=(
  "${REPO_ROOT}/lib/src/hashmap.c"
  "${REPO_ROOT}/lib/src/link_list.c"
  "${REPO_ROOT}/lib/src/queue.c"
  "${REPO_ROOT}/lib/src/rbtree.c"
)

OUT_DIR="${SCRIPT_DIR}/repro_out_$(date +%Y%m%d_%H%M%S)_$$"
mkdir -p "${OUT_DIR}"
echo "Using fresh output directory: ${OUT_DIR}"

echo "[1/5] Compiling & running Dynamic Bottleneck Responsiveness (~10s)..."
gcc "${WAN_FLAGS[@]}" \
  -I"${REPO_ROOT}" -I"${REPO_ROOT}/lib/include" \
  "${SCRIPT_DIR}/dynamic_bottleneck.c" "${LIB_SRCS[@]}" -lm \
  -o "${OUT_DIR}/dynamic_bottleneck"
(cd "${OUT_DIR}" && ./dynamic_bottleneck)

COMPARE_ARGS=("--repro-dir" "${OUT_DIR}")
if [[ "${RUN_MATRIX}" == "1" ]]; then
  echo "[2/5] Compiling & running full 342-run Multi-Topology/Multi-Flow Matrix (~90s)..."
  gcc "${WAN_FLAGS[@]}" \
    -I"${REPO_ROOT}" -I"${REPO_ROOT}/lib/include" \
    "${SCRIPT_DIR}/multiflow_matrix.c" "${LIB_SRCS[@]}" -lm \
    -o "${OUT_DIR}/multiflow_matrix"
  "${OUT_DIR}/multiflow_matrix" "${OUT_DIR}/virtual-multiflow-matrix-repro.csv"
  COMPARE_ARGS+=("--require-matrix")
else
  echo "[2/5] Skipping 342-run matrix (pass RUN_MATRIX=1 to execute all 342 runs)."
fi

echo "[3/5] Diffing freshly reproduced CSVs against archived data/..."
python3 "${SCRIPT_DIR}/compare_repro.py" "${COMPARE_ARGS[@]}"

echo "[4/5] Verifying all paper tables directly from archived raw CSVs..."
python3 "${PAPER_DIR}/verify_tables.py"

echo "[5/5] Regenerating all 3 vector PDF figures from raw CSVs..."
python3 "${PAPER_DIR}/build_figures.py"

echo "DONE! Fresh simulation outputs in ${OUT_DIR} match archived data/, and all tables/figures verified."
