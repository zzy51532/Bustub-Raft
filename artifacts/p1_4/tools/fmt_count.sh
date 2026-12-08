#!/usr/bin/env bash
# 统计指定文件在固定 clang-format 下的违规行数（--dry-run --Werror 的行数）。
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 1
CF=$HOME/.local/opt/clang-format-19.1.5/bin/clang-format
for f in "$@"; do
  if "$CF" --dry-run --Werror "$f" >/dev/null 2>/tmp/fmtcnt.err; then
    echo "CLEAN $f"
  else
    n=$(grep -c "error:" /tmp/fmtcnt.err || true)
    echo "DIRTY($n) $f"
    head -3 /tmp/fmtcnt.err | sed 's/^/    /'
  fi
done
