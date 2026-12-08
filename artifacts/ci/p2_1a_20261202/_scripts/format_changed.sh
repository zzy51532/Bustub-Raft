#!/usr/bin/env bash
#
# P2-1a：用固定版本 clang-format 19.1.5 检查/格式化本批改动的 4 个 C/C++ 文件。
#
# 用法（WSL）：
#   bash artifacts/ci/p2_1a_20261202/_scripts/format_changed.sh          # 只检查
#   bash artifacts/ci/p2_1a_20261202/_scripts/format_changed.sh --fix    # 检查+格式化
#
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
cd "$ROOT" || exit 1
CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"
FILES=(
  src/include/replication/raft_test_hooks.h
  src/include/replication/raft_node.h
  src/replication/raft_node.cpp
  test/replica/term_vote_lease_safety_test.cpp
)
"$CF" --version
echo "---- dry-run --Werror ----"
"$CF" --dry-run --Werror "${FILES[@]}"
rc=$?
echo "dry_rc=$rc"
if [[ "${1:-}" == "--fix" ]]; then
  echo "---- clang-format -i ----"
  "$CF" -i "${FILES[@]}"
  echo "---- dry-run --Werror after fix ----"
  "$CF" --dry-run --Werror "${FILES[@]}" && echo "dry_after_rc=0" || echo "dry_after_rc=$?"
fi
exit 0
