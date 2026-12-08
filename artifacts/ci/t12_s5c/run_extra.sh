#!/usr/bin/env bash
# T12 / S5c 追加证据：1) 直接驱策 Vote 的 raft_p0_regression_test；2) 六个验收 target 重复跑一遍。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t12_s5c"
cd "$ROOT" || exit 1
mkdir -p "$OUT/logs"
fail=0

echo "===== BUILD raft_p0_regression_test ====="
cmake --build build-linux -j16 --target raft_p0_regression_test >"$OUT/logs/build_extra.log" 2>&1
rc=$?
echo "BUILD_EXIT=$rc"
tail -4 "$OUT/logs/build_extra.log"
[ "$rc" -ne 0 ] && fail=1

if [ "$rc" -eq 0 ]; then
  ./build-linux/test/raft_p0_regression_test --gtest_brief=1 >"$OUT/logs/raft_p0_regression_test.log" 2>&1
  rc=$?
  echo "----- raft_p0_regression_test EXIT=$rc -----"
  tail -3 "$OUT/logs/raft_p0_regression_test.log"
  [ "$rc" -ne 0 ] && fail=1
fi

echo "===== REPEAT 6 TARGETS ====="
for t in election_test prevote_test multi_node_test partition_test log_replication_test fault_injection_test; do
  ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.repeat.log" 2>&1
  rc=$?
  echo "----- $t(repeat) EXIT=$rc -----"
  tail -2 "$OUT/logs/$t.repeat.log"
  [ "$rc" -ne 0 ] && fail=1
done

echo "OVERALL_FAIL=$fail"
exit "$fail"
