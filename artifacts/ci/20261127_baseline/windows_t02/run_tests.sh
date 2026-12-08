#!/usr/bin/env bash
# T02-Windows: run the 39 recovery/replica test executables, capture logs + XML.
# Run from repo root. Does not modify source/build inputs; only writes under
# artifacts/ci/20261127_baseline/windows_t02/.
set -u
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
OUT="$ROOT/artifacts/ci/20261127_baseline/windows_t02"
TLOG="$OUT/tests"
mkdir -p "$TLOG"
cd "$ROOT" || exit 1

TARGETS=(
  log_replication_test tcp_robustness_test replication_concurrency_test replication_protocol_test
  wal_file_test durability_test idempotency_test election_test snapshot_test snapshot_state_test
  chunked_snapshot_test partition_test log_store_test compaction_test symmetric_raft_test metrics_test
  startup_test fault_injection_test file_util_test wal_record_test log_test auth_test multi_node_test
  crash_matrix_test append_batch_test prevote_test fault_rpc_test linearizability_test cluster_faults_test
  dst_test wal_log_test sql_command_test sql_state_machine_test raft_state_test raft_node_test
  raft_p0_regression_test transport_port_test sql_replica_service_test log_recovery_test
)

: > "$TLOG/summary.tsv"
printf 'target\trc\tduration_s\ttests_ran\tsuites\tpassed\tfailed\tskipped\n' >> "$TLOG/summary.tsv"

for t in "${TARGETS[@]}"; do
  exe="build/test/${t}.exe"
  log="$TLOG/${t}.log"
  xml="$TLOG/${t}.xml"
  if [ ! -f "$exe" ]; then
    printf '%s\tMISSING\t0\t0\t0\t0\t0\t0\n' "$t" >> "$TLOG/summary.tsv"
    continue
  fi
  start=$(date +%s)
  timeout 240 "$exe" --gtest_brief=1 --gtest_output="xml:${xml}" > "$log" 2>&1
  rc=$?
  end=$(date +%s)
  dur=$((end - start))
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
  suites=$(grep -oE '^\[==========\] [0-9]+ tests? from [0-9]+ test suites?' "$log" | grep -oE 'from [0-9]+' | grep -oE '[0-9]+')
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
  failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
  skipped=$(grep -cE '^\[  SKIPPED \]' "$log")
  [ -z "$ran" ] && ran=0
  [ -z "$suites" ] && suites=0
  [ -z "$passed" ] && passed=0
  [ -z "$failed" ] && failed=0
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$t" "$rc" "$dur" "$ran" "$suites" "$passed" "$failed" "$skipped" >> "$TLOG/summary.tsv"
  printf '%-28s rc=%-3s %3ss  ran=%-3s passed=%-3s failed=%-2s skipped(log)=%s\n' "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped"
done

echo "=== DONE $(date '+%F %T') ==="
