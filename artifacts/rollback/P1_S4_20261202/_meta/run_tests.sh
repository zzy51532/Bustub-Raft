#!/usr/bin/env bash
# P1-S4 测试执行：4 个验收 target（WSL Linux，build-linux）。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S4_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"
tests=(
  recovery_determinism_test
  crash_points_test
  install_atomicity_test
  term_vote_lease_safety_test
)
rc_all=0
: > "$EVID/run_tests_summary.txt"
for t in "${tests[@]}"; do
  log="$EVID/run_${t}_linux.log"
  timeout 600 "./build-linux/test/$t" --gtest_brief=1 > "$log" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ]; then
    verdict=PASS
  else
    verdict=FAIL
    rc_all=1
  fi
  cases=$(grep -E '^\[==========\] .* ran [0-9]+ tests?' "$log" | tail -1)
  echo "$t  RC=$rc  $verdict  $cases" | tee -a "$EVID/run_tests_summary.txt"
  tail -2 "$log" | sed 's/^/    /'
done
echo "TESTS_RC=$rc_all"
exit "$rc_all"
