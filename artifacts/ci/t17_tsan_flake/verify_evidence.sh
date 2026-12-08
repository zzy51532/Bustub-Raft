#!/usr/bin/env bash
# 汇总 artifacts/ci/t17_tsan_flake/logs 下所有验证日志的关键指标。
# 统计口径与 scripts/linux/ci.sh 一致：TSan 阶段 grep "WARNING: ThreadSanitizer"。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t17_tsan_flake/logs"
cd "$OUT" || exit 1

printf '%-58s %6s %6s %6s %6s\n' "log" "iters" "tsan_w" "failed" "passed"
printf '%-58s %6s %6s %6s %6s\n' "---" "-----" "------" "------" "------"

for f in \
  pre_1.log pre_2.log pre_3.log pre_4.log pre_5.log pre_6.log \
  pre_7.log pre_8.log pre_9.log pre_10.log pre_11.log pre_12.log \
  after_tsan_raft_p0_regression_test_repeat20.log \
  after_tsan_replication_concurrency_test_repeat20.log \
  after_tsan2_raft_p0_regression_test_repeat20.log \
  after_tsan2_replication_concurrency_test_repeat20.log \
  base_linux_raft_p0_regression_test_repeat20.log \
  base_linux_replication_concurrency_test_repeat20.log \
  after_asan_raft_p0_regression_test_repeat20.log; do
  [ -f "$f" ] || continue
  iters=$(grep -cE "test suite[s]? ran\." "$f" || true)
  warns=$(grep -c "WARNING: ThreadSanitizer" "$f" || true)
  fails=$(grep -c "\[  FAILED  \]" "$f" || true)
  passes=$(grep -c "\[  PASSED  \]" "$f" || true)
  printf '%-58s %6d %6d %6d %6d\n' "$f" "$iters" "$warns" "$fails" "$passes"
done

echo
echo "== after-fix 日志中是否还引用 in_memory_raft_transport.h（旧 race 位置）=="
if grep -l "in_memory_raft_transport.h" after_tsan_* after_tsan2_* base_linux_* after_asan_* 2>/dev/null; then
  echo "FOUND (unexpected)"
else
  echo "none"
fi

echo
echo "== after-fix 日志中是否出现 'data race' =="
if grep -l "data race" after_tsan_* after_tsan2_* base_linux_* after_asan_* 2>/dev/null; then
  echo "FOUND (unexpected)"
else
  echo "none"
fi
