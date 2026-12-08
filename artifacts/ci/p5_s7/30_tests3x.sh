#!/usr/bin/env bash
# S7: run the 8 Phase-5-new CI targets 3 rounds each (Linux build-linux/RelWithDebInfo).
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p5_s7/tests3x
rm -rf "$OUT"; mkdir -p "$OUT"
cd "$ROOT" || exit 1

TARGETS=(replica_config_test replica_builder_test replica_app_test replica_embedded_test \
         replica_no_setter_after_start_test replica_sql_e2e_test log_recovery_test \
         s4_lifecycle_regression_test)
printf 'target\tround\trc\tsec\tran\tpassed\tfailed\tskipped\n' >"$OUT/summary.tsv"

for round in 1 2 3; do
  for t in "${TARGETS[@]}"; do
    log="$OUT/r${round}_${t}.log"
    start=$(date +%s)
    timeout 300 "./build-linux/test/$t" --gtest_brief=1 >"$log" 2>&1
    rc=$?
    dur=$(( $(date +%s) - start ))
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
    failed=$(grep -cE '^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$log")
    skipped=$(grep -cE '^\[  SKIPPED \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+' "$log")
    [ -z "${ran:-}" ] && ran=0
    [ -z "${passed:-}" ] && passed=0
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$t" "$round" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" >>"$OUT/summary.tsv"
    printf 'round=%s %-32s rc=%-3s %3ss ran=%-3s pass=%-3s fail=%-2s skip=%-2s\n' \
      "$round" "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped"
    if [ "$rc" != "0" ]; then
      { echo "===== round=$round $t rc=$rc ====="; tail -40 "$log"; echo; } >>"$OUT/failures_detail.txt"
    fi
  done
done

echo "--- totals ---"
awk -F'\t' 'NR>1 {runs++; if($3!=0) bad++; ran+=$5; pass+=$6; fail+=$7; skip+=$8} END {printf "runs=%d nonzero_rc=%d ran=%d passed=%d failed=%d skipped=%d\n", runs, bad, ran, pass, fail, skip}' "$OUT/summary.tsv" | tee "$OUT/totals.txt"
