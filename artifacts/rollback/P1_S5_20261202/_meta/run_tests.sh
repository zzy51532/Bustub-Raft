#!/usr/bin/env bash
# P1-S5 测试执行（WSL Linux，build-linux）：49b §3.7 选举拆分回归。
# 必需（任务清单）：term_vote_lease_safety_test / replication_protocol_test / crash_points_test
#                   / multi_node_test（无 multi_node_cluster_test）/ cluster_faults_test
# 追加（49b §3.7 清单）：election_test / prevote_test / partition_test / symmetric_raft_test
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S5_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"

tests=(
  term_vote_lease_safety_test
  replication_protocol_test
  crash_points_test
  multi_node_test
  cluster_faults_test
  election_test
  prevote_test
  partition_test
  symmetric_raft_test
  s4_lifecycle_regression_test
)
rc_all=0
: > "$EVID/run_tests_summary.txt"
for t in "${tests[@]}"; do
  log="$EVID/run_${t}_linux.log"
  timeout 900 "./build-linux/test/$t" --gtest_brief=1 > "$log" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ]; then
    verdict=PASS
  else
    verdict=FAIL
    rc_all=1
  fi
  cases=$(grep -E '^\[==========\] .* ran [0-9]+ tests?' "$log" | tail -1)
  echo "$t  RC=$rc  $verdict  $cases" | tee -a "$EVID/run_tests_summary.txt"
  grep -E '^\[  PASSED  \]|^\[  SKIPPED \]|^\[  FAILED  \]' "$log" | sed 's/^/    /' | tee -a "$EVID/run_tests_summary.txt"
done
echo "TESTS_RC=$rc_all" | tee -a "$EVID/run_tests_summary.txt"
exit "$rc_all"
