#!/usr/bin/env bash
# 方向一 C5（term / vote / lease 安全）补充回归：运行期 setter / 配置 / startup / SQL 读路径。
set -u
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
BUILD="${BUILD_DIR:-$ROOT/build-linux}"
OUT="$(cd "$(dirname "$0")" && pwd)"
targets=(replica_no_setter_after_start_test replica_config_test startup_test sql_replica_service_test)
fail=0
: >"$OUT/regression2_summary.txt"
for target in "${targets[@]}"; do
  log="$OUT/${target}.log"
  if timeout 600 "$BUILD/test/$target" --gtest_brief=1 >"$log" 2>&1; then
    line="$(grep -E '^\[==========\].*test' "$log" | tail -1)"
    echo "PASS ${target}  ${line}" | tee -a "$OUT/regression2_summary.txt"
  else
    echo "FAIL ${target}" | tee -a "$OUT/regression2_summary.txt"
    tail -20 "$log"
    fail=1
  fi
done
echo "SUMMARY fail=$fail" | tee -a "$OUT/regression2_summary.txt"
exit "$fail"
