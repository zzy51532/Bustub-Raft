#!/usr/bin/env bash
# 把一个 SQL 副本的快照目录归档到本地备份根（可作为对象存储同步的前置步骤）。
# 用法:
#   scripts/linux/backup_sql_snapshot.sh --snapshot-dir artifacts/sql-replica/node0/snap \
#     --backup-root /backup/bustub-sql/node0 --retain 3
set -euo pipefail
SNAP=""
ROOT=""
RETAIN=3
while [[ $# -gt 0 ]]; do
  case "$1" in
    --snapshot-dir) SNAP="$2"; shift 2 ;;
    --backup-root) ROOT="$2"; shift 2 ;;
    --retain) RETAIN="$2"; shift 2 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done
if [[ -z "$SNAP" || -z "$ROOT" ]]; then
  echo "usage: $0 --snapshot-dir DIR --backup-root DIR [--retain N]" >&2
  exit 2
fi
if [[ ! -d "$SNAP" ]]; then
  echo "[backup] snapshot dir not found: $SNAP" >&2
  exit 1
fi
mkdir -p "$ROOT"
STAMP="$(date +%Y%m%d-%H%M%S)"
DEST="$ROOT/snapshot-$STAMP"
cp -a "$SNAP" "$DEST"
# 记录 applied index/term（取最新一代的 MANIFEST 或 state 摘要）
if [[ -f "$SNAP/MANIFEST" ]]; then cp -a "$SNAP/MANIFEST" "$DEST/MANIFEST.backup"; fi
{
  echo "snapshot=$SNAP"
  echo "backup=$DEST"
  echo "created_at=$STAMP"
  echo "retain=$RETAIN"
} > "$DEST/BACKUP_INFO"
# 只保留最近 N 份
mapfile -t OLD < <(find "$ROOT" -maxdepth 1 -mindepth 1 -type d -name 'snapshot-*' | sort)
COUNT=${#OLD[@]}
if (( COUNT > RETAIN )); then
  for ((i=0; i<COUNT-RETAIN; i++)); do
    echo "[backup] remove old ${OLD[$i]}"
    rm -rf -- "${OLD[$i]}"
  done
fi
echo "[backup] done: $DEST"
