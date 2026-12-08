#!/usr/bin/env bash
# T13 / S5d：最终结果汇总（记录每个 target 的 exit code 与 PASSED 计数）；不重新构建，只运行。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t13_s5d"
cd "$ROOT" || exit 1

{
  echo "run_at=$(date -Ins)"
  echo "tree_sha256:"
  sha256sum src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
           src/include/replication/raft_node.h src/replication/raft_node.cpp
  echo "targets: exit_code passed_count"
} >"$OUT/results.txt"
: >"$OUT/logs/final_run.log"
fail=0
for t in election_test prevote_test multi_node_test partition_test log_replication_test symmetric_raft_test \
         linearizability_test raft_p0_regression_test s4_lifecycle_regression_test chunked_snapshot_test; do
  ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.final.log" 2>&1
  rc=$?
  passed=$(grep -oE "\[  PASSED  \] [0-9]+ tests?" "$OUT/logs/$t.final.log" | grep -oE "[0-9]+" | head -1)
  echo "$(printf '%-30s' "$t") exit=$rc passed=${passed:-?}" | tee -a "$OUT/results.txt" >>"$OUT/logs/final_run.log"
  [ "$rc" -ne 0 ] && fail=1
done
./build-linux/test/multi_node_test --gtest_brief=1 --gtest_repeat=10 >"$OUT/logs/multi_node_test.final_repeat10.log" 2>&1
rc=$?
runs=$(grep -c "\[  PASSED  \] 6 tests" "$OUT/logs/multi_node_test.final_repeat10.log")
echo "multi_node_test(repeat10)      exit=$rc passed_runs=$runs/10" | tee -a "$OUT/results.txt" >>"$OUT/logs/final_run.log"
[ "$rc" -ne 0 ] && fail=1

echo "OVERALL_FAIL=$fail" | tee -a "$OUT/results.txt"
exit "$fail"
