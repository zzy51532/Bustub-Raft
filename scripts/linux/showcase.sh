#!/usr/bin/env bash
#
# 旧 KV 静态实时控制台（legacy）：固定 3 节点 replicationd + tools/showcase 网页控制台，尚未接入动态成员。
# 动态成员变更 SQL 现场演示请看 scripts/demo/showcase_membership.sh（6 幕，141 断言，真实 bustub-replica / raftctl / SQL）；
# 静态 SQL 基线、SQL/Raft 专项与动态成员三套的入口/选项/产物见 scripts/demo/README.md。
#
# 一键启动 BusTub 复制层实时演示控制台。
#
#   bash scripts/linux/showcase.sh                 # 开控制台（默认 http://127.0.0.1:<自动端口>/）
#   bash scripts/linux/showcase.sh --scenario      # 无头跑完整剧本，报告写到 artifacts/showcase/report.md
#   bash scripts/linux/showcase.sh --port 8899     # 指定控制台端口
#
# 需要先有 build-linux/bin/{replicationd,raftctl}；缺了会自动配置并构建。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

BUILD_DIR="${BUILD_DIR:-build-linux}"

if [[ ! -x "$BUILD_DIR/bin/replicationd" || ! -x "$BUILD_DIR/bin/raftctl" || ! -x "$BUILD_DIR/bin/lincheck" ]]; then
  echo "[showcase] 缺少二进制，开始构建 $BUILD_DIR ..."
  cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null
  cmake --build "$BUILD_DIR" -j"$(nproc)" --target replicationd raftctl lincheck
fi

exec python3 tools/showcase/showcase.py \
  --build-dir "$BUILD_DIR" \
  --data-root "artifacts/showcase/data" \
  --artifacts "artifacts/showcase" \
  "$@"
