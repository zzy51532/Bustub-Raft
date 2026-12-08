#!/usr/bin/env bash
# P1-S4 追加回归（49b §3.6 验证清单中其余可用 target）。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S4_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"
export BUSTUB_PITR_BIN="$REPO/build-linux/bin/bustub-pitr"
tests=(
  log_recovery_test
  recovery_e2e_test
  wal_ack_durability_test
  durability_test
  compaction_test
  crash_matrix_smoke_test
)
rc_all=0
: > "$EVID/run_extra_tests_summary.txt"
for t in "${tests[@]}"; do
  log="$EVID/run_${t}_linux.log"
  timeout 600 "./build-linux/test/$t" --gtest_brief=1 > "$log" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ]; then verdict=PASS; else verdict=FAIL; rc_all=1; fi
  cases=$(grep -E '^\[==========\] .* ran [0-9]+ tests?' "$log" | tail -1)
  echo "$t  RC=$rc  $verdict  $cases" | tee -a "$EVID/run_extra_tests_summary.txt"
done

# 49b §3.6 原文指定：crash_points_test --gtest_filter=*WAL*:*F*（钩子仍可注入）
log="$EVID/run_crash_points_test_filter_WAL_F_linux.log"
timeout 600 ./build-linux/test/crash_points_test --gtest_filter='*WAL*:*F*' --gtest_brief=1 > "$log" 2>&1
rc=$?
if [ "$rc" -eq 0 ]; then verdict=PASS; else verdict=FAIL; rc_all=1; fi
cases=$(grep -E '^\[==========\] .* ran [0-9]+ tests?' "$log" | tail -1)
echo "crash_points_test[*WAL*:*F*]  RC=$rc  $verdict  $cases" | tee -a "$EVID/run_extra_tests_summary.txt"
echo "EXTRA_TESTS_RC=$rc_all"
exit "$rc_all"
