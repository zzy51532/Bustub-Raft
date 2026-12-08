#!/usr/bin/env bash
# P4c baseline: run coverage targets and capture lcov data.
#
# Usage: cov_run.sh <tag>
#   tag = "base50"  -> only the 50 ci.sh TARGETS
#         "withp7"  -> 50 TARGETS + P7 test binaries (archive_coordinator/wal_timeline/s3_*)
#
# Expects build-cov already built. Writes info files under artifacts/ci/p7_p4c/.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
TAG="${1:?tag required}"
OUT="$ROOT/artifacts/ci/p7_p4c"
LOGDIR="$OUT/logs_$TAG"
mkdir -p "$LOGDIR"
TARGETS=$(sed -n 's/^TARGETS=(\(.*\))$/\1/p' scripts/linux/ci.sh)
IGN="inconsistent,corrupt,missing,unused,source,mismatch,negative,gcov,format,deprecated"

if [ "$TAG" = "base50" ]; then
  find build-cov -name '*.gcda' -delete
fi

fail=0
run_one() {
  local exe="$1" name="$2"
  if [ ! -x "$exe" ]; then
    echo "MISSING $exe" | tee -a "$LOGDIR/run.log"
    fail=1
    return
  fi
  if ! "$exe" --gtest_brief=1 >"$LOGDIR/$name.log" 2>&1; then
    echo "FAILED $name (see $LOGDIR/$name.log)" | tee -a "$LOGDIR/run.log"
    fail=1
  fi
}

echo "== $TAG: running 50 ci TARGETS" | tee -a "$LOGDIR/run.log"
for t in $TARGETS; do
  run_one "./build-cov/test/$t" "$t"
done

if [ "$TAG" = "withp7" ]; then
  echo "== $TAG: running P7 tests not in ci TARGETS" | tee -a "$LOGDIR/run.log"
  for t in archive_coordinator_test wal_timeline_test s3_internal_test s3_sigv4_test s3_object_store_e2e_test; do
    run_one "./build-cov/test/$t" "$t"
  done
  if [ -x ./build-cov/bin/bustub-pitr-test ]; then
    echo "== $TAG: running tools/bustub-pitr self test" | tee -a "$LOGDIR/run.log"
    if ! ./build-cov/bin/bustub-pitr-test >"$LOGDIR/bustub-pitr-test.log" 2>&1; then
      echo "FAILED bustub-pitr-test" | tee -a "$LOGDIR/run.log"
      fail=1
    fi
  fi
fi
echo "TEST_FAIL=$fail" | tee -a "$LOGDIR/run.log"

capture() {
  local name="$1"
  local full="/tmp/p4c_${TAG}_${name}_full.info"
  local combined="$OUT/${TAG}_${name}_combined.info"
  lcov --capture --directory build-cov --output-file "$full" --rc branch_coverage=1 \
    --ignore-errors "$IGN" >/dev/null 2>&1 || echo "WARN capture $name rc=$?" | tee -a "$LOGDIR/run.log"
  lcov --extract "$full" "$ROOT/src/replication/*" --output-file /tmp/p4c_${TAG}_${name}_repl.info \
    --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || true
  lcov --extract "$full" "$ROOT/src/bustub_replica/*" --output-file /tmp/p4c_${TAG}_${name}_replica.info \
    --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || true
  lcov --extract "$full" "$ROOT/tools/bustub-pitr/*" --output-file /tmp/p4c_${TAG}_${name}_pitr.info \
    --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || true
  lcov -a /tmp/p4c_${TAG}_${name}_repl.info -a /tmp/p4c_${TAG}_${name}_replica.info \
    -o "$combined" --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || true
  echo "---- $name: replication ----" | tee -a "$LOGDIR/summary.txt"
  lcov --summary /tmp/p4c_${TAG}_${name}_repl.info --rc branch_coverage=1 --ignore-errors "$IGN" 2>/dev/null \
    | grep -E "lines|functions|branches" | tee -a "$LOGDIR/summary.txt"
  echo "---- $name: bustub_replica ----" | tee -a "$LOGDIR/summary.txt"
  lcov --summary /tmp/p4c_${TAG}_${name}_replica.info --rc branch_coverage=1 --ignore-errors "$IGN" 2>/dev/null \
    | grep -E "lines|functions|branches" | tee -a "$LOGDIR/summary.txt"
  echo "---- $name: replication+bustub_replica ----" | tee -a "$LOGDIR/summary.txt"
  lcov --summary "$combined" --rc branch_coverage=1 --ignore-errors "$IGN" 2>/dev/null \
    | grep -E "lines|functions|branches" | tee -a "$LOGDIR/summary.txt"
  if [ -s /tmp/p4c_${TAG}_${name}_pitr.info ]; then
    echo "---- $name: tools/bustub-pitr ----" | tee -a "$LOGDIR/summary.txt"
    lcov --summary /tmp/p4c_${TAG}_${name}_pitr.info --rc branch_coverage=1 --ignore-errors "$IGN" 2>/dev/null \
      | grep -E "lines|functions|branches" | tee -a "$LOGDIR/summary.txt"
  fi
}

rm -f "$LOGDIR/summary.txt"
capture "src"
echo "DONE $TAG"
