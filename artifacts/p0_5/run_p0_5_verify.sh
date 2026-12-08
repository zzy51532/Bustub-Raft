#!/usr/bin/env bash
# P0-5（docs/整合/37 §2 P0-5）可复跑证据脚本。
#
# 前置：build-linux 已用当前树构建（cmake -S . -B build-linux && cmake --build ...）。
#      本脚本不做构建（避免并发构建），只跑静态门禁 + 测试 + 进程级 readyz 复验，
#      把结果写到 `artifacts/p0_5/logs/`（可用 P0_5_OUT 覆盖）。
#
# 用法（WSL Linux，仓库根目录）：
#   bash artifacts/p0_5/run_p0_5_verify.sh
#
# 退出码：0 = 全部 PASS；1 = 有失败。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${P0_5_OUT:-$ROOT/artifacts/p0_5/logs}"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
mkdir -p "$OUT"
cd "$ROOT" || exit 1

FAILED=0
run() {
  local name="$1"
  shift
  if "$@" >"$OUT/$name.log" 2>&1; then
    printf '[p0-5] PASS  %s\n' "$name"
  else
    printf '[p0-5] FAIL  %s（日志 %s）\n' "$name" "$OUT/$name.log"
    FAILED=1
  fi
}

# 1) 静态门禁（P0 文件 / 28 崩溃点 / 61 API / disk 25 / wire / readyz / CI）
run verify_dir1_static bash scripts/linux/verify_dir1.sh --static-only
run p6_static bash scripts/linux/verify_phase6.sh --static-only
run layers bash scripts/linux/check_layers.sh

# 2) recovery e2e（PITR 子用例需要真实 CLI：优先用 build-linux/bin/bustub-pitr）
export BUSTUB_PITR_BIN="${BUSTUB_PITR_BIN:-$BUILD_DIR/bin/bustub-pitr}"
run recovery_e2e "$BUILD_DIR/test/recovery_e2e_test" --gtest_brief=1

# 3) readyz 统一 + 全量 CI 单测 target（RelWithDebInfo 单测阶段；含恢复/生命周期回归）
REGRESSION_TESTS=(
  "replica_app_test::*Readyz*:*Readiness*"
  "replica_app_test::"
  "startup_test::"
  "metrics_test::"
  "replica_builder_test::"
  "crash_points_test::"
  "install_atomicity_test::"
  "recovery_determinism_test::"
  "wal_log_test::"
  "replica_config_test::"
  "log_recovery_test::"
  "snapshot_test::"
  "snapshot_state_test::"
  "election_test::"
  "prevote_test::"
  "durability_test::"
  "wal_ack_durability_test::"
  "query_read_index_test::"
  "term_vote_lease_safety_test::"
  "replica_embedded_test::"
  "s4_lifecycle_regression_test::"
  "raft_p0_regression_test::"
  "multi_node_test::"
  "snapshot_atomicity_test::"
  "crash_matrix_smoke_test::"
  "chunked_snapshot_test::"
  "symmetric_raft_test::"
  "log_replication_test::"
  "tcp_robustness_test::"
  "replication_protocol_test::"
  "object_store_test::"
  "wal_timeline_test::"
  "archive_coordinator_test::"
  "replica_archive_service_test::"
  "replica_sql_e2e_test::"
  "replication_concurrency_test::"
  "wal_file_test::"
  "idempotency_test::"
  "partition_test::"
  "log_store_test::"
  "compaction_test::"
  "fault_injection_test::"
  "file_util_test::"
  "wal_record_test::"
  "log_test::"
  "auth_test::"
  "crash_matrix_test::"
  "append_batch_test::"
  "fault_rpc_test::"
  "linearizability_test::"
  "cluster_faults_test::"
  "dst_test::"
  "sql_command_test::"
  "sql_state_machine_test::"
  "raft_state_test::"
  "raft_node_test::"
  "transport_port_test::"
  "sql_replica_service_test::"
  "replica_no_setter_after_start_test::"
  "snapshot_archiver_test::"
  "wal_archive_test::"
  "s3_internal_test::"
  "s3_sigv4_test::"
  "sql_rpc_version_test::"
)
# ci.sh 同款 flake 口径（doc33 R-D1-03）：最多 3 次，全失败才判 FAIL；日志保留每次结果。
FLAKY_TARGETS="replica_no_setter_after_start_test cluster_faults_test replica_sql_e2e_test"
run_target() {
  local target="$1" filter="$2" attempt=1 rc=0
  local -a args=(--gtest_brief=1)
  if [[ -n "$filter" ]]; then
    args+=("--gtest_filter=$filter")
  fi
  while :; do
    local name="${target}${filter:+__readyz}"
    if "$BUILD_DIR/test/$target" "${args[@]}" >"$OUT/$name.log" 2>&1; then
      if [[ "$attempt" -gt 1 ]]; then
        printf '[p0-5] FLAKY-RETRY %s 第 %d 次通过（前 %d 次失败已登记）\n' "$target" "$attempt" "$((attempt - 1))"
      fi
      printf '[p0-5] PASS  %s\n' "$name"
      return 0
    fi
    rc=1
    if [[ " $FLAKY_TARGETS " != *" $target "* || "$attempt" -ge 3 ]]; then
      printf '[p0-5] FAIL  %s（日志 %s）\n' "$name" "$OUT/$name.log"
      FAILED=1
      return 1
    fi
    attempt=$((attempt + 1))
  done
}
for spec in "${REGRESSION_TESTS[@]}"; do
  target="${spec%%::*}"
  filter="${spec#*::}"
  run_target "$target" "$filter"
done

# 4) 进程级 /readyz 复验：tools/replicationd（有 --peers → 200 ready；无 --peers → 503 no leader）
P0_REPLICATIOND_LOG="$OUT/replicationd_readyz.log"
: >"$P0_REPLICATIOND_LOG"
check_replicationd() {
  local mode="$1" port="$2" metrics="$3" extra="${4:-}" log="$OUT/replicationd_${1}.node.log"
  # shellcheck disable=SC2086
  "$BUILD_DIR/bin/replicationd" --id 0 --port "$port" $extra --metrics-port "$metrics" \
    --log-level info >"$log" 2>&1 &
  local pid=$!
  local i
  for i in $(seq 1 100); do
    if grep -q "event=listening" "$log" 2>/dev/null; then break; fi
    sleep 0.1
  done
  local expected_code="200" expected_body="ready"
  if [[ "$mode" == "passive_no_peers" ]]; then
    expected_code="503"
    expected_body="no leader"
  fi
  local code="" body="" attempt
  for attempt in $(seq 1 50); do
    code="$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$metrics/readyz" 2>/dev/null || true)"
    body="$(curl -s "http://127.0.0.1:$metrics/readyz" 2>/dev/null || true)"
    if [[ "$code" == "$expected_code" && "$body" == "$expected_body" ]]; then
      break
    fi
    sleep 0.1
  done
  printf '[p0-5] replicationd(%s) /readyz http=%s body=%q\n' "$mode" "${code:-000}" "$body" | tee -a "$P0_REPLICATIOND_LOG"
  kill "$pid" 2>/dev/null
  wait "$pid" 2>/dev/null
  [[ "$code" == "$expected_code" && "$body" == "$expected_body" ]]
}
TMP_RD="$(mktemp -d "${TMPDIR:-/tmp}/p0_5_replicationd.XXXXXX")"
cleanup() { rm -rf "$TMP_RD"; }
trap cleanup EXIT
if check_replicationd active_peers 34821 34921 "--peers 0:127.0.0.1:34821 --data-dir $TMP_RD/raft --hard-state $TMP_RD/hs.bin" &&
  check_replicationd passive_no_peers 34822 34922 ""; then
  printf '[p0-5] PASS  replicationd_readyz\n'
else
  printf '[p0-5] FAIL  replicationd_readyz（日志 %s）\n' "$P0_REPLICATIOND_LOG"
  FAILED=1
fi

printf '\n[p0-5] RESULT: %s\n' "$([[ "$FAILED" -eq 0 ]] && echo PASS || echo FAIL)"
exit "$FAILED"
