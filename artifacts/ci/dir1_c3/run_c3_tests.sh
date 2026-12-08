#!/usr/bin/env bash
# 方向一 C3（读索引 / G11）+ C4（快照 & 安装原子性）可复跑证据脚本。
#
# 用法：
#   bash artifacts/ci/dir1_c3/run_c3_tests.sh              # 构建 + 6 个要求 target
#   bash artifacts/ci/dir1_c3/run_c3_tests.sh --regression # 追加 43 target 回归矩阵
#
# 前提：Linux/WSL（真崩用例需要 POSIX fork/exec；Windows 上会自动 GTEST_SKIP），
#       build-linux 已存在（cmake -S . -B build-linux）。
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BD="$ROOT/build-linux"
L="$ROOT/artifacts/ci/dir1_c3/logs"
mkdir -p "$L"

REQUIRED_TARGETS=(
  query_read_index_test
  snapshot_atomicity_test
  install_atomicity_test
  chunked_snapshot_test
  snapshot_state_test
  crash_matrix_smoke_test
)

REGRESSION_TARGETS=(
  snapshot_test fault_injection_test wal_log_test wal_file_test durability_test crash_matrix_test
  append_batch_test wal_timeline_test compaction_test raft_node_test raft_state_test wal_record_test
  wal_ack_durability_test multi_node_test linearizability_test symmetric_raft_test partition_test
  election_test prevote_test fault_rpc_test dst_test cluster_faults_test log_replication_test
  replication_protocol_test replication_concurrency_test tcp_robustness_test sql_replica_service_test
  replica_app_test replica_builder_test replica_config_test replica_embedded_test
  replica_no_setter_after_start_test replica_sql_e2e_test s4_lifecycle_regression_test sql_command_test
  sql_state_machine_test log_recovery_test startup_test metrics_test auth_test transport_port_test
  idempotency_test raft_p0_regression_test
)

echo "== cmake reconfigure（新测试文件由 GLOB_RECURSE 自动发现）"
cmake -S "$ROOT" -B "$BD" >/tmp/dir1_c3_cmake.log 2>&1 || { tail -20 /tmp/dir1_c3_cmake.log; exit 1; }

echo "== build required targets"
ninja -C "$BD" "${REQUIRED_TARGETS[@]}" || exit 1

FAIL=0
echo "== required targets"
for t in "${REQUIRED_TARGETS[@]}"; do
  if "$BD/test/$t" --gtest_brief=1 >"$L/${t}.log" 2>&1; then
    echo "ok   $t | $(grep -E 'PASSED|SKIPPED' "$L/${t}.log" | tr '\n' ' ')"
  else
    echo "FAIL $t"; tail -30 "$L/${t}.log"; FAIL=1
  fi
done

if [ "${1:-}" = "--regression" ]; then
  echo "== build regression targets"
  ninja -C "$BD" "${REGRESSION_TARGETS[@]}" || exit 1
  echo "== regression matrix"
  for t in "${REGRESSION_TARGETS[@]}"; do
    if timeout 300 "$BD/test/$t" --gtest_brief=1 >"$L/reg_${t}.log" 2>&1 && ! grep -q "FAILED" "$L/reg_${t}.log"; then
      echo "ok   $t"
    else
      echo "FAIL $t"; tail -30 "$L/reg_${t}.log"; FAIL=1
    fi
  done
fi

echo "== static gates"
bash "$ROOT/scripts/linux/verify_phase6.sh" --static-only
bash "$ROOT/scripts/linux/check_layers.sh"
python3 "$ROOT/scripts/lint_docs.py"
( cd "$ROOT" && sha256sum -c artifacts/ci/p5_s1_baseline/disk_format.sha256 >/dev/null ) && echo "disk 25: OK (25/25)"

echo "== RESULT: $([ $FAIL -eq 0 ] && echo PASS || echo FAIL)"
exit $FAIL
