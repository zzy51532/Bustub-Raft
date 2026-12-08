#!/usr/bin/env bash
# P0-1/P0-3：在 build-linux 上跑 5 个 target（WSL 内执行）。
set -u
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/p0_1_p0_3/linux_run${1:-1}"
BUILD="$ROOT/build-linux"
rm -rf "$OUT"; mkdir -p "$OUT"
: > "$OUT/summary.txt"
overall=0
for t in wal_log_test install_atomicity_test wal_timeline_test object_store_test crash_matrix_smoke_test; do
  TD=$(mktemp -d /tmp/p0_1_linux.XXXXXX)
  start=$(date +%s)
  TMPDIR="$TD" timeout 300 "$BUILD/test/$t" --gtest_output="xml:$OUT/$t.xml" > "$OUT/$t.log" 2>&1 < /dev/null
  rc=$?
  dur=$(( $(date +%s) - start ))
  [ "$rc" != "0" ] && overall=1
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); passed=${passed:-0}
  failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); failed=${failed:-0}
  if [ "$failed" = "0" ]; then failed=$(grep -cE '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$OUT/$t.log" || true); fi
  skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); skipped=${skipped:-0}
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); ran=${ran:-0}
  echo "$t rc=$rc ${dur}s ran=$ran passed=$passed failed=$failed skipped=$skipped" | tee -a "$OUT/summary.txt"
  rm -rf "$TD"
done
echo "linux_run${1:-1} overall_rc=$overall"
