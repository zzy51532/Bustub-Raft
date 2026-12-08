#!/usr/bin/env bash
# P5 S7 Windows 4 例修复验证：WSL/Linux build-linux 重新构建同两个 target 并跑 3 轮（回归确认，Linux 断言不放宽）。
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
OUT="$ROOT/artifacts/ci/p5_s7_testfix/wsl_3x"
rm -rf "$OUT"
mkdir -p "$OUT"
cd "$ROOT" || exit 1

start=$(date +%s)
ninja -C build-linux replica_app_test s4_lifecycle_regression_test >"$OUT/wsl_build.log" 2>&1
build_rc=$?
build_sec=$(( $(date +%s) - start ))
echo "wsl_build_rc=$build_rc seconds=$build_sec" | tee "$OUT/wsl_build_summary.txt"
tail -3 "$OUT/wsl_build.log" | tee -a "$OUT/wsl_build_summary.txt"
if [ "$build_rc" != "0" ]; then
  echo "BUILD FAILED" >&2
  exit "$build_rc"
fi

SUMMARY="$OUT/summary.tsv"
printf 'round\ttarget\trc\tsec\tran\tpassed\tfailed\tskipped\tfailures\n' >"$SUMMARY"
: >"$OUT/console.log"
{
  echo "== wsl run start=$(date '+%F %T') =="
  echo "== host=$(uname -sr) g++=$(g++ --version | head -1)"
  echo "== exe sha256:"
  sha256sum build-linux/test/replica_app_test build-linux/test/s4_lifecycle_regression_test
  echo "== test src sha256:"
  sha256sum test/replica/replica_app_test.cpp test/replica/s4_lifecycle_regression_test.cpp
  echo "== timeout=240s, fresh TMPDIR per (round,target)"
} | tee "$OUT/run_meta.txt"

for r in 1 2 3; do
  for t in replica_app_test s4_lifecycle_regression_test; do
    log="$OUT/r${r}_${t}.log"
    tempdir="/tmp/p5_testfix_wsl/${t}${r}"
    rm -rf "$tempdir"
    mkdir -p "$tempdir"
    start=$(date +%s)
    TMPDIR="$tempdir" timeout 240 "./build-linux/test/$t" --gtest_brief=1 >"$log" 2>&1 </dev/null
    rc=$?
    sec=$(( $(date +%s) - start ))
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
    failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
    skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
    failures=$(grep -E '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$log" | sed -E 's/^\[  FAILED  \] //' | tr '\n' ';')
    [ -z "${ran:-}" ] && ran=0
    [ -z "${passed:-}" ] && passed=0
    [ -z "${failed:-}" ] && failed=0
    [ -z "${skipped:-}" ] && skipped=0
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$r" "$t" "$rc" "$sec" "$ran" "$passed" "$failed" "$skipped" "$failures" >>"$SUMMARY"
    printf 'round=%s %-32s rc=%-3s %3ss ran=%-3s pass=%-3s fail=%-2s skip=%-2s failures=[%s]\n' \
      "$r" "$t" "$rc" "$sec" "$ran" "$passed" "$failed" "$skipped" "$failures" | tee -a "$OUT/console.log"
    if [ "$failed" != "0" ] || [ "$rc" != "0" ]; then
      { echo "===== r${r} ${t} (rc=$rc failed=$failed) ====="; sed -n '/\[  FAILED  \]/,$p' "$log"; echo; } >>"$OUT/failures_detail.txt"
    fi
  done
done
echo "== wsl run done=$(date '+%F %T') ==" | tee -a "$OUT/console.log"
awk -F'\t' 'NR>1 {ran+=$5; pass+=$6; fail+=$7; skip+=$8; bad+=($3!=0 || $7!=0)} END {printf "TOTALS runs=%d ran=%d passed=%d failed=%d skipped=%d bad_runs=%d\n", NR-1, ran, pass, fail, skip, bad}' "$SUMMARY" | tee "$OUT/totals.txt"
