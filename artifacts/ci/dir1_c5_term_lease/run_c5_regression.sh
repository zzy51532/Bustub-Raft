#!/usr/bin/env bash
# 方向一 C5（term / vote / lease 安全）扩展回归：受影响模块的既有 target。
# 用法： bash artifacts/ci/dir1_c5_term_lease/run_c5_regression.sh
set -u

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
BUILD="${BUILD_DIR:-$ROOT/build-linux}"
OUT="$(cd "$(dirname "$0")" && pwd)"

targets=(
  durability_test
  crash_matrix_test
  fault_injection_test
  snapshot_atomicity_test
  install_atomicity_test
  symmetric_raft_test
  dst_test
  linearizability_test
  replica_embedded_test
  replica_app_test
  s4_lifecycle_regression_test
)

fail=0
summary="$OUT/regression_summary.txt"
: >"$summary"
for target in "${targets[@]}"; do
  log="$OUT/${target}.log"
  if timeout 600 "$BUILD/test/$target" --gtest_brief=1 >"$log" 2>&1; then
    line="$(grep -E '^\[==========\].*tests from' "$log" | tail -1)"
    echo "PASS ${target}  ${line}" | tee -a "$summary"
  else
    echo "FAIL ${target}" | tee -a "$summary"
    tail -20 "$log"
    fail=1
  fi
done
echo "SUMMARY fail=$fail" | tee -a "$summary"
exit "$fail"
