#!/usr/bin/env bash
# 方向一 C8：TSan 补充复跑中唯一失败用例 chunked_snapshot_test 的隔离复跑（确认 flake）。
set -u
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
A="$ROOT/artifacts/ci/dir1_c8"
cd "$ROOT" || exit 1
{
  echo "date=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "== isolated rerun x3 =="
} > "$A/tsan_flake_rerun.log"
for i in 1 2 3; do
  echo "== round $i ==" >> "$A/tsan_flake_rerun.log"
  TSAN_OPTIONS="halt_on_error=0" ./build-tsan/test/chunked_snapshot_test --gtest_brief=1 \
    >> "$A/tsan_flake_rerun.log" 2>&1
  echo "round${i}_exit=$?" >> "$A/tsan_flake_rerun.log"
done
echo DONE
