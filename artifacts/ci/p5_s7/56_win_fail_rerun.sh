#!/usr/bin/env bash
# S7 follow-up: classify the 2 failing Windows targets (deterministic vs flake) with 2 extra rounds.
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
OUT="$ROOT/artifacts/ci/p5_s7/windows_tests_rerun"
rm -rf "$OUT"; mkdir -p "$OUT"
cd "$ROOT" || exit 1
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p5_s7_win_rerun"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p5_s7_win_rerun"
rm -rf "$TEMP_MSYS_BASE"; mkdir -p "$TEMP_MSYS_BASE"
for r in 2 3; do
  for t in replica_app_test s4_lifecycle_regression_test; do
    log="$OUT/r${r}_${t}.log"
    mkdir -p "$TEMP_MSYS_BASE/$t$r"
    start=$(date +%s)
    TEMP="$TEMP_WIN_BASE/$t$r" TMP="$TEMP_WIN_BASE/$t$r" TMPDIR="" \
      timeout 240 "./build/test/$t.exe" --gtest_brief=1 >"$log" 2>&1 </dev/null
    rc=$?
    dur=$(( $(date +%s) - start ))
    failures=$(grep -E '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$log" | sed -E 's/^\[  FAILED  \] //')
    echo "round=$r $t rc=$rc ${dur}s failures=[$(echo "$failures" | tr '\n' ';')]" | tee -a "$OUT/console.log"
  done
done
