#!/usr/bin/env bash
# T02-Windows extra full-suite repetitions (run4, run5) to quantify the
# Windows-only flake of snapshot_state_test. Run from repo root.
set -u
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
cd "$ROOT" || exit 1
BASE="$ROOT/artifacts/ci/20261127_baseline/windows_t02"
TARGETS=(
  log_replication_test tcp_robustness_test replication_concurrency_test replication_protocol_test
  wal_file_test durability_test idempotency_test election_test snapshot_test snapshot_state_test
  chunked_snapshot_test partition_test log_store_test compaction_test symmetric_raft_test metrics_test
  startup_test fault_injection_test file_util_test wal_record_test log_test auth_test multi_node_test
  crash_matrix_test append_batch_test prevote_test fault_rpc_test linearizability_test cluster_faults_test
  dst_test wal_log_test sql_command_test sql_state_machine_test raft_state_test raft_node_test
  raft_p0_regression_test transport_port_test sql_replica_service_test log_recovery_test
)
for pass in 4 5; do
  TLOG="$BASE/tests_run${pass}"; mkdir -p "$TLOG"
  printf 'target\trc\tran\tpassed\n' > "$TLOG/summary${pass}.tsv"
  for t in "${TARGETS[@]}"; do
    log="$TLOG/${t}.log"
    timeout 240 "build/test/${t}.exe" --gtest_brief=1 --gtest_output="xml:artifacts/ci/20261127_baseline/windows_t02/tests_run${pass}/${t}.xml" > "$log" 2>&1
    rc=$?
    ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
    passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
    printf '%s\t%s\t%s\t%s\n' "$t" "$rc" "${ran:-0}" "${passed:-0}" >> "$TLOG/summary${pass}.tsv"
  done
  echo "=== run${pass} DONE $(date '+%F %T') ==="
done
