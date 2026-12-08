#!/usr/bin/env bash
# TSan 竞态暴露率 A/B（交错运行，排除顺序/负载偏差）：
#   /tmp/raft_p0_before_bin = R6_before 源码构建的 build-tsan raft_p0_regression_test
#   /tmp/raft_p0_after_bin  = R6_after  源码构建的 build-tsan raft_p0_regression_test
# 竞态本身：InMemoryRaftTransport::append_calls/vote_calls 是非原子 int，raft 线程 ++ 与
# raft_p0_regression_test.cpp:196-197 主线程直接读并发（测试替身/测试文件 S6 未改动）。
# 用法：ab_interleaved.sh <runs> [label]
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t16_s6/logs/tsan_interleaved"
N="${1:-40}"
cd "$ROOT" || exit 1
mkdir -p "$OUT"

b_warn=0; b_fail=0; a_warn=0; a_fail=0
for i in $(seq 1 "$N"); do
  if [ $((i % 2)) -eq 1 ]; then order="before after"; else order="after before"; fi
  for which in $order; do
    if [ "$which" = "before" ]; then bin=/tmp/raft_p0_before_bin; else bin=/tmp/raft_p0_after_bin; fi
    TSAN_OPTIONS="halt_on_error=0" "$bin" --gtest_brief=1 >"$OUT/${which}_$i.log" 2>&1
    rc=$?
    w=$(grep -c "WARNING: ThreadSanitizer" "$OUT/${which}_$i.log" || true)
    f=$(grep -c "\[  FAILED  \]" "$OUT/${which}_$i.log" || true)
    if [ "$which" = "before" ]; then
      [ "$w" -gt 0 ] && b_warn=$((b_warn+1))
      [ "$f" -gt 0 ] && b_fail=$((b_fail+1))
    else
      [ "$w" -gt 0 ] && a_warn=$((a_warn+1))
      [ "$f" -gt 0 ] && a_fail=$((a_fail+1))
    fi
  done
done
{
  echo "runs_per_phase=$N"
  echo "before: tsan_warning=$b_warn/$N gtest_failed=$b_fail/$N"
  echo "after : tsan_warning=$a_warn/$N gtest_failed=$a_fail/$N"
} | tee "$OUT/summary.txt"
