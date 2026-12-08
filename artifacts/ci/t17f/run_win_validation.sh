#!/usr/bin/env bash
# T17-F Windows 验证驱动：snapshot_state_test 修复后的复跑证据。
#   1) 10 次顺序运行，每次一个**独立、干净**的 %TEMP%（任务卡要求）；
#   2) 5 轮 × 2 个进程并发，共享同一个 %TEMP%（复现 flake 的场景，修复前必红）。
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
EXE="$ROOT/build/test/snapshot_state_test.exe"
OUT="$ROOT/artifacts/ci/t17f/win_runs"
ISO_ROOT="/c/Users/Administrator/AppData/Local/Temp/t17f_iso"
SHARED="/c/Users/Administrator/AppData/Local/Temp/t17f_shared_green"
mkdir -p "$OUT"

echo "== A. 10x sequential, independent fresh %TEMP% ==" | tee "$OUT/summary.txt"
for i in $(seq 1 10); do
  iso="$ISO_ROOT/temp_run$i"
  rm -rf "$iso"
  mkdir -p "$iso"
  win_iso="C:\\Users\\Administrator\\AppData\\Local\\Temp\\t17f_iso\\temp_run$i"
  TEMP="$win_iso" TMP="$win_iso" "$EXE" --gtest_brief=1 >"$OUT/iso_run$i.log" 2>&1
  rc=$?
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$OUT/iso_run$i.log" | grep -oE '[0-9]+' | tail -1)
  failed=$(grep -cE '^\[  FAILED  \]' "$OUT/iso_run$i.log")
  printf 'iso_run%-2s rc=%s passed=%s failed_lines=%s\n' "$i" "$rc" "${passed:-0}" "$failed" | tee -a "$OUT/summary.txt"
done

echo "== B. 5 rounds x 2 concurrent processes, shared single %TEMP% ==" | tee -a "$OUT/summary.txt"
rm -rf "$SHARED"
mkdir -p "$SHARED"
win_shared='C:\Users\Administrator\AppData\Local\Temp\t17f_shared_green'
for r in $(seq 1 5); do
  TEMP="$win_shared" TMP="$win_shared" "$EXE" --gtest_brief=1 >"$OUT/conc_r${r}_a.log" 2>&1 &
  pa=$!
  TEMP="$win_shared" TMP="$win_shared" "$EXE" --gtest_brief=1 >"$OUT/conc_r${r}_b.log" 2>&1 &
  pb=$!
  wait "$pa"; ra=$?
  wait "$pb"; rb=$?
  printf 'conc_r%s a_rc=%s b_rc=%s\n' "$r" "$ra" "$rb" | tee -a "$OUT/summary.txt"
done

echo "== retry/error log lines in all logs ==" | tee -a "$OUT/summary.txt"
grep -h "\[snapshot_store\]" "$OUT"/*.log | sort | uniq -c | tee -a "$OUT/summary.txt" || echo "(none)" | tee -a "$OUT/summary.txt"
echo "== done $(date '+%F %T') ==" | tee -a "$OUT/summary.txt"
