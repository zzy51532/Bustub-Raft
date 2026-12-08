#!/usr/bin/env bash
# 只读诊断：6 个非授权红文件的 ctime/mtime/hash/干跑错误摘要。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"
FILES=(
  src/include/bustub_replica/replica_readiness.h
  src/include/replication/filesystem_retry.h
  src/include/replication/snapshot_archiver.h
  src/include/replication/wal_archive.h
  src/include/replication/wal_log.h
  src/replication/wal_log.cpp
)
for f in "${FILES[@]}"; do
  stat -c '== %n' "$f"
  stat -c '   mtime=%y  ctime=%z  inode=%i  size=%s' "$f"
  echo "   sha256=$(sha256sum "$f" | awk '{print $1}')"
  err=$("$CF" --dry-run --Werror "$f" 2>&1 | head -6)
  echo "   dry-run(前6行):"
  printf '%s\n' "$err" | sed 's/^/     /'
done
echo
echo '=== 6 文件是否在 P2_3_S0 产物/备份里 ==='
ls -la artifacts/ci/p2_3_s0_20261202/ 2>/dev/null | head -20
