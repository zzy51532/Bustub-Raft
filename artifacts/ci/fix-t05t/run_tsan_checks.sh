#!/usr/bin/env bash
# S4-B0-1（T05T）TSan 验证：A-23（shutdown_done_ 原子化）+ C3 告警的并发路径。
# 构建 build-tsan（-fsanitize=thread -O1）并跑新回归测试 + 三个既有并发相关测试，grep 0 race。
# 用法：bash run_tsan_checks.sh [evidence_dir]
set -uo pipefail

ROOT=/home/administrator/bustub
BUILD="$ROOT/build-tsan"
EVIDENCE="${1:-/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/fix-t05t/tsan}"
TARGETS=(s4_lifecycle_regression_test metrics_test tcp_robustness_test replication_protocol_test)

mkdir -p "$EVIDENCE"
cd "$ROOT" || exit 1

echo "== configure/build TSan ($(date -Is)) =="
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" >"$EVIDENCE/configure.log" 2>&1
configure_rc=$?
start=$(date +%s)
timeout 900 ninja -C build-tsan "${TARGETS[@]}" >"$EVIDENCE/build.log" 2>&1
build_rc=$?
end=$(date +%s)
echo "configure rc=$configure_rc build rc=$build_rc elapsed=$((end - start))s"
tail -3 "$EVIDENCE/build.log" || true

overall=0
for t in "${TARGETS[@]}"; do
  start=$(date +%s)
  TSAN_OPTIONS="halt_on_error=0" timeout 300 "./build-tsan/test/$t" --gtest_brief=1 >"$EVIDENCE/$t.log" 2>&1
  rc=$?
  end=$(date +%s)
  races=$(grep -c "WARNING: ThreadSanitizer" "$EVIDENCE/$t.log" 2>/dev/null || true)
  echo "$t rc=$rc elapsed=$((end - start))s tsan_warnings=$races"
  if [ "$rc" -ne 0 ] || [ "${races:-0}" -ne 0 ]; then
    overall=1
  fi
done

{
  echo "S4-B0-1 T05T TSan summary ($(date -Is))"
  echo "flags: -fsanitize=thread -g -O1 / TSAN_OPTIONS=halt_on_error=0"
  echo
  for t in "${TARGETS[@]}"; do
    echo "-- $t"
    grep -E "\[  PASSED  \]|\[  FAILED  \]|\[  SKIPPED \]|WARNING: ThreadSanitizer|FAILED TEST" "$EVIDENCE/$t.log" | tail -5 || true
    echo
  done
} >"$EVIDENCE/summary.txt"

# 全局 race 计数（应为 0）
grep -h "WARNING: ThreadSanitizer" "$EVIDENCE"/*.log 2>/dev/null | wc -l >"$EVIDENCE/tsan_warnings_total.txt" || true
echo "tsan_warnings_total=$(cat "$EVIDENCE/tsan_warnings_total.txt")"
echo "overall rc=$overall"
exit "$overall"
