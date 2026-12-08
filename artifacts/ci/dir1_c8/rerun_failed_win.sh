#!/usr/bin/env bash
# 方向一 C8：Windows 上 4 个失败 target 的隔离复跑（确认是否确定性失败、收集完整输出）。
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/dir1_c8"
OUT="$ART/win_tests/rerun"
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/dir1_c8_win/rerun"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/dir1_c8_win/rerun"
rm -rf "$OUT" "$TEMP_MSYS_BASE"
mkdir -p "$OUT" "$TEMP_MSYS_BASE"
cd "$ROOT" || exit 1
TARGETS="object_store_test wal_timeline_test crash_matrix_smoke_test install_atomicity_test"
for t in $TARGETS; do
  mkdir -p "$TEMP_MSYS_BASE/$t"
  TEMP="$TEMP_WIN_BASE/$t" TMP="$TEMP_WIN_BASE/$t" TMPDIR="" \
    ./build/test/$t.exe > "$OUT/$t.log" 2>&1 < /dev/null
  rc=$?
  echo "===== $t rc=$rc ====="
  grep -E "^\[  FAILED|^\[  PASSED|^\[  SKIPPED|^\[==========\]" "$OUT/$t.log" | tail -6
done
