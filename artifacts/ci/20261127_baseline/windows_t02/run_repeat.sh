#!/usr/bin/env bash
# T02-Windows: repeat-run the three non-green targets to classify deterministic
# vs flaky Windows failures. Run from repo root. Writes under windows_t02/repeat/.
set -u
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
OUT="$ROOT/artifacts/ci/20261127_baseline/windows_t02/repeat"
mkdir -p "$OUT"
cd "$ROOT" || exit 1

run_n() {
  local t=$1 n=$2 i rc log
  for i in $(seq 1 "$n"); do
    log="$OUT/${t}.iter${i}.log"
    timeout 240 "build/test/${t}.exe" --gtest_brief=1 > "$log" 2>&1
    rc=$?
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
    fails=$(grep -cE '^\[  FAILED  \]' "$log")
    printf '%-24s iter=%-2s rc=%s ran=%s passed=%s failed_lines=%s\n' "$t" "$i" "$rc" "${ran:-0}" "${passed:-0}" "$fails"
  done
}

run_n snapshot_state_test 8
echo '---'
run_n chunked_snapshot_test 3
echo '---'
run_n sql_state_machine_test 3
echo "=== DONE $(date '+%F %T') ==="
