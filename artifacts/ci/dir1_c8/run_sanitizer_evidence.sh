#!/usr/bin/env bash
# 方向一 C8：补充证据——在 WSL 内复跑 ASan/TSan/UBSan（63 target）与 Valgrind(memcheck)，
# 逐 target 日志落到 artifacts/ci/dir1_c8/（/tmp 是 tmpfs，ci.sh 的 /tmp 日志会在 WSL VM
# 重启后丢失，故这里把同口径结果持久化）。**权威结论仍以 ci.sh 的 18 阶段输出为准**。
# 只读运行，不改源码。
set -u
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
A="$ROOT/artifacts/ci/dir1_c8"
cd "$ROOT" || exit 1
mapfile -t TARGETS < "$A/targets63.txt"
echo "targets=${#TARGETS[@]}"

run_san() {
  local dir="$1" tag="$2" envs="$3"
  local out="$A/${tag}_logs"
  rm -rf "$out"; mkdir -p "$out"
  local rc=0 run_fail=0
  for t in "${TARGETS[@]}"; do
    # shellcheck disable=SC2086
    env $envs "./$dir/test/$t" --gtest_brief=1 > "$out/$t.log" 2>&1 || { rc=1; run_fail=$((run_fail+1)); echo "FAIL $t"; }
  done
  local hits=0
  case "$tag" in
    asan)  hits=$(grep -lE "ERROR: (Address|Leak)Sanitizer" "$out"/*.log 2>/dev/null | wc -l) ;;
    tsan)  hits=$(grep -lE "WARNING: ThreadSanitizer" "$out"/*.log 2>/dev/null | wc -l) ;;
    ubsan) hits=$(grep -lE "runtime error:" "$out"/*.log 2>/dev/null | wc -l) ;;
  esac
  local passed=0
  passed=$(grep -lE "^\[  PASSED  \]" "$out"/*.log 2>/dev/null | wc -l)
  echo "$tag: targets=${#TARGETS[@]} nonzero_rc=$run_fail logs_with_marker=$hits logs_with_passed=$passed" | tee -a "$A/sanitizer_evidence.txt"
  [ "$rc" -eq 0 ] && [ "$hits" -eq 0 ]
}

: > "$A/sanitizer_evidence.txt"
{
  echo "date=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
  echo "note=补充复跑（ci.sh 全量阶段已 PASS；逐 target 日志持久化，/tmp 日志因 WSL tmpfs 未保留）"
} >> "$A/sanitizer_evidence.txt"

e1=0; run_san build-asan asan "ASAN_OPTIONS=detect_leaks=1" || e1=1
e2=0; run_san build-tsan tsan "TSAN_OPTIONS=halt_on_error=0" || e2=1
e3=0; run_san build-ubsan ubsan "" || e3=1

mkdir -p "$A/valgrind_logs"
valgrind --error-exitcode=9 --leak-check=full --log-file="$A/valgrind_logs/valgrind_replication_protocol_test.log" \
  ./build-linux/test/replication_protocol_test --gtest_brief=1 > "$A/valgrind_logs/replication_protocol_test.run.log" 2>&1
vg_rc=$?
vg_errs=$(grep -cE "ERROR SUMMARY: [1-9]" "$A/valgrind_logs/valgrind_replication_protocol_test.log" 2>/dev/null || true)
echo "valgrind: rc=$vg_rc error_summary_nonzero_lines=$vg_errs" | tee -a "$A/sanitizer_evidence.txt"

{
  echo "asan_exit=$e1"
  echo "tsan_exit=$e2"
  echo "ubsan_exit=$e3"
  echo "valgrind_exit=$vg_rc"
} >> "$A/sanitizer_evidence.txt"
echo "DONE"
