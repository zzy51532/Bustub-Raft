#!/usr/bin/env bash
# P1-S5（49b §3.7）回滚脚本：raft 选举拆分（raft_election.cpp）→ 恢复到 P1-S4 结束态。
#
# 用法：
#   bash artifacts/rollback/P1_S5_20261202/_meta/rollback.sh          # dry-run（只打印动作 + 校验副本）
#   bash artifacts/rollback/P1_S5_20261202/_meta/rollback.sh --yes    # 真正还原
#
# 动作：还原 3 个文件（raft_node.cpp / CMakeLists.txt / raft_node.h），删除 1 个 S5 新文件
#       （raft_election.cpp）。回滚后建议重建：
#       cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
#         term_vote_lease_safety_test replication_protocol_test crash_points_test \
#         multi_node_test cluster_faults_test
set -uo pipefail

ROLL="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "$ROLL/../../.." && pwd)"
YES=0
[ "${1:-}" = "--yes" ] && YES=1

FILES=(
  "src/replication/raft_node.cpp"
  "src/replication/CMakeLists.txt"
  "src/include/replication/raft_node.h"
)
NEW_FILES=(
  "src/replication/raft_election.cpp"
)

echo "== P1-S5 回滚（$([ "$YES" = 1 ] && echo 执行 || echo dry-run)） =="
echo "仓库根：$ROOT"
echo "回滚基线：$ROLL"

echo "-- 校验备份副本（sha256sum -c SHA256SUMS）--"
(cd "$ROLL" && sha256sum -c SHA256SUMS) || { echo "备份校验失败，中止" >&2; exit 1; }

for f in "${FILES[@]}"; do
  echo "  还原 $f"
  [ "$YES" = 1 ] && cp -p "$ROLL/files/$f" "$ROOT/$f"
done
for f in "${NEW_FILES[@]}"; do
  echo "  删除 $f"
  [ "$YES" = 1 ] && rm -f "$ROOT/$f"
done

if [ "$YES" = 1 ]; then
  echo "-- 还原后 sha256（应等于 P1-S4 after 基线）--"
  (cd "$ROOT" && sha256sum "${FILES[@]}")
  echo "回滚完成。请重建 target 复验："
  echo "  cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \\"
  echo "    term_vote_lease_safety_test replication_protocol_test crash_points_test \\"
  echo "    multi_node_test cluster_faults_test"
else
  echo "dry-run：未改动任何文件；加 --yes 执行。"
fi
