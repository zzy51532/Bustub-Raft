#!/usr/bin/env bash
# 用法：run_repeat.sh <build-dir> <label> [N]
# 对 raft_p0_regression_test 与 replication_concurrency_test 分别跑
#   --gtest_repeat=N --gtest_shuffle --gtest_brief=1
# 并统计：迭代次数、gtest 失败行、TSan warning 数、PASSED 行。
# 日志：artifacts/ci/t17_tsan_flake/logs/<label>_<target>_repeat<N>.log
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t17_tsan_flake/logs"
cd "$ROOT" || exit 1
mkdir -p "$OUT"

dir="${1:?need build dir}"
label="${2:?need label}"
N="${3:-20}"

env_log="$OUT/${label}_repeat${N}.env.txt"
{
  echo "started_at=$(date -Ins)"
  echo "build_dir=$dir"
  echo "repeat=$N shuffle=1"
  echo "loadavg_before=$(cat /proc/loadavg)"
} | tee "$env_log"

overall=0
for target in raft_p0_regression_test replication_concurrency_test; do
  log="$OUT/${label}_${target}_repeat${N}.log"
  TSAN_OPTIONS="halt_on_error=0" "./$dir/test/$target" \
    --gtest_repeat="$N" --gtest_shuffle --gtest_brief=1 >"$log" 2>&1
  rc=$?
  warns=$(grep -c "WARNING: ThreadSanitizer" "$log" || true)
  fails=$(grep -c "\[  FAILED  \]" "$log" || true)
  iters=$(grep -cE "test suite[s]? ran\." "$log" || true)
  passes=$(grep -c "\[  PASSED  \]" "$log" || true)
  printf '%s: rc=%d iterations=%d tsan_warnings=%d gtest_failed_lines=%d passed_lines=%d\n' \
    "$target" "$rc" "$iters" "$warns" "$fails" "$passes"
  if [ "$rc" -ne 0 ] || [ "$warns" -ne 0 ] || [ "$iters" -ne "$N" ]; then
    overall=1
  fi
done

echo "loadavg_after=$(cat /proc/loadavg)"
echo "OVERALL rc=$overall"
exit "$overall"
