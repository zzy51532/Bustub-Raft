#!/usr/bin/env bash
# C6 回归：跑一组受 wire / SQL / 生命周期影响的既有目标；逐目标落日志 + 汇总。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "$ROOT" || exit 1
LOGDIR="$ROOT/artifacts/ci/dir1_c6_rpc_version/logs"
mkdir -p "$LOGDIR"
TARGETS="${1:-transport_port_test tcp_robustness_test auth_test metrics_test s4_lifecycle_regression_test replica_app_test replica_builder_test replica_embedded_test query_read_index_test raft_p0_regression_test multi_node_test replication_protocol_test sql_state_machine_test sql_command_test replica_no_setter_after_start_test startup_test fault_rpc_test}"
SUMMARY="$LOGDIR/regression_summary.txt"
: > "$SUMMARY"
fail=0
for t in $TARGETS; do
  timeout 240 "./build-linux/test/$t" --gtest_color=no > "$LOGDIR/$t.log" 2>&1
  rc=$?
  head="$(grep -E '^\[  PASSED  \]' "$LOGDIR/$t.log" | tail -1)"
  if [ "$rc" -eq 0 ]; then
    printf 'PASS %-38s %s\n' "$t" "$head" >> "$SUMMARY"
  else
    printf 'FAIL(rc=%-3s) %-32s %s\n' "$rc" "$t" "$head" >> "$SUMMARY"
    fail=1
  fi
done
echo "==== regression summary ===="
cat "$SUMMARY"
echo "REGRESSION_RC=$fail"
exit "$fail"
