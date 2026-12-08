#!/usr/bin/env bash
# 只跑多进程复制 demo（假定已经 build 过）
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
PORT="${1:-18301}"

if [[ ! -x "$BUILD_DIR/bin/replication-demo" ]]; then
  echo "找不到 $BUILD_DIR/bin/replication-demo，先跑 scripts/linux/build.sh"
  exit 1
fi

exec "$BUILD_DIR/bin/replication-demo" --base-port "$PORT"
