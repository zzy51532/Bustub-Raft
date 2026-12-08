#!/usr/bin/env bash
# P6 S7: 5 P6 tests x 3 rounds on Linux (4 gtest targets + pitr_test.py e2e).
#   object_store_test (26) / snapshot_archiver_test (6) / wal_archive_test (19) /
#   replica_archive_service_test (16) / pitr_test.py (15 cases)
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ART=$ROOT/artifacts/ci/p6_s7
BUILD_DIR=$ROOT/build-linux
OUT=$ART/tests3x
cd "$ROOT" || exit 1
rm -rf "$OUT"; mkdir -p "$OUT"
LOG="$OUT/console.log"
: >"$OUT/summary.tsv"
: >"$OUT/failures_detail.txt"
TARGETS=(object_store_test snapshot_archiver_test wal_archive_test replica_archive_service_test)
FAILED=0

log() { printf '%s\n' "$*" | tee -a "$LOG"; }
gcount() { # file pattern
  grep -oE "$2" "$1" | grep -oE '[0-9]+' | tail -1
}

printf 'kind\ttarget\tround\trc\tsec\tran\tpassed\tfailed\tskipped\n' >>"$OUT/summary.tsv"

log "== build P6 targets + tools (incremental) =="
cmake --build "$BUILD_DIR" -j"$(nproc)" --target "${TARGETS[@]}" replicationd raftctl bustub-replica bustub-sql-client >"$OUT/build.log" 2>&1
log "build_rc=$?"

total_runs=0; total_cases=0; total_fail=0
for round in 1 2 3; do
  for t in "${TARGETS[@]}"; do
    logdir="$OUT/${t}_r${round}"
    mkdir -p "$logdir"
    start=$(date +%s)
    "$BUILD_DIR/test/$t" --gtest_brief=1 >"$logdir/run.log" 2>&1
    rc=$?
    sec=$(( $(date +%s) - start ))
    ran=$(gcount "$logdir/run.log" '^\[==========\] [0-9]+ tests? from')
    passed=$(gcount "$logdir/run.log" '^\[  PASSED  \] [0-9]+ tests?')
    failed=$(gcount "$logdir/run.log" '^\[  FAILED  \] [0-9]+ tests?')
    skipped=$(gcount "$logdir/run.log" '^\[  SKIPPED \] [0-9]+ tests?')
    [ -z "${ran:-}" ] && ran=0
    [ -z "${passed:-}" ] && passed=0
    [ -z "${failed:-}" ] && failed=0
    [ -z "${skipped:-}" ] && skipped=0
    printf 'gtest\t%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n' "$t" "$round" "$rc" "$sec" "$ran" "$passed" "$failed" "$skipped" >>"$OUT/summary.tsv"
    total_runs=$((total_runs + 1)); total_cases=$((total_cases + passed)); total_fail=$((total_fail + failed))
    if [ "$rc" -ne 0 ] || [ "$failed" -ne 0 ]; then
      FAILED=1
      { echo "FAIL gtest $t round=$round rc=$rc"; tail -25 "$logdir/run.log"; } >>"$OUT/failures_detail.txt"
    fi
    log "[gtest r$round] $t rc=$rc sec=${sec}s ran=$ran passed=$passed failed=$failed skipped=$skipped"
  done

  # pitr_test.py (POSIX local e2e, 15 cases)
  logdir="$OUT/pitr_test_r${round}"
  mkdir -p "$logdir"
  start=$(date +%s)
  python3 "$ROOT/scripts/linux/pitr_test.py" --build-dir "$BUILD_DIR" >"$logdir/run.log" 2>&1
  rc=$?
  sec=$(( $(date +%s) - start ))
  total=$(grep -cE '^\[ *PASS *\]' "$logdir/run.log" 2>/dev/null || true)
  [ -z "${total:-}" ] && total=0
  passed=$(grep -cE '^\[ *PASS *\]' "$logdir/run.log" 2>/dev/null || true)
  failed=$(grep -cE '^\[ *FAIL *\]' "$logdir/run.log" 2>/dev/null || true)
  [ -z "${passed:-}" ] && passed=0
  [ -z "${failed:-}" ] && failed=0
  ran=15
  printf 'pitr\tpitr_test.py\t%d\t%d\t%d\t%d\t%d\t%d\t0\n' "$round" "$rc" "$sec" "$ran" "$passed" "$failed" >>"$OUT/summary.tsv"
  total_runs=$((total_runs + 1)); total_cases=$((total_cases + passed)); total_fail=$((total_fail + failed))
  if [ "$rc" -ne 0 ] || [ "$failed" -ne 0 ]; then
    FAILED=1
    { echo "FAIL pitr_test.py round=$round rc=$rc"; tail -40 "$logdir/run.log"; } >>"$OUT/failures_detail.txt"
  fi
  log "[pitr r$round] pitr_test.py rc=$rc sec=${sec}s ran=$ran passed=$passed failed=$failed"
done

{
  echo "TEST_RUNS=$total_runs"
  echo "TEST_CASES_PASSED=$total_cases"
  echo "TEST_CASES_FAILED=$total_fail"
} >"$OUT/totals.txt"
log "TOTALS: runs=$total_runs passed=$total_cases failed=$total_fail"
if [ "$FAILED" -ne 0 ]; then log "RESULT: FAILED"; exit 1; fi
log "RESULT: PASS"
