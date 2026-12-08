#!/usr/bin/env bash
# Summarize per-target gtest outcomes from the copied CI logs (base/asan/tsan/ubsan).
set -uo pipefail
DIR=/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p5_s7/wsl_tmp_logs
OUT=/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p5_s7
for cfg in base asan tsan ubsan; do
  runs=0; tot=0; pass=0; skip=0; fail=0; nz=0
  : >"$OUT/${cfg}_per_target.tsv"
  for log in "$DIR/ci_${cfg}_"*.log; do
    t=$(basename "$log" | sed -e "s/^ci_${cfg}_//" -e 's/\.log$//')
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
    p=$(grep -oE '^\[  PASSED  \] [0-9]+ test' "$log" | grep -oE '[0-9]+' | tail -1)
    s=$(grep -oE '^\[  SKIPPED \] [0-9]+ test' "$log" | grep -oE '[0-9]+' | tail -1)
    f=$(grep -cE '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$log")
    [ -z "${ran:-}" ] && ran=0
    [ -z "${p:-}" ] && p=0
    [ -z "${s:-}" ] && s=0
    runs=$((runs + 1)); tot=$((tot + ran)); pass=$((pass + p)); skip=$((skip + s)); fail=$((fail + f))
    [ "$f" != "0" ] && nz=$((nz + 1))
    printf '%s\t%s\t%s\t%s\t%s\n' "$t" "$ran" "$p" "$s" "$f" >>"$OUT/${cfg}_per_target.tsv"
  done
  echo "$cfg targets=$runs cases=$tot passed=$pass skipped=$skip failed=$fail failed_targets=$nz"
done
echo
echo "== per-config error markers =="
for pat in "ERROR: AddressSanitizer" "ERROR: LeakSanitizer" "WARNING: ThreadSanitizer" "runtime error:"; do
  n=$(grep -l "$pat" "$DIR"/ci_*.log 2>/dev/null | wc -l)
  echo "$pat => $n log(s)"
done
echo
echo "== build logs =="
for f in "$DIR"/ci_build_*.log; do printf '%s: %s\n' "$(basename "$f")" "$(tail -2 "$f" | tr '\n' ' ')"; done
echo
echo "== valgrind =="
grep -E "ERROR SUMMARY|definitely lost|indirectly lost|All heap blocks" "$DIR/ci_valgrind.log" 2>/dev/null || echo "no valgrind log lines"
