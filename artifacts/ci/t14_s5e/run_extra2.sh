#!/usr/bin/env bash
# T14 / S5e 附加回归：覆盖本步改动的调用面（SnapshotContext 回调 / 指标注册 / auth token /
# 故障注入 transport / 持久化恢复 / 网络健壮性）。不属于任务指定的 8 个验收 target，
# 仅作"没有顺手改坏别的路径"的补充证据。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t14_s5e"
TARGETS="metrics_test fault_injection_test auth_test snapshot_state_test compaction_test durability_test snapshot_test append_batch_test log_recovery_test tcp_robustness_test fault_rpc_test replication_protocol_test cluster_faults_test dst_test crash_matrix_test"

cd "$ROOT" || exit 1
mkdir -p "$OUT/logs"

fail=0
echo "===== BUILD extra2 ====="
cmake --build build-linux -j16 --target $TARGETS >"$OUT/logs/build_extra2.log" 2>&1
build_rc=$?
echo "EXTRA2_BUILD_EXIT=$build_rc"
tail -8 "$OUT/logs/build_extra2.log"
[ "$build_rc" -ne 0 ] && fail=1

parse_passed() { grep -oE '\[  PASSED  \] [0-9]+ test' "$1" | tail -1 | grep -oE '[0-9]+' || echo 0; }

if [ "$build_rc" -eq 0 ]; then
  : >"$OUT/logs/extra2.log"
  echo "===== RUN extra2 ====="
  for t in $TARGETS; do
    start=$(date +%s)
    timeout 180 ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
    rc=$?
    dur=$(( $(date +%s) - start ))
    passed=$(parse_passed "$OUT/logs/$t.log")
    echo "----- $t EXIT=$rc PASSED=$passed (${dur}s) -----"
    tail -2 "$OUT/logs/$t.log"
    [ "$rc" -ne 0 ] && fail=1
    printf '%-32s exit=%d passed=%s\n' "$t" "$rc" "$passed" >>"$OUT/logs/extra2.log"
  done
fi

for log in build_extra2.log; do
  warn=$(grep -cE '(^|: )(warning|error):' "$OUT/logs/$log" || true)
  echo "$log warning/error lines: $warn"
done

echo "EXTRA2_OVERALL_FAIL=$fail"
exit "$fail"
