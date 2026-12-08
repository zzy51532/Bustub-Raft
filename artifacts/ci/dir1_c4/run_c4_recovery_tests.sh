#!/usr/bin/env bash
# 方向一 C4（恢复确定性）可复跑证据脚本。
#
# 覆盖：RecoverFromWal 统一顺序（WAL/CURRENT → 最新完整快照（CRC/MANIFEST，损坏回退上一代）
# → 状态机 restore → 从 snapshot+1 扫 WAL → torn tail 截断 → 下标连续/term 不回退/无空洞校验
# → 重放 → commit/applied=base → 加载 HST1）+ 失败策略（快照/缺段/term 回退 → FENCE）。
#
# 用法：
#   bash artifacts/ci/dir1_c4/run_c4_recovery_tests.sh              # 构建 + 5 个要求 target
#   bash artifacts/ci/dir1_c4/run_c4_recovery_tests.sh --regression # 追加回归矩阵
#
# 前提：Linux/WSL，build-linux 已存在（cmake -S . -B build-linux）。
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BD="$ROOT/build-linux"
L="$ROOT/artifacts/ci/dir1_c4/logs"
mkdir -p "$L"

REQUIRED_TARGETS=(
  recovery_determinism_test
  durability_test
  crash_matrix_test
  snapshot_state_test
  log_recovery_test
)

# 与恢复语义/持久化/快照直接相关的回归面（既有 target 逐字保留，不允许因本阶段改绿变红）。
REGRESSION_TARGETS=(
  wal_log_test wal_file_test wal_record_test wal_timeline_test wal_archive_test append_batch_test
  snapshot_atomicity_test install_atomicity_test chunked_snapshot_test crash_matrix_smoke_test
  fault_injection_test snapshot_test compaction_test wal_ack_durability_test
  replica_embedded_test symmetric_raft_test multi_node_test partition_test election_test
  raft_p0_regression_test replica_app_test replica_builder_test replica_config_test
  replica_no_setter_after_start_test replica_sql_e2e_test replica_archive_service_test
  s4_lifecycle_regression_test sql_replica_service_test sql_state_machine_test sql_command_test
  archive_coordinator_test query_read_index_test snapshot_archiver_test transport_port_test
  log_replication_test replication_protocol_test replication_concurrency_test tcp_robustness_test
  linearizability_test cluster_faults_test dst_test prevote_test fault_rpc_test
  idempotency_test startup_test metrics_test auth_test raft_node_test raft_state_test
)

echo "== cmake reconfigure（新测试文件由 GLOB_RECURSE 自动发现）"
cmake -S "$ROOT" -B "$BD" >"$L/cmake_reconfigure.log" 2>&1 || {
  tail -20 "$L/cmake_reconfigure.log"
  exit 1
}

echo "== build required targets"
if ! ninja -C "$BD" "${REQUIRED_TARGETS[@]}" >"$L/build_required.log" 2>&1; then
  tail -40 "$L/build_required.log"
  exit 1
fi

FAIL=0
echo "== required targets"
for t in "${REQUIRED_TARGETS[@]}"; do
  if "$BD/test/$t" --gtest_brief=1 >"$L/${t}.log" 2>&1; then
    echo "ok   $t | $(grep -E 'PASSED|SKIPPED' "$L/${t}.log" | tr '\n' ' ')"
  else
    echo "FAIL $t"
    tail -30 "$L/${t}.log"
    FAIL=1
  fi
done

if [ "${1:-}" = "--regression" ]; then
  echo "== build regression targets"
  if ! ninja -C "$BD" "${REGRESSION_TARGETS[@]}" >"$L/build_regression.log" 2>&1; then
    tail -40 "$L/build_regression.log"
    exit 1
  fi
  echo "== regression matrix"
  for t in "${REGRESSION_TARGETS[@]}"; do
    if timeout 300 "$BD/test/$t" --gtest_brief=1 >"$L/reg_${t}.log" 2>&1 && ! grep -q "FAILED" "$L/reg_${t}.log"; then
      echo "ok   $t"
    else
      echo "FAIL $t"
      tail -30 "$L/reg_${t}.log"
      FAIL=1
    fi
  done
  echo "== regression matrix summary" | tee "$L/regression_matrix.log"
  grep -l "FAILED" "$L"/reg_*.log >>"$L/regression_matrix.log" 2>/dev/null || true
fi

if [ "$FAIL" -eq 0 ]; then
  echo "== ALL GREEN"
else
  echo "== FAILURES PRESENT"
fi
exit "$FAIL"
