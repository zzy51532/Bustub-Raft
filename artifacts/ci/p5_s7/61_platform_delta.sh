#!/usr/bin/env bash
# S7: Linux (build-linux) vs Windows per-target gtest case delta for the same 46 CI targets.
set -uo pipefail
DIR=/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p5_s7
WIN=$DIR/windows_tests/summary.tsv
printf 'target\tlinux_ran\twin_ran\twin_pass\twin_fail\twin_skip\tdelta\n' >"$DIR/platform_delta.tsv"
lsum=0; wsum=0; wpass=0; wfail=0; wskip=0
while IFS=$'\t' read -r t ran pass skip fail; do
  [ "$t" = "target" ] && continue
  line=$(grep -P "^$t\t" "$WIN" || true)
  wr=$(printf '%s' "$line" | cut -f4)
  wp=$(printf '%s' "$line" | cut -f5)
  wf=$(printf '%s' "$line" | cut -f6)
  ws=$(printf '%s' "$line" | cut -f7)
  [ -z "${wr:-}" ] && wr=0
  [ -z "${wp:-}" ] && wp=0
  [ -z "${wf:-}" ] && wf=0
  [ -z "${ws:-}" ] && ws=0
  d=$((ran - wr))
  lsum=$((lsum + ran)); wsum=$((wsum + wr)); wpass=$((wpass + wp)); wfail=$((wfail + wf)); wskip=$((wskip + ws))
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$t" "$ran" "$wr" "$wp" "$wf" "$ws" "$d" >>"$DIR/platform_delta.tsv"
done <"$DIR/base_per_target.tsv"
{
  echo
  echo "linux_cases=$lsum windows_ran=$wsum windows_passed=$wpass windows_failed=$wfail windows_skipped=$wskip compiled_out_delta=$((lsum - wsum))"
  echo
  echo "== targets with non-zero delta (compiled out on Windows) =="
  awk -F'\t' 'NR>1 && $7!=0 {printf "%-32s linux=%-3s win=%-3s delta=%s\n", $1, $2, $3, $7}' "$DIR/platform_delta.tsv"
} | tee "$DIR/platform_delta_summary.txt"
