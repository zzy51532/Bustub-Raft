#!/usr/bin/env bash
# P1-S6 TSan 证据（49b §3.8）：3 个并发 target × --gtest_repeat=5 --gtest_shuffle。
# 目标：0 个 "WARNING: ThreadSanitizer"、全用例通过。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S6_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"

tests=(replication_concurrency_test partition_test cluster_faults_test)
rc_all=0
: > "$EVID/run_tsan_summary.txt"
for t in "${tests[@]}"; do
  log="$EVID/run_tsan_${t}.log"
  TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" timeout 1200 \
    "./build-tsan/test/$t" --gtest_repeat=5 --gtest_shuffle --gtest_brief=1 > "$log" 2>&1
  rc=$?
  if [ "$rc" -ne 0 ] && grep -q "unexpected memory mapping" "$log"; then
    # WSL 上 TSan 与 ASLR 冲突的已知规避（只影响本机运行，不改二进制/代码）
    TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" timeout 1200 \
      setarch "$(uname -m)" -R "./build-tsan/test/$t" --gtest_repeat=5 --gtest_shuffle --gtest_brief=1 > "$log" 2>&1
    rc=$?
  fi
  warnings=$(grep -c "WARNING: ThreadSanitizer" "$log" || true)
  passed=$(grep -cE '^\[  PASSED  \]' "$log" || true)
  if [ "$rc" -eq 0 ] && [ "$warnings" -eq 0 ]; then
    verdict=PASS
  else
    verdict=FAIL
    rc_all=1
  fi
  echo "$t  RC=$rc  $verdict  tsan_warnings=$warnings  ${passed}x[PASSED]" | tee -a "$EVID/run_tsan_summary.txt"
  grep -E '^\[  FAILED  \]|^\[  SKIPPED \]' "$log" | sed 's/^/    /' | tee -a "$EVID/run_tsan_summary.txt"
done
echo "TSAN_RC=$rc_all" | tee -a "$EVID/run_tsan_summary.txt"
exit "$rc_all"
