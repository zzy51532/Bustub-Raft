#!/usr/bin/env bash
# BusTub + 复制 WAL 的 Linux 构建与自测脚本
# 用法：bash scripts/linux/build.sh [--no-test]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
RUN_TESTS=1
[[ "${1:-}" == "--no-test" ]] && RUN_TESTS=0

echo "== 环境检查 =="
missing=0
for tool in cmake ninja g++; do
  if command -v "$tool" >/dev/null 2>&1; then
    printf '  %-6s %s\n' "$tool" "$(command -v "$tool")"
  else
    printf '  %-6s MISSING\n' "$tool"
    missing=1
  fi
done
if [[ "$missing" -ne 0 ]]; then
  echo
  echo "缺工具链。Ubuntu/Debian 上执行："
  echo "  sudo apt update && sudo apt install -y build-essential cmake ninja-build git"
  exit 1
fi
cmake --version | head -1
g++ --version | head -1

echo
echo "== 配置 =="
cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo

echo
echo "== 编译（-j$JOBS）=="
cmake --build "$BUILD_DIR" -j"$JOBS"

echo
echo "== 产物 =="
ls -lh "$BUILD_DIR/bin" | head -20

if [[ "$RUN_TESTS" -eq 1 ]]; then
  echo
  echo "== 复制层单元测试 =="
  ctest --test-dir "$BUILD_DIR" -R "LogReplicationTest" --output-on-failure

  echo
  echo "== 多进程复制 demo（1 leader + 3 follower）=="
  "$BUILD_DIR/bin/replication-demo" --base-port 18301
fi

echo
echo "完成。构建目录：$BUILD_DIR"
