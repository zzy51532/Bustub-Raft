#!/usr/bin/env bash
# T11 / S5b：附加回归（S5b doc12 验收列表里的其余 target）+ multi_node 重复 +
# check_layers 静态检查。日志落到 artifacts/ci/t11_s5b/logs/。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t11_s5b"
LOGS="$OUT/logs"
EXTRA="compaction_test append_batch_test linearizability_test crash_matrix_test log_recovery_test fault_injection_test wal_log_test metrics_test raft_node_test s4_lifecycle_regression_test"

cd "$ROOT" || exit 1
mkdir -p "$LOGS/extra" "$LOGS/multi_node_repeat"

fail=0

echo "===== BUILD EXTRA ====="
cmake --build build-linux -j16 --target $EXTRA >"$LOGS/extra/build.log" 2>&1
build_rc=$?
echo "BUILD_EXIT=$build_rc"
tail -5 "$LOGS/extra/build.log"
[ "$build_rc" -ne 0 ] && fail=1

echo "===== RUN EXTRA ====="
for t in $EXTRA; do
  ./build-linux/test/"$t" --gtest_brief=1 >"$LOGS/extra/$t.log" 2>&1
  rc=$?
  echo "----- $t EXIT=$rc -----"
  tail -2 "$LOGS/extra/$t.log"
  [ "$rc" -ne 0 ] && fail=1
done

echo "===== MULTI_NODE x10 ====="
pass=0
mfail=0
for i in $(seq 1 10); do
  ./build-linux/test/multi_node_test --gtest_brief=1 >"$LOGS/multi_node_repeat/run$(printf '%02d' "$i").log" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ]; then
    pass=$((pass + 1))
    echo "run $i: PASS"
  else
    mfail=$((mfail + 1))
    echo "run $i: FAIL"
    grep '^\[  FAILED  \]' "$LOGS/multi_node_repeat/run$(printf '%02d' "$i").log" | sed 's/^/    /'
  fi
done
echo "MULTI_NODE_SUMMARY pass=$pass fail=$mfail"
[ "$mfail" -ne 0 ] && fail=1

echo "===== CHECK_LAYERS ====="
bash scripts/linux/check_layers.sh >"$LOGS/extra/check_layers.log" 2>&1
layers_rc=$?
echo "CHECK_LAYERS_EXIT=$layers_rc"
tail -2 "$LOGS/extra/check_layers.log"
[ "$layers_rc" -ne 0 ] && fail=1

echo "OVERALL_FAIL=$fail"
exit "$fail"
