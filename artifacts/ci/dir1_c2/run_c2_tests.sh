#!/usr/bin/env bash
# 方向一 C2（W1/W2 写路径）可复跑证据脚本
#
# 用途：在 Linux/WSL 的 build-linux 上构建并运行 C2 相关 target，日志落盘到
#       artifacts/ci/dir1_c2/logs/<target>.log；另外逐个点手动复现 6 个崩溃探针，
#       记录子进程退出码 / WAL 文件字节数 / [crash-point] 命中行。
#
# 用法（仓库根目录）：bash artifacts/ci/dir1_c2/run_c2_tests.sh [--build]
#   --build：先 cmake --build 需要的 target（默认只跑已构建的二进制）
set -u

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
cd "$ROOT" || exit 2
LOGS="artifacts/ci/dir1_c2/logs"
mkdir -p "$LOGS"

TARGETS=(
  wal_ack_durability_test
  election_test
  multi_node_test
  log_replication_test
  crash_matrix_smoke_test
  durability_test
  fault_injection_test
  raft_p0_regression_test
  wal_log_test
  wal_file_test
  append_batch_test
  crash_matrix_test
  # 写路径相邻回归（ReplicaServer / follower 入站 / 选举 / 启动）
  cluster_faults_test
  partition_test
  prevote_test
  symmetric_raft_test
  startup_test
  sql_replica_service_test
  replica_embedded_test
  raft_node_test
  transport_port_test
)

if [ "${1:-}" = "--build" ]; then
  echo "== build =="
  if ! cmake --build build-linux --target "${TARGETS[@]}" -j"$(nproc)" >"$LOGS/build.log" 2>&1; then
    echo "BUILD FAILED (see $LOGS/build.log)"
    exit 1
  fi
fi

fail=0
echo "== unit tests =="
for target in "${TARGETS[@]}"; do
  ./build-linux/test/"$target" --gtest_color=no >"$LOGS/$target.log" 2>&1
  rc=$?
  passed="$(grep -c '\[       OK \]' "$LOGS/$target.log" || true)"
  failed="$(grep -c '\[  FAILED  \]' "$LOGS/$target.log" || true)"
  echo "$target rc=$rc ok=$passed failed=$failed"
  if [ "$rc" -ne 0 ]; then
    fail=1
  fi
done

echo "== crash probe manual evidence =="
PROBE_LOG="$LOGS/crash_probe_manual_evidence.log"
: >"$PROBE_LOG"
for point in P-1 P-2 P-3 F-1 F-2 F-3; do
  dir="/tmp/c2_probe_$point"
  rm -rf "$dir"
  mkdir -p "$dir"
  BUSTUB_C2_CRASH_POINT="$point" BUSTUB_C2_CRASH_DIR="$dir" \
    BUSTUB_CRASH_POINT="$point" BUSTUB_CRASH_ACTION=exit \
    ./build-linux/test/wal_ack_durability_test \
    --gtest_filter=WalAckDurabilityTest.CrashPointChildWorkload --gtest_color=no \
    >/dev/null 2>"/tmp/c2_probe_err_$point"
  rc=$?
  bytes="$(stat -c%s "$dir/wal.bin" 2>/dev/null || echo missing)"
  hit="$(grep -o '\[crash-point\] hit [A-Z]-[0-9]' "/tmp/c2_probe_err_$point" | head -1)"
  echo "$point rc=$rc wal_bytes=$bytes $hit" | tee -a "$PROBE_LOG"
  if [ "$rc" -ne 9 ]; then
    fail=1
  fi
done

echo "== summary =="
if [ "$fail" -eq 0 ]; then
  echo "C2 evidence: PASS"
else
  echo "C2 evidence: FAIL"
fi
exit "$fail"
