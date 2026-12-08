#!/usr/bin/env bash
# 串行重建 build-linux 下 P1-4 相关的少量 target（只 link/少量编译；不动 build/）。
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 1
rc=0
for target in "$@"; do
  echo "== build target: $target $(date -Is)"
  cmake --build build-linux --target "$target" -j"$(nproc)" 2>&1 | tail -3 || rc=1
  [ "$rc" -ne 0 ] && break
done
exit "$rc"
