#!/usr/bin/env bash
# T10 / S5a：在 WSL build-linux 下构建并运行指定 target，日志落到 artifacts/ci/t10_s5a/logs。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t10_s5a"
TARGETS="election_test multi_node_test partition_test chunked_snapshot_test log_replication_test raft_node_test"
EXTRA="s4_lifecycle_regression_test metrics_test"

cd "$ROOT" || exit 1
mkdir -p "$OUT/logs"

{
  echo "generated_at=$(date -Ins)"
  echo "host=$(uname -a)"
  echo "cmake=$(cmake --version | head -1)"
  echo "ninja=$(ninja --version)"
  echo "gxx=$(g++ --version | head -1)"
  echo "nproc=$(nproc)"
  echo "build_type=RelWithDebInfo"
  echo "targets=$TARGETS $EXTRA"
} >"$OUT/env.txt"

fail=0

echo "===== BUILD ====="
cmake --build build-linux -j16 --target $TARGETS $EXTRA >"$OUT/logs/build.log" 2>&1
build_rc=$?
echo "BUILD_EXIT=$build_rc"
tail -8 "$OUT/logs/build.log"
[ "$build_rc" -ne 0 ] && fail=1

echo "===== RUN ====="
for t in $TARGETS; do
  ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
  rc=$?
  echo "----- $t EXIT=$rc -----"
  tail -3 "$OUT/logs/$t.log"
  [ "$rc" -ne 0 ] && fail=1
done

# 额外回归：setter 运行期告警（SetClusterPorts 转发）+ metrics 的 Peer* gauge。
for t in $EXTRA; do
  ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
  rc=$?
  echo "----- extra $t EXIT=$rc -----"
  tail -3 "$OUT/logs/$t.log"
  [ "$rc" -ne 0 ] && fail=1
done

echo "OVERALL_FAIL=$fail"
exit "$fail"
