#!/usr/bin/env bash
# P6 S7: run the 50 CI test executables on Windows (non-POSIX path; POSIX-only cases are compiled out / GTEST_SKIP).
# Every test process gets a fresh TEMP/TMP dir; git-bash `timeout` watchdog per target.
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/p6_s7"
OUT="$ART/windows_tests"
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p6_s7_win"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p6_s7_win"
rm -rf "$OUT" "$TEMP_MSYS_BASE"
mkdir -p "$OUT" "$TEMP_MSYS_BASE"
cd "$ROOT" || exit 1

mapfile -t TARGETS < "$ART/ci_targets_50.txt"
TARGETS=("${TARGETS[@]//$'\r'/}")
echo "windows_test_targets=${#TARGETS[@]}"

SUMMARY="$OUT/summary.tsv"
printf 'target\trc\tsec\tran\tpassed\tfailed\tskipped\txml_tests\txml_failures\txml_skipped\n' > "$SUMMARY"
TIMEOUT_S=240
: > "$OUT/console.log"
: > "$OUT/skips_detail.txt"
: > "$OUT/failures_detail.txt"
{
  echo "== run start=$(date '+%F %T')"
  echo "== TEMP base(win)=$TEMP_WIN_BASE"
  echo "== cwd=$ROOT"
  echo "== gtest args: --gtest_brief=1 --gtest_output=xml:<OUT>/<target>.xml"
  echo "== timeout=${TIMEOUT_S}s"
  echo "== platform: $(uname -s) ; g++ $(g++ --version | head -1)"
} | tee "$OUT/run_meta.txt"

for t in "${TARGETS[@]}"; do
  [ -z "$t" ] && continue
  exe="build/test/$t.exe"
  log="$OUT/$t.log"
  xml="$OUT/$t.xml"
  xml_win="C:/Users/Administrator/Desktop/bustub-master/artifacts/ci/p6_s7/windows_tests/$t.xml"
  if [ ! -f "$exe" ]; then
    printf '%s\tMISSING\t0\t0\t0\t0\t0\t0\t0\t0\n' "$t" >> "$SUMMARY"
    echo "[MISSING] $t" | tee -a "$OUT/console.log"
    continue
  fi
  mkdir -p "$TEMP_MSYS_BASE/$t"
  start=$(date +%s)
  TEMP="$TEMP_WIN_BASE/$t" TMP="$TEMP_WIN_BASE/$t" TMPDIR="" \
    timeout "$TIMEOUT_S" "$exe" --gtest_brief=1 --gtest_output="xml:$xml_win" > "$log" 2>&1 < /dev/null
  rc=$?
  dur=$(( $(date +%s) - start ))
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
  failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
  skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
  xt=$(grep -oE 'tests="[0-9]+"' "$xml" 2>/dev/null | head -1 | grep -oE '[0-9]+')
  xf=$(grep -oE 'failures="[0-9]+"' "$xml" 2>/dev/null | head -1 | grep -oE '[0-9]+')
  xs=$(grep -oE 'skipped="[0-9]+"' "$xml" 2>/dev/null | head -1 | grep -oE '[0-9]+')
  [ -z "${ran:-}" ] && ran=0
  [ -z "${passed:-}" ] && passed=0
  [ -z "${failed:-}" ] && failed=0
  [ -z "${skipped:-}" ] && skipped=0
  [ -z "${xt:-}" ] && xt=-1
  [ -z "${xf:-}" ] && xf=-1
  [ -z "${xs:-}" ] && xs=-1
  if [ "$failed" = "0" ]; then
    failed_names=$(grep -cE '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$log")
    if [ "${failed_names:-0}" -gt 0 ]; then failed=$failed_names; fi
    if [ "${xf:-0}" -gt "${failed:-0}" ]; then failed=$xf; fi
  fi
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" "$xt" "$xf" "$xs" >> "$SUMMARY"
  printf '%-32s rc=%-3s %3ss ran=%-3s pass=%-3s fail=%-2s skip=%-2s (xml %s/%s/%s)\n' \
    "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" "$xt" "$xf" "$xs" | tee -a "$OUT/console.log"

  if [ "$failed" != "0" ]; then
    { echo "===== $t (rc=$rc) ====="; sed -n '/\[  FAILED  \]/,$p' "$log"; echo; } >> "$OUT/failures_detail.txt"
  fi
  if [ "$skipped" != "0" ] && [ -f "$xml" ]; then
    {
      echo "===== $t (skipped=$skipped) ====="
      grep -B1 '<skipped message' "$xml" | sed -e 's/<testcase name="\([^"]*\)".*/  case: \1/' \
        -e 's/.*<skipped message="\([^"]*\)".*/    reason: \1/' | grep -E 'case:|reason:'
    } >> "$OUT/skips_detail.txt"
  fi
done

echo "== done $(date '+%F %T')" | tee -a "$OUT/console.log"
awk -F'\t' 'NR>1 {ran+=$4; pass+=$5; fail+=$6; skip+=$7; bad=($2!=0)} END {printf "TOTALS targets=%d ran=%d passed=%d failed=%d skipped=%d nonzero_rc_targets=%d\n", NR-1, ran, pass, fail, skip, bad}' "$SUMMARY" | tee "$OUT/totals.txt"
