#!/usr/bin/env bash
# 把本地快照/WAL 归档同步到对象存储。
# 优先用 rclone（s3/oss 等）；其次 aws s3；否则退化为本地目录镜像（便于测试）。
# 用法:
#   scripts/linux/sync_archive_object_store.sh --source /backup/bustub --target remote:bucket/bustub
set -euo pipefail
SRC=""
TARGET=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --source) SRC="$2"; shift 2 ;;
    --target) TARGET="$2"; shift 2 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done
if [[ -z "$SRC" || -z "$TARGET" ]]; then
  echo "usage: $0 --source DIR --target <rclone-remote:path|s3://bucket/prefix|local-dir>" >&2
  exit 2
fi
if command -v rclone >/dev/null 2>&1; then
  exec rclone sync "$SRC" "$TARGET" --checksum --create-empty-src-dirs
fi
if [[ "$TARGET" == s3://* ]] && command -v aws >/dev/null 2>&1; then
  exec aws s3 sync "$SRC" "$TARGET" --delete
fi
# local fallback: deterministic mirror, used by tests without cloud credentials
mkdir -p "$TARGET"
exec rsync -a --delete "$SRC"/ "$TARGET"/
