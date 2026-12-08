#!/usr/bin/env bash
#
# P2-1a：构建生产 target + 本批要跑的 5 个测试。
#
# 用法（WSL）：bash artifacts/ci/p2_1a_20261202/_scripts/build_targets.sh
#
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
cd "$ROOT" || exit 1
LOG_DIR="$ROOT/artifacts/ci/p2_1a_20261202/after"
mkdir -p "$LOG_DIR"
LOG="$LOG_DIR/build.log"
TARGETS=(
  replicationd
  raftctl
  bustub-replica
  term_vote_lease_safety_test
  crash_points_test
  recovery_determinism_test
  query_read_index_test
  replication_protocol_test
)
{
  echo "[build] start $(date '+%F %T')"
  echo "[build] nproc=$(nproc) targets=${TARGETS[*]}"
  time cmake --build build-linux -j"$(nproc)" --target "${TARGETS[@]}"
} >"$LOG" 2>&1
rc=$?
echo "[build] rc=$rc log=$LOG"
tail -5 "$LOG"
exit "$rc"
