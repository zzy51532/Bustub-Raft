#!/usr/bin/env bash
# S4-B0-1（T05T）附加回归：tcp_transport.{h,cpp} 改动波及的既有测试（含 Start 后 setter 用法）。
# 只写证据目录与 build-linux；不碰仓库源码。
set -uo pipefail

ROOT=/home/administrator/bustub
BUILD="$ROOT/build-linux"
EVIDENCE="${1:-/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/fix-t05t/linux/extra}"
TARGETS=(metrics_test tcp_robustness_test replication_protocol_test chunked_snapshot_test cluster_faults_test raft_p0_regression_test)

mkdir -p "$EVIDENCE"
cd "$ROOT" || exit 1

echo "== build extra targets ($(date -Is)) =="
timeout 540 ninja -C "$BUILD" "${TARGETS[@]}" >"$EVIDENCE/build.log" 2>&1
echo "build rc=$?"
tail -3 "$EVIDENCE/build.log" || true

overall=0
for t in "${TARGETS[@]}"; do
  start=$(date +%s)
  timeout 240 "$BUILD/test/$t" --gtest_brief=1 >"$EVIDENCE/$t.log" 2>&1
  rc=$?
  end=$(date +%s)
  echo "$t rc=$rc elapsed=$((end - start))s"
  if [ "$rc" -ne 0 ]; then
    overall=1
  fi
done

{
  echo "S4-B0-1 T05T extra regression summary ($(date -Is))"
  echo
  for t in "${TARGETS[@]}"; do
    echo "-- $t"
    grep -E "\[  PASSED  \]|\[  FAILED  \]|\[  SKIPPED \]|FAILED TEST" "$EVIDENCE/$t.log" | tail -3 || true
    echo
  done
} >"$EVIDENCE/summary.txt"

echo "overall rc=$overall"
exit "$overall"
