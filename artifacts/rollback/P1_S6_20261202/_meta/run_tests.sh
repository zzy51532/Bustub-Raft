#!/usr/bin/env bash
# P1-S6 测试执行（WSL Linux，build-linux）：49b §3.8 复制/写路径 + 读路径回归。
# 任务必需：wal_ack_durability_test / multi_node_test / term_vote_lease_safety_test /
#           replication_protocol_test / crash_points_test（全量 28 点）/
#           query_read_index_test（task 写 read_index_test，仓库无此名 → 用 query_read_index_test）
# 49b §3.8 追加：log_replication_test / replication_concurrency_test / append_batch_test /
#               linearizability_test / raft_p0_regression_test / tcp_robustness_test /
#               crash_matrix_test / dst_test
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S6_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"

tests=(
  wal_ack_durability_test
  multi_node_test
  term_vote_lease_safety_test
  replication_protocol_test
  crash_points_test
  query_read_index_test
  log_replication_test
  replication_concurrency_test
  append_batch_test
  linearizability_test
  raft_p0_regression_test
  tcp_robustness_test
  crash_matrix_test
  dst_test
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
