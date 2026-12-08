#!/usr/bin/env bash
#
# P2-1a：跑本批要求的 5 个测试（串行，避免端口/临时目录互相干扰），日志落到
# artifacts/ci/p2_1a_20261202/after/。
#
# 用法（WSL）：bash artifacts/ci/p2_1a_20261202/_scripts/run_tests.sh
#
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
cd "$ROOT" || exit 1
OUT="$ROOT/artifacts/ci/p2_1a_20261202/after"
mkdir -p "$OUT"
SUMMARY="$OUT/tests_summary.txt"
: >"$SUMMARY"
TARGETS=(
  term_vote_lease_safety_test
  crash_points_test
  recovery_determinism_test
  query_read_index_test
  replication_protocol_test
)
fail=0
for target in "${TARGETS[@]}"; do
  log="$OUT/${target}.log"
  echo "[test] $target ..."
  "./build-linux/test/$target" --gtest_color=no >"$log" 2>&1
  rc=$?
  passed=$(grep -cE '^\[       OK \]' "$log" || true)
  failed=$(grep -cE '^\[  FAILED  \]' "$log" || true)
  skipped=$(grep -cE '^\[  SKIPPED \]' "$log" || true)
  # gtest 退出码 / 用例计数（gtest_brief 关闭时 OK 行数 = 通过用例数）
  passed_total=$(grep -cE '^\[  PASSED  \]' "$log" || true)
  printf '%-32s rc=%-3s passed_lines=%-4s failed_lines=%-3s skipped=%-3s passed_suites_lines=%s\n' \
    "$target" "$rc" "$passed" "$failed" "$skipped" "$passed_total" >>"$SUMMARY"
  if [[ "$rc" -ne 0 ]]; then
    fail=1
    echo "[test] FAILED: $target rc=$rc（日志 $log）"
    tail -20 "$log"
  else
    tail -3 "$log" | sed 's/^/  /'
  fi
done
echo "---- summary ----"
cat "$SUMMARY"
exit "$fail"
