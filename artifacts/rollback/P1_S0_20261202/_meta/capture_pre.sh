#!/usr/bin/env bash
# P1-S0b 证据采集（格式前，只读）：记录 clang-format 前的工作区状态。
# 运行环境：WSL Ubuntu（clang-format 19.1.5 为 manylinux 二进制，Windows/MSYS 不能执行）。
# 输出目录：artifacts/rollback/P1_S0_20261202/_meta/pre_format/
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
BASE="artifacts/rollback/P1_S0_20261202"
OUT="$BASE/_meta/pre_format"
mkdir -p "$OUT"
CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"

{
  echo "== timestamp: $(date -Iseconds)"
  echo "== clang-format: $("$CF" --version)"
  echo
  echo "== wc -l/-c"
  wc -l src/replication/tcp_transport.cpp src/replication/raft_node.cpp
  wc -c src/replication/tcp_transport.cpp src/replication/raft_node.cpp
  echo
  echo "== sha256 (workspace, pre-format)"
  sha256sum src/replication/tcp_transport.cpp src/replication/raft_node.cpp \
    scripts/linux/format_baseline.txt src/replication/CMakeLists.txt \
    src/include/replication/raft_node.h src/include/replication/tcp_transport.h
  echo
  echo "== format_baseline entries (debt/clean)"
  echo "debt=$(grep -c '^debt ' scripts/linux/format_baseline.txt) clean=$(grep -c '^clean ' scripts/linux/format_baseline.txt) lines=$(wc -l < scripts/linux/format_baseline.txt)"
  grep -n 'src/replication/tcp_transport.cpp\|src/replication/raft_node.cpp' scripts/linux/format_baseline.txt
  echo
  echo "== git: $(git rev-parse --is-inside-work-tree 2>&1)"
} >"$OUT/state.txt" 2>&1

# 1) 基线副本 vs 工作区：token 等价自检（证明备份是逐字节副本、脚本本身可用）
python3 "$BASE/_meta/token_equiv.py" \
  "$BASE/files/src/replication/tcp_transport.cpp" src/replication/tcp_transport.cpp \
  >"$OUT/token_equiv_identity.log" 2>&1
echo "token_equiv_identity rc=$?" >>"$OUT/token_equiv_identity.log"
python3 "$BASE/_meta/token_equiv.py" \
  "$BASE/files/src/replication/raft_node.cpp" src/replication/raft_node.cpp \
  >>"$OUT/token_equiv_identity.log" 2>&1
echo "token_equiv_identity(raft) rc=$?" >>"$OUT/token_equiv_identity.log"

# 2) clang-format 前：两文件应当 FAIL（debt），证明"格式债"真实存在
bash scripts/linux/format_check.sh --files src/replication/tcp_transport.cpp src/replication/raft_node.cpp \
  >"$OUT/format_check_files_before.log" 2>&1
echo "format_check_files_before rc=$?" >>"$OUT/format_check_files_before.log"

# 3) 既有 format 状态（ratchet 红文件 / --all 红数 / 基线 hash 漂移）
bash "$BASE/_meta/format_state.sh" >"$OUT/format_state_before.txt" 2>&1
echo "format_state_before rc=$?" >>"$OUT/format_state_before.txt"

# 4) 编译基线：用 build-linux/compile_commands.json 的同一组编译参数做 -fsyntax-only
R="$PWD"
COMMON=(-DBUSTUB_ENABLE_S3=0 -I"$R/src" -I"$R/src/include" -I"$R/test/include" -I"$R/third_party" \
  -I"$R/third_party/fmt/include" -I"$R/third_party/libpg_query/include" \
  -I"$R/third_party/argparse/include" -I"$R/third_party/cpp_random_distributions" \
  -I"$R/third_party/backward-cpp" -O2 -g -DNDEBUG -std=gnu++17 -fPIC)
{
  echo "== g++ --version: $(/usr/bin/c++ --version | head -1)"
  echo "== flags: ${COMMON[*]}"
  echo
  for f in src/replication/tcp_transport.cpp src/replication/raft_node.cpp; do
    echo "== $f"
    /usr/bin/c++ "${COMMON[@]}" -fsyntax-only "$R/$f" && echo "SYNTAX_OK $f" || echo "SYNTAX_FAIL $f"
  done
} >"$OUT/syntax_only_before.log" 2>&1
echo "syntax_only_before rc=$?" >>"$OUT/syntax_only_before.log"

echo "capture_pre: done -> $OUT"
ls -l "$OUT"
