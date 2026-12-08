#!/usr/bin/env bash
# P1-S1（49b §3.3）回退脚本：把平台 socket 拆分退回 P1-S0b 结束态。
#
# 默认只打印计划；加 --yes 才真正落盘。
#   1) 校验 _meta/../SHA256SUMS（3 个 before 副本）；
#   2) 拷回 src/replication/tcp_transport.cpp、src/replication/CMakeLists.txt，
#      以及零 diff 的 src/include/replication/tcp_transport.h（校验用，可不拷）；
#   3) 删除 3 个新增文件；
#   4) 提示重建（CMake 源列表变化，需要 reconfigure；cmake --build 会自动触发）。
#
# 用法： bash artifacts/rollback/P1_S1_20261202/_meta/rollback.sh [--yes]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
ROLL="$ROOT/artifacts/rollback/P1_S1_20261202"
APPLY=0
[[ "${1:-}" == "--yes" ]] && APPLY=1

echo "[rollback] repo root : $ROOT"
echo "[rollback] baseline  : $ROLL"
echo

echo "[rollback] 1) 校验回滚副本 SHA256SUMS"
( cd "$ROLL" && sha256sum -c SHA256SUMS )

restore() {
  local rel="$1"
  echo "  cp $ROLL/files/$rel -> $ROOT/$rel"
  if [[ "$APPLY" == "1" ]]; then
    cp -p "$ROLL/files/$rel" "$ROOT/$rel"
  fi
}

remove() {
  local rel="$1"
  echo "  rm $ROOT/$rel"
  if [[ "$APPLY" == "1" && -f "$ROOT/$rel" ]]; then
    rm -f "$ROOT/$rel"
  fi
}

echo "[rollback] 2) 还原改动文件"
restore "src/replication/tcp_transport.cpp"
restore "src/replication/CMakeLists.txt"
restore "src/include/replication/tcp_transport.h"

echo "[rollback] 3) 删除 P1-S1 新增文件"
remove "src/replication/socket_internal.h"
remove "src/replication/socket_posix.cpp"
remove "src/replication/socket_win32.cpp"

echo
if [[ "$APPLY" == "1" ]]; then
  echo "[rollback] 已完成。重建："
else
  echo "[rollback] DRY-RUN（未落盘）。真正执行加 --yes。执行后重建："
fi
echo "  cmake --build build-linux -j16 --target replicationd raftctl bustub-replica replication_protocol_test"
echo "  ./build-linux/test/replication_protocol_test --gtest_brief=1"
