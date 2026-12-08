#!/usr/bin/env bash
# T02-Windows run #3: same 39 tests, XML outputs (relative paths work with native
# Windows gtest), logs under tests_run3/. Used to confirm deterministic red tests
# and capture skipped-test metadata. Run from repo root.
set -u
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
OUT="$ROOT/artifacts/ci/20261127_baseline/windows_t02"
TLOG="$OUT/tests_run3"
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
XMLDIR="artifacts/ci/20261127_baseline/windows_t02/tests_run3"

: > "$TLOG/summary3.tsv"
printf 'target\trc\tduration_s\ttests_ran\tsuites\tpassed\tfailed\tskipped\n' >> "$TLOG/summary3.tsv"
for t in "${TARGETS[@]}"; do
  exe="build/test/${t}.exe"
  log="$TLOG/${t}.log"
  xml="${XMLDIR}/${t}.xml"
  [ ! -f "$exe" ] && { printf '%s\tMISSING\n' "$t" >> "$TLOG/summary3.tsv"; continue; }
  start=$(date +%s)
  timeout 240 "$exe" --gtest_brief=1 --gtest_output="xml:${xml}" > "$log" 2>&1
  rc=$?
  dur=$(( $(date +%s) - start ))
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1)
  suites=$(grep -oE 'from [0-9]+ test suites?' "$log" | grep -oE '[0-9]+' | tail -1)
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1)
  skipped=$(grep -cE '^\[  SKIPPED \]' "$log")
  [ -z "$ran" ] && ran=0; [ -z "$suites" ] && suites=0; [ -z "$passed" ] && passed=0
  printf '%s\t%s\t%s\t%s\t%s\t%s\t-\t%s\n' "$t" "$rc" "$dur" "$ran" "$suites" "$passed" "$skipped" >> "$TLOG/summary3.tsv"
  printf '%-28s rc=%-3s %3ss ran=%-3s passed=%-3s skipped=%s\n' "$t" "$rc" "$dur" "$ran" "$passed" "$skipped"
done
echo "=== DONE $(date '+%F %T') ==="
