#!/usr/bin/env bash
#
# P1-S7 回滚脚本（49b §3.9：raft 快照拆分）
#
# 作用：把工作区恢复到 P1-S7 动手前（= P1-S6 after）状态：
#   1) 还原 src/replication/raft_node.cpp
#   2) 还原 src/replication/CMakeLists.txt
#   3) 还原 src/include/replication/raft_node.h（本步从未写入，仍按基线还原防外部误改）
#   4) 删除本步新增的 src/replication/raft_snapshot.cpp
#
# 用法：
#   bash artifacts/rollback/P1_S7_20261202/_meta/rollback.sh          # dry-run（只打印动作 + 校验备份）
#   bash artifacts/rollback/P1_S7_20261202/_meta/rollback.sh --yes    # 执行回滚
#
# 回滚后重建（WSL）：
#   cmake --build build-linux -j16 --target replicationd raftctl bustub-replica
# 判据：3 个文件 sha256 回到 MANIFEST.md §1 的 before 值，raft_snapshot.cpp 不存在。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
ROLL="$ROOT/artifacts/rollback/P1_S7_20261202"
APPLY=0
[ "${1:-}" = "--yes" ] && APPLY=1

FILES=(
  "src/replication/raft_node.cpp"
  "src/replication/CMakeLists.txt"
  "src/include/replication/raft_node.h"
)

echo "== P1-S7 rollback（$([ $APPLY -eq 1 ] && echo 执行 || echo dry-run)） =="
echo "root = $ROOT"

echo
echo "-- 1) 校验备份 --"
if ! ( cd "$ROLL" && sha256sum -c SHA256SUMS ); then
  echo "[rollback] FAIL：备份校验失败，拒绝回滚" >&2
  exit 1
fi

echo
echo "-- 2) 计划动作 --"
for f in "${FILES[@]}"; do
  echo "  restore  $ROLL/files/$f"
  echo "        -> $ROOT/$f"
done
echo "  delete   $ROOT/src/replication/raft_snapshot.cpp（S7 新增文件）"

if [ $APPLY -eq 0 ]; then
  echo
  echo "[rollback] dry-run 完成；加 --yes 执行。"
  exit 0
fi

echo
echo "-- 3) 执行 --"
for f in "${FILES[@]}"; do
  cp -p "$ROLL/files/$f" "$ROOT/$f" || { echo "[rollback] FAIL restore $f" >&2; exit 1; }
  echo "  restored $f"
done

if [ -f "$ROOT/src/replication/raft_snapshot.cpp" ]; then
  rm -f "$ROOT/src/replication/raft_snapshot.cpp" || { echo "[rollback] FAIL delete raft_snapshot.cpp" >&2; exit 1; }
  echo "  deleted src/replication/raft_snapshot.cpp"
else
  echo "  (raft_snapshot.cpp 已不存在)"
fi

echo
echo "-- 4) 回滚后校验（工作区 3 文件 vs 基线哈希）--"
ok=1
( cd "$ROLL" && sed 's#  files/#  #' SHA256SUMS ) > /tmp/p1_s7_rollback_expect.sha256
if ! ( cd "$ROOT" && sha256sum -c /tmp/p1_s7_rollback_expect.sha256 ); then
  ok=0
fi
[ -f "$ROOT/src/replication/raft_snapshot.cpp" ] && ok=0
if [ $ok -eq 1 ]; then
  echo "[rollback] OK：3 个文件回到 P1-S6 after 基线，raft_snapshot.cpp 不存在"
  echo "[rollback] 重建：cmake --build build-linux -j16 --target replicationd raftctl bustub-replica"
  exit 0
else
  echo "[rollback] FAIL：回滚后校验不通过" >&2
  exit 1
fi
