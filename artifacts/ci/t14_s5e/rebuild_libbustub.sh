#!/usr/bin/env bash
# T14 / S5e：在最终树上强制重新编译本次改动的两个 translation unit 并重建 libbustub，
# 作为"最终树自身完整编译证据"（普通增量构建只会显示 test 目标重编/链接）。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t14_s5e"
cd "$ROOT" || exit 1

echo "before:"
sha256sum src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
  src/include/replication/raft_node.h src/replication/raft_node.cpp

# 删掉本次改动的两个 TU 的对象（不动源码、不动其它 target），强制重编 + 重链接 static lib。
rm -f build-linux/src/replication/CMakeFiles/bustub_replication.dir/raft_node.cpp.o \
      build-linux/src/replication/CMakeFiles/bustub_replication.dir/tcp_transport.cpp.o \
      build-linux/src/replication/CMakeFiles/bustub_replication.dir/replicated_wal.cpp.o

cmake --build build-linux -j16 --target bustub >"$OUT/logs/build_libbustub.log" 2>&1
rc=$?
echo "LIBBUILD_EXIT=$rc"
cat "$OUT/logs/build_libbustub.log"
echo "warning/error lines: $(grep -cE '(^|: )(warning|error):' "$OUT/logs/build_libbustub.log" || true)"

echo "after:"
sha256sum src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
  src/include/replication/raft_node.h src/replication/raft_node.cpp
echo "LIBBUILD_OK=$([ "$rc" -eq 0 ] && echo 1 || echo 0)"
exit "$rc"
