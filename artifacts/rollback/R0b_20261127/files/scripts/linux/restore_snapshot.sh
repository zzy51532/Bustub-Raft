#!/usr/bin/env bash
#
# 在线快照备份 MVP：恢复脚本。
# 把 backup_snapshot.sh 产出的 snap-<index> 世代复制到目标节点的 snapshot 目录。
# 目标快照目录必须为空（或显式 --force）；WAL 目录可以新建为空，节点会从快照 base 启动。
#
# 用法：
#   bash scripts/linux/restore_snapshot.sh \
#     --backup-dir artifacts/backup/node1 \
#     --snapshot-dir artifacts/restore/node1/snap
set -euo pipefail

BACKUP_DIR=""
SNAPSHOT_DIR=""
FORCE=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --backup-dir) BACKUP_DIR="$2"; shift 2 ;;
    --snapshot-dir) SNAPSHOT_DIR="$2"; shift 2 ;;
    --force) FORCE=1; shift ;;
    -h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "restore_snapshot: unknown arg: $1" >&2; exit 2 ;;
  esac
done
[[ -n "$BACKUP_DIR" && -n "$SNAPSHOT_DIR" ]] || { echo "restore_snapshot: --backup-dir/--snapshot-dir 必填" >&2; exit 2; }
[[ -f "$BACKUP_DIR/backup.meta" ]] || { echo "restore_snapshot: $BACKUP_DIR 不是合法备份" >&2; exit 1; }
INDEX="$(sed -n 's/^snapshot_index=//p' "$BACKUP_DIR/backup.meta")"
GEN="$BACKUP_DIR/snap-$INDEX"
[[ -f "$GEN/MANIFEST" && -f "$GEN/state.bin" ]] || { echo "restore_snapshot: 备份缺 snap-$INDEX" >&2; exit 1; }

mkdir -p "$SNAPSHOT_DIR"
if [[ -n "$(ls -A "$SNAPSHOT_DIR" 2>/dev/null || true)" && "$FORCE" -ne 1 ]]; then
  echo "restore_snapshot: 目标目录非空: $SNAPSHOT_DIR（--force 覆盖）" >&2
  exit 1
fi
if [[ "$FORCE" -eq 1 ]]; then
  rm -rf "$SNAPSHOT_DIR"/snap-*
fi
cp -a "$GEN" "$SNAPSHOT_DIR/"
echo "[restore] 已恢复 snap-$INDEX 到 $SNAPSHOT_DIR"
echo "[restore] 启动：replicationd --snapshot-dir '$SNAPSHOT_DIR' --data-dir <空 WAL 目录> --hard-state <新文件> --state-machine kv ..."
