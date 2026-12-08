#!/usr/bin/env bash
# P0-1/P0-3：Windows（MinGW build/）跑 5 个 target，3 轮。每个 target 独立 TEMP。
set -u
ROOT=/c/Users/Administrator/Desktop/bustub-master
for run in 1 2 3; do
  OUT="$ROOT/artifacts/p0_1_p0_3/win_integrated_run$run"
  TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p0_1_p0_3_win/integrated_run$run"
  TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p0_1_p0_3_win/integrated_run$run"
  rm -rf "$OUT" "$TEMP_MSYS_BASE"; mkdir -p "$OUT" "$TEMP_MSYS_BASE"
  : > "$OUT/summary.txt"
  overall=0
  for t in wal_log_test install_atomicity_test wal_timeline_test object_store_test crash_matrix_smoke_test; do
    mkdir -p "$TEMP_MSYS_BASE/$t"
    TMP="$TEMP_WIN_BASE/$t" TEMP="$TEMP_WIN_BASE/$t" timeout 300 "$ROOT/build/test/$t.exe" \
      --gtest_output="xml:$OUT/$t.xml" > "$OUT/$t.log" 2>&1 < /dev/null
    rc=$?
    [ "$rc" != "0" ] && overall=1
    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); passed=${passed:-0}
    failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); failed=${failed:-0}
    if [ "$failed" = "0" ]; then failed=$(grep -cE '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$OUT/$t.log" || true); fi
    skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); skipped=${skipped:-0}
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); ran=${ran:-0}
    echo "$t rc=$rc ran=$ran passed=$passed failed=$failed skipped=$skipped" >> "$OUT/summary.txt"
  done
  echo "===== windows integrated run$run (overall_rc=$overall) ====="
  cat "$OUT/summary.txt"
done
