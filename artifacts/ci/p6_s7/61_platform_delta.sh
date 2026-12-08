#!/usr/bin/env bash
# P6 S7: Linux (build-linux CI base logs) vs Windows per-target gtest case delta for the same 50 CI targets.
set -uo pipefail
ART=/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p6_s7
WIN=$ART/windows_tests/summary.tsv
LOGS=$ART/wsl_tmp_logs
OUT=$ART/platform_delta.tsv
printf 'target\tlinux_ran\twin_ran\twin_pass\twin_fail\twin_skip\tdelta\n' >"$OUT"
lsum=0; wsum=0; wpass=0; wfail=0; wskip=0
while IFS= read -r t; do
  [ -z "$t" ] && continue
  f="$LOGS/ci_base_${t}.log"
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$f" 2>/dev/null | grep -oE '[0-9]+' | tail -1)
  [ -z "${ran:-}" ] && ran=0
  line=$(grep -P "^${t}\t" "$WIN" 2>/dev/null | head -1 | sed 's/\r$//' || true)
  wr=$(printf '%s' "$line" | cut -f4); wp=$(printf '%s' "$line" | cut -f5)
  wf=$(printf '%s' "$line" | cut -f6); ws=$(printf '%s' "$line" | cut -f7)
  [ -z "${wr:-}" ] && wr=0; [ -z "${wp:-}" ] && wp=0; [ -z "${wf:-}" ] && wf=0; [ -z "${ws:-}" ] && ws=0
  d=$((ran - wr))
  lsum=$((lsum + ran)); wsum=$((wsum + wr)); wpass=$((wpass + wp)); wfail=$((wfail + wf)); wskip=$((wskip + ws))
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$t" "$ran" "$wr" "$wp" "$wf" "$ws" "$d" >>"$OUT"
done <"$ART/ci_targets_50.txt"
{
  echo
  echo "linux_cases=$lsum windows_ran=$wsum windows_passed=$wpass windows_failed=$wfail windows_skipped=$wskip compiled_out_delta=$((lsum - wsum))"
  echo
  echo "== targets with non-zero delta (compiled out / guarded on Windows) =="
  awk -F'\t' 'NR>1 && $7!=0 {printf "%-32s linux=%-3s win=%-3s delta=%s\n", $1, $2, $3, $7}' "$OUT"
  echo
  echo "== targets failing on Windows =="
  awk -F'\t' 'NR>1 && ($5>0 || $6>0) {printf "%-32s ran=%-3s pass=%-3s fail=%-2s skip=%s\n", $1, $3, $4, $5, $6}' "$OUT" || true
} | tee "$ART/platform_delta_summary.txt"
