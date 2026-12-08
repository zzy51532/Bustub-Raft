#!/usr/bin/env bash
# 额外验证（分析文档 §1：ASan 阶段失败在同一断言行，证明是时序窗口而非竞争检测）：
# 在 build-asan（-fsanitize=address）下重建 raft_p0_regression_test 并 repeat20。
# 修复前 run2 的 ASan 失败即 raft_p0_regression_test.cpp:197「actual: 2 vs 0」。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t17_tsan_flake/logs"
cd "$ROOT" || exit 1
mkdir -p "$OUT"

build_log="$OUT/build_build-asan.log"
cmake --build build-asan -j"$(nproc)" --target raft_p0_regression_test transport_port_test >"$build_log" 2>&1
build_rc=$?
echo "build-asan build rc=$build_rc (log: $build_log)"
if [ "$build_rc" -ne 0 ]; then
  tail -20 "$build_log"
  exit "$build_rc"
fi

log="$OUT/after_asan_raft_p0_regression_test_repeat20.log"
ASAN_OPTIONS=detect_leaks=1 ./build-asan/test/raft_p0_regression_test \
  --gtest_repeat=20 --gtest_shuffle --gtest_brief=1 >"$log" 2>&1
rc=$?
iters=$(grep -cE "test suite[s]? ran\." "$log" || true)
fails=$(grep -c "\[  FAILED  \]" "$log" || true)
asan_errors=$(grep -cE "ERROR: (Address|Leak)Sanitizer" "$log" || true)
printf 'asan raft_p0: rc=%d iterations=%d gtest_failed_lines=%d asan_errors=%d\n' \
  "$rc" "$iters" "$fails" "$asan_errors"
if [ "$rc" -ne 0 ] || [ "$fails" -ne 0 ] || [ "$asan_errors" -ne 0 ] || [ "$iters" -ne 20 ]; then
  exit 1
fi
exit 0
