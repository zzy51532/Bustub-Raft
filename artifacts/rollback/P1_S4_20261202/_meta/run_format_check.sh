#!/usr/bin/env bash
# P1-S4 格式门禁：只检查本步改动/新增文件（clang-format 19.1.5）。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
cd "$REPO" || exit 1
bash scripts/linux/format_check.sh --files \
  src/replication/raft_node_internal.h \
  src/replication/raft_recovery.cpp \
  src/replication/raft_apply.cpp \
  src/replication/raft_node.cpp
rc=$?
echo "FORMAT_FILES_RC=$rc"
exit $rc
