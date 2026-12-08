#!/usr/bin/env bash
# T13 / S5d 追加证据：
#   1) 七个验收 target 重复跑第二遍；
#   2) multi_node_test --gtest_repeat=10（doc12 §5 S5d 验收项，时序敏感点）；
#   3) 直接驱策 Propose/StartRaft/StopRaft 的 raft_p0_regression_test、
#      生命周期并发 Stop/StartRaft 的 s4_lifecycle_regression_test、
#      走 ReplicateOnce 快照发送分支的 chunked_snapshot_test。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t13_s5d"
cd "$ROOT" || exit 1
mkdir -p "$OUT/logs"
fail=0

echo "===== BUILD EXTRA ====="
cmake --build build-linux -j16 --target raft_p0_regression_test s4_lifecycle_regression_test chunked_snapshot_test \
  >"$OUT/logs/build_extra.log" 2>&1
rc=$?
echo "BUILD_EXTRA_EXIT=$rc"
tail -6 "$OUT/logs/build_extra.log"
[ "$rc" -ne 0 ] && fail=1

for t in raft_p0_regression_test s4_lifecycle_regression_test chunked_snapshot_test; do
  ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
  rc=$?
  echo "----- $t EXIT=$rc -----"
  tail -3 "$OUT/logs/$t.log"
  [ "$rc" -ne 0 ] && fail=1
done

echo "===== REPEAT 7 TARGETS ====="
for t in election_test prevote_test multi_node_test partition_test log_replication_test symmetric_raft_test linearizability_test; do
  ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.repeat.log" 2>&1
  rc=$?
  echo "----- $t(repeat) EXIT=$rc -----"
  tail -2 "$OUT/logs/$t.repeat.log"
  [ "$rc" -ne 0 ] && fail=1
done

echo "===== multi_node_test x10 ====="
./build-linux/test/multi_node_test --gtest_brief=1 --gtest_repeat=10 >"$OUT/logs/multi_node_test.repeat10.log" 2>&1
rc=$?
echo "multi_node_test(repeat10) EXIT=$rc"
grep -c "\[  PASSED  \] 6 tests" "$OUT/logs/multi_node_test.repeat10.log" || true
[ "$rc" -ne 0 ] && fail=1

echo "OVERALL_FAIL=$fail"
exit "$fail"
