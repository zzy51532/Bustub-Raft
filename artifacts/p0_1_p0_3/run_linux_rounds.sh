#!/usr/bin/env bash
# 追加 Linux 轮次（2/3），只重跑，不改构建。
set -u
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
for run in 2 3; do
  OUT="$ROOT/artifacts/p0_1_p0_3/linux_run$run"
  BUILD="$ROOT/build-linux"
  rm -rf "$OUT"; mkdir -p "$OUT"
  : > "$OUT/summary.txt"
  overall=0
  for t in wal_log_test install_atomicity_test wal_timeline_test object_store_test crash_matrix_smoke_test; do
    TD=$(mktemp -d /tmp/p0_1_linux.XXXXXX)
    TMPDIR="$TD" timeout 300 "$BUILD/test/$t" --gtest_output="xml:$OUT/$t.xml" > "$OUT/$t.log" 2>&1 < /dev/null
    rc=$?
    [ "$rc" != "0" ] && overall=1
    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); passed=${passed:-0}
    failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); failed=${failed:-0}
    if [ "$failed" = "0" ]; then failed=$(grep -cE '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$OUT/$t.log" || true); fi
    skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); skipped=${skipped:-0}
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$OUT/$t.log" | grep -oE '[0-9]+' | tail -1); ran=${ran:-0}
    echo "$t rc=$rc ran=$ran passed=$passed failed=$failed skipped=$skipped" | tee -a "$OUT/summary.txt"
    rm -rf "$TD"
  done
  echo "linux_run$run overall_rc=$overall"
done
