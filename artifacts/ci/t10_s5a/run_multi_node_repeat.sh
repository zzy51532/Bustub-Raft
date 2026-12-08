#!/usr/bin/env bash
# T10 / S5a：multi_node_test 重复运行，估计 LeaseRead 用例的偶发率（当前 S5a 构建）。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
BIN="$ROOT/build-linux/test/multi_node_test"
OUT="$ROOT/artifacts/ci/t10_s5a/logs/multi_node_repeat"
mkdir -p "$OUT"

pass=0
fail=0
for i in $(seq 1 10); do
  "$BIN" --gtest_brief=1 >"$OUT/run$(printf '%02d' "$i").log" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ]; then
    pass=$((pass + 1))
    echo "run $i: PASS"
  else
    fail=$((fail + 1))
    echo "run $i: FAIL ($(grep -c '^\[  FAILED  \]' "$OUT/run$(printf '%02d' "$i").log") failed case(s))"
    grep '^\[  FAILED  \]' "$OUT/run$(printf '%02d' "$i").log" | sed 's/^/    /'
  fi
done
echo "SUMMARY pass=$pass fail=$fail"
[ "$fail" -eq 0 ]
