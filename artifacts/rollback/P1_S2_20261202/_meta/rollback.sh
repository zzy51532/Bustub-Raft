#!/usr/bin/env bash
# P1-S2（49b §3.4）回退脚本：把 wire codec 拆分退回 P1-S1 结束态。
#
# 默认只打印计划；加 --yes 才真正落盘。
#   1) 校验 _meta/../SHA256SUMS（4 个 before 副本，含零 diff 的 tcp_transport.h）；
#   2) 拷回 src/replication/tcp_transport.cpp、src/replication/CMakeLists.txt、
#      scripts/linux/verify_dir1.sh、src/include/replication/tcp_transport.h；
#   3) 删除 2 个新增文件（wire_codec.cpp / wire_codec_internal.h）；
#   4) 提示重建（CMake 源列表变化，cmake --build 会自动 reconfigure）。
#
# 用法： bash artifacts/rollback/P1_S2_20261202/_meta/rollback.sh [--yes]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
ROLL="$ROOT/artifacts/rollback/P1_S2_20261202"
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
restore "scripts/linux/verify_dir1.sh"
restore "src/include/replication/tcp_transport.h"

echo "[rollback] 3) 删除 P1-S2 新增文件"
remove "src/replication/wire_codec.cpp"
remove "src/replication/wire_codec_internal.h"

echo
if [[ "$APPLY" == "1" ]]; then
  echo "[rollback] 已完成。重建："
else
  echo "[rollback] DRY-RUN（未落盘）。真正执行加 --yes。执行后重建："
fi
echo "  cmake --build build-linux -j16 --target replicationd raftctl bustub-replica replication_protocol_test tcp_robustness_test"
echo "  ./build-linux/test/replication_protocol_test --gtest_brief=1"
echo "  ./build-linux/test/tcp_robustness_test --gtest_brief=1"
echo "  bash scripts/linux/verify_dir1.sh --static-only"
