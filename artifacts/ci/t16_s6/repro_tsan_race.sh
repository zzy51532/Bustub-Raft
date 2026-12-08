#!/usr/bin/env bash
# 复现 TSan 阶段唯一失败项：raft_p0_regression_test 的测试替身计数器竞态 + 断言窗口。
# 该竞态位于未改动的测试替身 / 测试文件：
#   src/include/replication/in_memory_raft_transport.h:30  append_calls++（非原子 int，raft 线程）
#   test/replica/raft_p0_regression_test.cpp:197          主线程直接读 append_calls（无同步）
# 另外 EXPECT_GT 在 WaitUntil(role==LEADER) 之后立即检查，而 leader 的首轮 ReplicateOnce
# 在其后执行 → 存在“计数器尚未自增”的合法窗口（TSan 只是把窗口放大）。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t16_s6/logs/tsan_repro"
cd "$ROOT" || exit 1
mkdir -p "$OUT"
N="${1:-10}"
w=0; f=0
for i in $(seq 1 "$N"); do
  TSAN_OPTIONS="halt_on_error=0" ./build-tsan/test/raft_p0_regression_test --gtest_brief=1 \
    >"$OUT/run_$i.log" 2>&1
  rc=$?
  wc1=$(grep -c "WARNING: ThreadSanitizer" "$OUT/run_$i.log" || true)
  fc1=$(grep -c "\[  FAILED  \]" "$OUT/run_$i.log" || true)
  [ "$wc1" -gt 0 ] && w=$((w+1))
  [ "$fc1" -gt 0 ] && f=$((f+1))
  printf 'run %2d: rc=%d tsan_warning=%d gtest_failed=%d\n' "$i" "$rc" "$wc1" "$fc1"
done
echo "SUMMARY: tsan_warning=$w/$N gtest_failed=$f/$N" | tee "$OUT/summary.txt"
