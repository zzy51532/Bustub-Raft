#!/usr/bin/env bash
# 诊断：6 个非 P2-5b 授权文件的 format 状态与基线登记（只读）。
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
  if "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then st=CLEAN; else st=RED; fi
  cur=$(sha256sum "$f" | awk '{print $1}')
  line=$(grep -F " $f" scripts/linux/format_baseline.txt | head -1)
  kind=$(awk '{print $1}' <<<"$line")
  oldhash=$(awk '{print $2}' <<<"$line")
  if [ "$kind" = "clean" ]; then drift="clean-always-checked"; elif [ "$cur" = "$oldhash" ]; then drift="debt-hash-same(exempt?)"; else drift="debt-hash-changed"; fi
  printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$st" "$kind" "${cur:0:16}" "${oldhash:0:16}" "$drift" "$(stat -c %y "$f" | cut -d. -f1)" "$f"
done
echo
echo "== 这些文件是否出现在 P2_B0 的 10 红名单 =="
sed -n '144,156p' artifacts/rollback/P2_B0_20261202/REPORT.md
