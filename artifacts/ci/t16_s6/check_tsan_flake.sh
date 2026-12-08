#!/usr/bin/env bash
# 排查 TSan 阶段唯一失败项：raft_p0_regression_test 的测试替身计数器数据竞争（非原子 int）。
# 在 build-tsan 下重复运行，统计 WARNING / FAILED 出现率；同时对照 build-linux 基线。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t16_s6/logs"
cd "$ROOT" || exit 1
mkdir -p "$OUT/tsan_flake"
N="${1:-20}"

echo "=== build-tsan raft_p0_regression_test x$N ==="
warn=0; failed=0; ok=0
for i in $(seq 1 "$N"); do
  TSAN_OPTIONS="halt_on_error=0" ./build-tsan/test/raft_p0_regression_test --gtest_brief=1 \
    >"$OUT/tsan_flake/tsan_raft_p0_$i.log" 2>&1
  rc=$?
  if grep -q "WARNING: ThreadSanitizer" "$OUT/tsan_flake/tsan_raft_p0_$i.log"; then warn=$((warn+1)); fi
  if grep -q "\[  FAILED  \]" "$OUT/tsan_flake/tsan_raft_p0_$i.log"; then failed=$((failed+1)); fi
  if [ "$rc" -eq 0 ]; then ok=$((ok+1)); fi
  printf 'run %2d: rc=%d warning=%s failed=%s\n' "$i" "$rc" \
    "$(grep -c 'WARNING: ThreadSanitizer' "$OUT/tsan_flake/tsan_raft_p0_$i.log")" \
    "$(grep -c '\[  FAILED  \]' "$OUT/tsan_flake/tsan_raft_p0_$i.log")"
done
echo "SUMMARY: ok=$ok/$N with_tsan_warning=$warn/$N gtest_failed=$failed/$N"
