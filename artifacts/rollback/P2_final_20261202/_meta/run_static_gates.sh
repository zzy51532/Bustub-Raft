#!/usr/bin/env bash
# P2 最终验证：静态门禁逐项复跑（WSL），证据落 artifacts/rollback/P2_final_20261202/_meta/evidence/gates/
# 用法：bash run_static_gates.sh [tag]   # tag 例如 after（默认）
set -uo pipefail
TAG="${1:-after}"
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
EV="$ROOT/artifacts/rollback/P2_final_20261202/_meta/evidence/gates"
mkdir -p "$EV"
cd "$ROOT" || exit 2
RC_FILE="$EV/static_gates_rc_${TAG}.txt"
: >"$RC_FILE"

run_gate() {
  local name="$1" log="$2"
  shift 2
  local start end rc
  start=$(date +%s)
  "$@" >"$EV/$log" 2>&1
  rc=$?
  end=$(date +%s)
  printf '%-28s rc=%d dur=%ss log=%s\n' "$name" "$rc" "$((end - start))" "$log" | tee -a "$RC_FILE"
  tail -2 "$EV/$log" | sed 's/^/    /' | tee -a "$RC_FILE"
}

run_gate "verify_dir1 --static-only" "verify_dir1_static_${TAG}.log" bash scripts/linux/verify_dir1.sh --static-only
run_gate "verify_phase6 --static-only" "verify_phase6_static_${TAG}.log" bash scripts/linux/verify_phase6.sh --static-only
run_gate "format_check" "format_check_${TAG}.log" bash scripts/linux/format_check.sh
run_gate "code_shape_check" "code_shape_${TAG}.log" bash scripts/readability/code_shape_check.sh --check
run_gate "naming_check" "naming_${TAG}.log" bash scripts/readability/naming_check.sh --check
run_gate "c1_static_gate" "c1_${TAG}.log" bash scripts/readability/c1_static_gate.sh
run_gate "lint_docs" "lint_docs_${TAG}.log" bash scripts/linux/lint_docs.sh
run_gate "check_layers" "check_layers_${TAG}.log" bash scripts/linux/check_layers.sh

echo "=== rc summary ($TAG) ===" | tee -a "$RC_FILE"
grep -c 'rc=0' "$RC_FILE" | sed 's/^/rc0_count=/' | tee -a "$RC_FILE"
echo "STATIC_DONE"
