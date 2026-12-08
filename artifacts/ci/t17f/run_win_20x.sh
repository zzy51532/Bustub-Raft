#!/usr/bin/env bash
# T17-F Windows 加固复跑：20 次顺序运行，每次独立干净 %TEMP%。
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
EXE="$ROOT/build/test/snapshot_state_test.exe"
OUT="$ROOT/artifacts/ci/t17f/win_runs20"
ISO_ROOT="/c/Users/Administrator/AppData/Local/Temp/t17f_iso20"
mkdir -p "$OUT"
: >"$OUT/summary.txt"
for i in $(seq 1 20); do
  iso="$ISO_ROOT/temp_run$i"
  rm -rf "$iso"; mkdir -p "$iso"
  win_iso="C:\\Users\\Administrator\\AppData\\Local\\Temp\\t17f_iso20\\temp_run$i"
  TEMP="$win_iso" TMP="$win_iso" "$EXE" --gtest_brief=1 >"$OUT/run$i.log" 2>&1
  rc=$?
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$OUT/run$i.log" | grep -oE '[0-9]+' | tail -1)
  failed=$(grep -cE '^\[  FAILED  \]' "$OUT/run$i.log")
  retries=$(grep -c '\[snapshot_store\]' "$OUT/run$i.log")
  printf 'run%-2s rc=%s passed=%s failed_lines=%s retry_logs=%s\n' "$i" "$rc" "${passed:-0}" "$failed" "$retries" | tee -a "$OUT/summary.txt"
done
echo "== retry detail ==" | tee -a "$OUT/summary.txt"
grep -h "\[snapshot_store\]" "$OUT"/*.log | sed -E 's/ path=[^ ]*//' | sort | uniq -c | tee -a "$OUT/summary.txt"
echo "== done $(date '+%F %T') ==" | tee -a "$OUT/summary.txt"
