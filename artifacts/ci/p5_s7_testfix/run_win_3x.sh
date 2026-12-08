#!/usr/bin/env bash
# P5 S7 Windows 4 例修复验证：Windows build 的 replica_app_test / s4_lifecycle_regression_test 各跑 3 轮。
# 每轮每个 target 一个干净 TEMP/TMP 目录 + 240s 超时看门狗；产出 log/xml/summary.tsv。
set -uo pipefail
ROOT="/c/Users/Administrator/Desktop/bustub-master"
OUT="$ROOT/artifacts/ci/p5_s7_testfix/windows_3x"
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p5_testfix_win"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p5_testfix_win"
rm -rf "$OUT" "$TEMP_MSYS_BASE"
mkdir -p "$OUT" "$TEMP_MSYS_BASE"
cd "$ROOT" || exit 1

SUMMARY="$OUT/summary.tsv"
printf 'round\ttarget\trc\tsec\tran\tpassed\tfailed\tskipped\tfailures\n' >"$SUMMARY"
: >"$OUT/console.log"
{
  echo "== win run start=$(date '+%F %T') =="
  echo "== host=$(uname -s) g++=$("C:/mingw/mingw-w64-gcc-13.2-stable-r40/bin/g++.exe" --version 2>/dev/null | head -1)"
  echo "== exe sha256:"
  sha256sum build/test/replica_app_test.exe build/test/s4_lifecycle_regression_test.exe
  echo "== test src sha256:"
  sha256sum test/replica/replica_app_test.cpp test/replica/s4_lifecycle_regression_test.cpp
  echo "== timeout=240s, fresh TEMP per (round,target)"
} | tee "$OUT/run_meta.txt"

for r in 1 2 3; do
  for t in replica_app_test s4_lifecycle_regression_test; do
    log="$OUT/r${r}_${t}.log"
    xml="$OUT/r${r}_${t}.xml"
    xml_win="C:/Users/Administrator/Desktop/bustub-master/artifacts/ci/p5_s7_testfix/windows_3x/r${r}_${t}.xml"
    tempdir="$TEMP_MSYS_BASE/${t}${r}"
    rm -rf "$tempdir"
    mkdir -p "$tempdir"
    start=$(date +%s)
    TEMP="$TEMP_WIN_BASE/${t}${r}" TMP="$TEMP_WIN_BASE/${t}${r}" TMPDIR="" \
      timeout 240 "./build/test/$t.exe" --gtest_brief=1 --gtest_output="xml:$xml_win" >"$log" 2>&1 </dev/null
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
echo "== win run done=$(date '+%F %T') ==" | tee -a "$OUT/console.log"
awk -F'\t' 'NR>1 {ran+=$5; pass+=$6; fail+=$7; skip+=$8; bad+=($3!=0 || $7!=0)} END {printf "TOTALS runs=%d ran=%d passed=%d failed=%d skipped=%d bad_runs=%d\n", NR-1, ran, pass, fail, skip, bad}' "$SUMMARY" | tee "$OUT/totals.txt"
