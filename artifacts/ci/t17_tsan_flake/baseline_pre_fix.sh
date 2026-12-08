#!/usr/bin/env bash
# 修复前基线复现：用改动前源码构建的 build-tsan/test/raft_p0_regression_test 重复跑 N 次，
# 统计 "WARNING: ThreadSanitizer" 与 gtest FAILED 的次数（复现既有 flake）。
# 用法：baseline_pre_fix.sh [N]，默认 12。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t17_tsan_flake/logs"
cd "$ROOT" || exit 1
mkdir -p "$OUT"
N="${1:-12}"

echo "started_at=$(date -Ins)"
echo "loadavg_before=$(cat /proc/loadavg)"
w=0
f=0
for i in $(seq 1 "$N"); do
  TSAN_OPTIONS="halt_on_error=0" ./build-tsan/test/raft_p0_regression_test --gtest_brief=1 \
    >"$OUT/pre_$i.log" 2>&1
  rc=$?
  wc1=$(grep -c "WARNING: ThreadSanitizer" "$OUT/pre_$i.log" || true)
  fc1=$(grep -c "\[  FAILED  \]" "$OUT/pre_$i.log" || true)
  [ "$wc1" -gt 0 ] && w=$((w + 1))
  [ "$fc1" -gt 0 ] && f=$((f + 1))
  printf 'run %2d: rc=%d tsan_warning=%d gtest_failed=%d\n' "$i" "$rc" "$wc1" "$fc1"
done
echo "loadavg_after=$(cat /proc/loadavg)"
echo "SUMMARY: runs=$N tsan_warning=$w/$N gtest_failed=$f/$N" | tee "$OUT/pre_summary.txt"
