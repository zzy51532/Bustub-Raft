#!/usr/bin/env bash
# T10 / S5a：单独压测 LeaseReadFastPathAndPartitionFallback（时序敏感用例）。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
BIN="$ROOT/build-linux/test/multi_node_test"
OUT="$ROOT/artifacts/ci/t10_s5a/logs/lease_flake_soak"
mkdir -p "$OUT"

pass=0
fail=0
N=30
for i in $(seq 1 "$N"); do
  "$BIN" --gtest_filter='MultiNodeTest.LeaseReadFastPathAndPartitionFallback' --gtest_brief=1 \
    >"$OUT/run$(printf '%02d' "$i").log" 2>&1
  rc=$?
  if [ "$rc" -eq 0 ]; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    echo "run $i: FAIL"
    grep -E '^\[  FAILED  \]|Failure' "$OUT/run$(printf '%02d' "$i").log" | sed 's/^/    /'
  fi
done
echo "LEASED_READ_SOAK pass=$pass fail=$fail n=$N"
[ "$fail" -eq 0 ]
