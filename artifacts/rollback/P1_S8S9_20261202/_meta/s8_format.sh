#!/usr/bin/env bash
# P1-S8（49b §3.10.1/2）：format 收尾 —— 对改动文件 + P1 新增文件逐个 clang-format 复核。
# 只读（--dry-run --Werror）；-i 只用于 S8 改动的那一个 .cpp。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1

CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"
if [ ! -x "$CF" ]; then
  echo "[format] clang-format 19.1.5 不存在：$CF" >&2
  exit 2
fi
echo "[format] $("$CF" --version)"

changed=(src/replication/raft_node.cpp)
old_two=(src/replication/tcp_transport.cpp src/replication/raft_node.cpp)
new_files=(
  src/replication/raft_recovery.cpp
  src/replication/raft_apply.cpp
  src/replication/raft_election.cpp
  src/replication/raft_replication.cpp
  src/replication/raft_read.cpp
  src/replication/raft_snapshot.cpp
  src/replication/wire_codec.cpp
  src/replication/replica_server.cpp
  src/replication/replica_server_serve.cpp
  src/replication/socket_posix.cpp
  src/replication/socket_win32.cpp
)
internal_headers=(
  src/replication/socket_internal.h
  src/replication/wire_codec_internal.h
  src/replication/replica_server_internal.h
  src/replication/raft_node_internal.h
)

echo
echo "== 1) 格式化 S8 改动文件（-i，幂等） =="
"$CF" -i "${changed[@]}" && echo "  -i OK: ${changed[*]}"

echo
echo "== 2) 逐个 --dry-run --Werror（新文件 + 两个旧 .cpp + 4 个内部头） =="
rc=0
for f in "${old_two[@]}" "${new_files[@]}" "${internal_headers[@]}"; do
  if "$CF" --dry-run --Werror "$f" >/tmp/cf_one.log 2>&1; then
    printf 'PASS  %s\n' "$f"
  else
    printf 'FAIL  %s\n' "$f"
    sed 's/^/      /' /tmp/cf_one.log | head -20
    rc=1
  fi
done
echo
echo "RESULT: $([ "$rc" -eq 0 ] && echo PASS || echo FAILED)"
exit "$rc"
