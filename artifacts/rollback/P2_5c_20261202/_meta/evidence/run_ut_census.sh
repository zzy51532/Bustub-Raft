#!/usr/bin/env bash
# P2-5c 证据：按 ci.sh TARGETS（58 个）逐个跑 build-linux/test/<target> --gtest_brief=1，
# 落盘每 target 输出 + 计数，用于核对"58 target / 552 例"未因 P2-5c 改变。
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master
OUT=artifacts/rollback/P2_5c_20261202/_meta/evidence/ci_target_logs
mkdir -p "$OUT"
: >"$OUT/../after_ut_census.tsv"
printf 'target\tcases\tpassed\tskipped\trc\n' >>"$OUT/../after_ut_census.tsv"
fail=0
while IFS= read -r target; do
  [ -z "$target" ] && continue
  log="$OUT/$target.log"
  ./build-linux/test/"$target" --gtest_brief=1 >"$log" 2>&1
  rc=$?
  [ "$rc" -ne 0 ] && fail=$((fail+1))
  cases=$(sed -n 's/.*\[==========\] \([0-9]\+\) tests\? from.*/\1/p' "$log" | tail -1)
  passed=$(sed -n 's/.*\[ *PASSED *\] \([0-9]\+\) tests\?.*/\1/p' "$log" | tail -1)
  skipped=$(sed -n 's/.*\[ *SKIPPED *\] \([0-9]\+\) tests\?.*/\1/p' "$log" | tail -1)
  printf '%s\t%s\t%s\t%s\t%s\n' "$target" "${cases:-0}" "${passed:-0}" "${skipped:-0}" "$rc" >>"$OUT/../after_ut_census.tsv"
done <artifacts/rollback/P2_5c_20261202/_meta/evidence/ci_targets_list.txt
echo "targets=$(wc -l <artifacts/rollback/P2_5c_20261202/_meta/evidence/ci_targets_list.txt) fail=$fail"
