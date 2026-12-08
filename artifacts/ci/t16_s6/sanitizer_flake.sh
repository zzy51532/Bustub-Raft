#!/usr/bin/env bash
# 量化 raft_p0_regression_test 在 ASan / TSan 构建下的 flake 率（同一 sanitizer 二进制重复跑）。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t16_s6/logs/sanitizer_flake"
cd "$ROOT" || exit 1
mkdir -p "$OUT"
N="${1:-15}"

run_batch() { # name dir env
  local name="$1" dir="$2" env="$3"
  local warn=0 fail=0
  for i in $(seq 1 "$N"); do
    env $env "./$dir/test/raft_p0_regression_test" --gtest_brief=1 \
      >"$OUT/${name}_$i.log" 2>&1
    rc=$?
    w=$(grep -cE "WARNING: ThreadSanitizer|ERROR: (Address|Leak)Sanitizer" "$OUT/${name}_$i.log" || true)
    f=$(grep -c "\[  FAILED  \]" "$OUT/${name}_$i.log" || true)
    [ "$w" -gt 0 ] && warn=$((warn+1))
    [ "$f" -gt 0 ] && fail=$((fail+1))
    printf '%s run %2d: rc=%d sanitizer_report=%d gtest_failed=%d\n' "$name" "$i" "$rc" "$w" "$f"
  done
  echo "SUMMARY $name: sanitizer_report=$warn/$N gtest_failed=$fail/$N" | tee -a "$OUT/summary.txt"
}

: >"$OUT/summary.txt"
run_batch asan build-asan "ASAN_OPTIONS=detect_leaks=1"
run_batch tsan build-tsan "TSAN_OPTIONS=halt_on_error=0"
