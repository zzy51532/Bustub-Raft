#!/usr/bin/env bash
# P0 最终验证：Windows 64 target 第 2 轮独立复跑（每进程独立 TEMP；XML 用 Windows 路径）。
# 只跑测试，不重新 configure/构建（build/ 已由 run_windows_verify.sh 构建好）。
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/p0_final"
LOG="$ART/logs"
OUT="$ART/win_tests_run2"
TARGETS_FILE="$ART/targets64.txt"
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p0_final_win/run2"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p0_final_win/run2"
TIMEOUT_S=300
mkdir -p "$LOG" "$OUT"
cd "$ROOT" || exit 1
rm -rf "$TEMP_MSYS_BASE"
mkdir -p "$TEMP_MSYS_BASE"
SUMMARY="$OUT/summary.tsv"
printf 'target\trc\tsec\tran\tpassed\tfailed\tskipped\txml_tests\txml_failures\txml_skipped\n' >"$SUMMARY"
: >"$OUT/console.log"
: >"$OUT/skips_detail.txt"
: >"$OUT/failures_detail.txt"
: >"$OUT/zero_case_targets.txt"
mapfile -t TARGETS <"$TARGETS_FILE"
for t in "${TARGETS[@]}"; do
  exe="build/test/$t.exe"
  log="$OUT/$t.log"
  xml_win="C:/Users/Administrator/Desktop/bustub-master/artifacts/p0_final/win_tests_run2/$t.xml"
  if [ ! -f "$exe" ]; then
    printf '%s\tMISSING\t0\t0\t0\t0\t0\t0\t0\t0\n' "$t" >>"$SUMMARY"
    continue
  fi
  mkdir -p "$TEMP_MSYS_BASE/$t"
  start=$(date +%s)
  TEMP="$TEMP_WIN_BASE/$t" TMP="$TEMP_WIN_BASE/$t" TMPDIR="" \
    timeout "$TIMEOUT_S" "$exe" --gtest_brief=1 --gtest_output="xml:$xml_win" >"$log" 2>&1 </dev/null
  rc=$?
  dur=$(( $(date +%s) - start ))
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1); ran=${ran:-0}
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); passed=${passed:-0}
  failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); failed=${failed:-0}
  skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); skipped=${skipped:-0}
  xt=$(grep -oE 'tests="[0-9]+"' "$xml_win" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xt=${xt:-0}
  xf=$(grep -oE 'failures="[0-9]+"' "$xml_win" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xf=${xf:-0}
  xs=$(grep -oE 'skipped="[0-9]+"' "$xml_win" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xs=${xs:-0}
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" "$xt" "$xf" "$xs" >>"$SUMMARY"
  [ "$rc" -eq 0 ] || echo "[FAIL rc=$rc] $t" | tee -a "$OUT/console.log"
  [ "$ran" -eq 0 ] && echo "$t" >>"$OUT/zero_case_targets.txt"
  if [ "$skipped" -gt 0 ]; then
    { echo "== $t (skipped=$skipped)"; grep -E '^\[  SKIPPED \]' "$log" || true; } >>"$OUT/skips_detail.txt"
  fi
  if [ "$failed" -gt 0 ]; then
    { echo "== $t (failed=$failed)"; grep -E '^\[  FAILED  \]' "$log" || true; } >>"$OUT/failures_detail.txt"
  fi
done
echo "win run2 done: $(date '+%F %T')"
cat "$SUMMARY"
