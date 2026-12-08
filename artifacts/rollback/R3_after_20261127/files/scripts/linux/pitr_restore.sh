#!/usr/bin/env bash
# 精确 PITR 恢复：快照 + 截断到 target index 的 WAL。
# 1) 选择 <= target 的最新快照
# 2) 复制该代快照到输出目录
# 3) 用 pitr_truncate_wal.py 只复制 index <= target 的 WAL 记录
# 4) bustub-replica 启动后从快照 base 重放，apply 只到 target
set -euo pipefail
SNAPSHOT_ARCHIVE=""
WAL_ARCHIVE=""
TARGET=""
OUT=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --snapshot-archive) SNAPSHOT_ARCHIVE="$2"; shift 2 ;;
    --wal-archive) WAL_ARCHIVE="$2"; shift 2 ;;
    --target-index) TARGET="$2"; shift 2 ;;
    --output-dir) OUT="$2"; shift 2 ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done
if [[ -z "$SNAPSHOT_ARCHIVE" || -z "$WAL_ARCHIVE" || -z "$TARGET" || -z "$OUT" ]]; then
  echo "usage: $0 --snapshot-archive DIR --wal-archive DIR --target-index N --output-dir DIR" >&2
  exit 2
fi
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
mkdir -p "$OUT/snap" "$OUT/raft"
best=""
for d in "$SNAPSHOT_ARCHIVE"/snap-*; do
  [[ -d "$d" ]] || continue
  n="$(basename "$d" | sed 's/^snap-//')"
  [[ "$n" =~ ^[0-9]+$ ]] || continue
  (( n <= TARGET )) || continue
  if [[ -z "$best" || "$n" -gt "$best" ]]; then best="$n"; fi
done
if [[ -z "$best" ]]; then
  echo "[pitr] no snapshot <= $TARGET in $SNAPSHOT_ARCHIVE" >&2
  exit 1
fi
cp -a "$SNAPSHOT_ARCHIVE/snap-$best/." "$OUT/snap/"
python3 "$ROOT/scripts/linux/pitr_truncate_wal.py" \
  --archive "$WAL_ARCHIVE" --target "$TARGET" --snapshot-index "$best" --out "$OUT/raft"
cat > "$OUT/PITR_INFO" <<EOF
snapshot_index=$best
target_index=$TARGET
restore_mode=snapshot+truncated_wal
EOF
echo "[pitr] restored snapshot=$best target=$TARGET to $OUT"
echo "[pitr] start with: bustub-replica --db $OUT/bustub.db --raft-data $OUT/raft --snapshot-dir $OUT/snap ..."
