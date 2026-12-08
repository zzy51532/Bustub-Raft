#!/usr/bin/env bash
# P1-S0b 证据采集（格式后，只读）：token 等价 / 语法编译 / format_check。
# 运行环境：WSL Ubuntu。输出：artifacts/rollback/P1_S0_20261202/_meta/post_format/
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
BASE="artifacts/rollback/P1_S0_20261202"
OUT="$BASE/_meta/post_format"
mkdir -p "$OUT"
CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"

{
  echo "== timestamp: $(date -Iseconds)"
  echo "== clang-format: $("$CF" --version)"
  echo
  echo "== wc -l/-c (post-format)"
  wc -l src/replication/tcp_transport.cpp src/replication/raft_node.cpp
  wc -c src/replication/tcp_transport.cpp src/replication/raft_node.cpp
  echo
  echo "== sha256 (post-format)"
  sha256sum src/replication/tcp_transport.cpp src/replication/raft_node.cpp
  echo
  echo "== only-this-task changed files (src/scripts/test/tools modified after 2026-12-02 00:20:00)"
  find src scripts test tools -type f -newermt '2026-12-02 00:20:00' | sort
  echo
  echo "== frozen file hashes (must equal baseline) "
  sha256sum src/replication/CMakeLists.txt src/include/replication/raft_node.h \
    src/include/replication/tcp_transport.h scripts/linux/format_baseline.txt
} >"$OUT/state_after_format.txt" 2>&1

# 1) token 等价（备份/格式前 vs 格式后）
{
  python3 "$BASE/_meta/token_equiv.py" \
    "$BASE/files/src/replication/tcp_transport.cpp" src/replication/tcp_transport.cpp
  echo "token_equiv tcp rc=$?"
  python3 "$BASE/_meta/token_equiv.py" \
    "$BASE/files/src/replication/raft_node.cpp" src/replication/raft_node.cpp
  echo "token_equiv raft rc=$?"
} >"$OUT/token_equiv.log" 2>&1

# 2) clang-format --files：两文件必须 rc=0
bash scripts/linux/format_check.sh --files src/replication/tcp_transport.cpp src/replication/raft_node.cpp \
  >"$OUT/format_check_files_after.log" 2>&1
echo "format_check_files_after rc=$?" >>"$OUT/format_check_files_after.log"

# 3) 语法编译（与 build 相同的 flag 集）
R="$PWD"
COMMON=(-DBUSTUB_ENABLE_S3=0 -I"$R/src" -I"$R/src/include" -I"$R/test/include" -I"$R/third_party" \
  -I"$R/third_party/fmt/include" -I"$R/third_party/libpg_query/include" \
  -I"$R/third_party/argparse/include" -I"$R/third_party/cpp_random_distributions" \
  -I"$R/third_party/backward-cpp" -O2 -g -DNDEBUG -std=gnu++17 -fPIC)
{
  echo "== g++ --version: $(/usr/bin/c++ --version | head -1)"
  for f in src/replication/tcp_transport.cpp src/replication/raft_node.cpp; do
    echo "== $f"
    /usr/bin/c++ "${COMMON[@]}" -fsyntax-only "$R/$f" && echo "SYNTAX_OK $f" || echo "SYNTAX_FAIL $f"
  done
} >"$OUT/syntax_only_after.log" 2>&1

echo "capture_post: done -> $OUT"
