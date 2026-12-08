#!/usr/bin/env bash
# P1-S8：WSL 增量构建验证（CMake 源列表重排 + raft_node.cpp 纯删除后必须重编）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1

echo "== build-linux：replicationd / raftctl / bustub-replica（触发 CMake reconfigure） =="
cmake --build build-linux -j"$(nproc)" --target replicationd raftctl bustub-replica 2>&1 | tail -12
rc=${PIPESTATUS[0]}
echo "RC=$rc"
echo
echo "== 确认 raft_node.cpp.o 实际重编 =="
find build-linux -name 'raft_node.cpp.o' -newer src/replication/raft_node.cpp -print
exit "$rc"
