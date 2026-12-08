#!/usr/bin/env bash
#
# C12：对复制层源码做 clang-format 检查。
# 只覆盖本项目维护的目录：src/replication、src/include/replication、新增测试。
# 本机没有 clang-format 时明确跳过（CI 输出里能看到 "skipped"），不阻塞其它检查。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

if ! command -v clang-format >/dev/null 2>&1; then
  echo "[format] skipped：clang-format 未安装（建议 clang-format >= 15）"
  exit 0
fi

shopt -s nullglob
files=(
  src/replication/*.cpp
  src/include/replication/*.h
  test/recovery/file_util_test.cpp
  test/recovery/wal_record_test.cpp
  test/recovery/log_test.cpp
  test/recovery/multi_node_test.cpp
  test/recovery/auth_test.cpp
)

if [[ ${#files[@]} -eq 0 ]]; then
  echo "[format] no files"
  exit 0
fi

if clang-format --dry-run --Werror "${files[@]}" 2>/tmp/format_check.err; then
  echo "[format] ok：${#files[@]} 个文件符合 .clang-format（$(clang-format --version)）"
  exit 0
fi
echo "[format] 以下文件需要 clang-format -i：" >&2
sed 's/^/  /' /tmp/format_check.err >&2
exit 1
