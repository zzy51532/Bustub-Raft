#!/usr/bin/env bash
#
# 精确 PITR 恢复：快照世代 + 截断到 target index 的分段 WAL。
#
# 流程：
#   1) 在 --snapshot-archive 里选择 index <= target 的最大快照世代；
#   2) 校验快照 MANIFEST/state_crc（由 pitr_truncate_wal.py 完成，退出码 3）；
#   3) pitr_truncate_wal.py 校验 WAL 段头/记录 CRC/连续性，只保留
#      (snapshot_index, target] 的记录，写出合法的 wal-<start>.log + CURRENT，
#      并断言最后 index 精确等于 target（退出码 4/5/6/7）；
#   4) 生成 hard_state（term = max(snapshot last_term, WAL max term)，voted_for=-1），
#      避免恢复节点 term 回退；
#   5) 快照按快照原布局 snap-<index>/{MANIFEST,state.bin} 复制（不摊平）。
#
# 输出布局：
#   <output-dir>/snap/snap-<N>/{MANIFEST,state.bin}    # SnapshotStore 只认 snap-<N>/
#   <output-dir>/raft/{CURRENT,wal-<start>.log}         # CURRENT.base_index == snapshot N
#   <output-dir>/hard_state.bin                        # HST1: term/voted_for
#   <output-dir>/PITR_INFO                             # 恢复元数据（可审计）
#   <output-dir>/PITR_WAL_META                         # WAL 截断细节（机器可读）
#
# 退出码（2-7 为各类失败，0 成功）：
#   2 参数/用法/输出目录非空（未加 --force）
#   3 快照归档缺快照或 MANIFEST/state_crc 非法
#   4 target <= 所选快照 index（PITR target 必须晚于快照 base）
#   5 WAL 缺段/不连续
#   6 WAL 段头/记录 CRC 或格式损坏
#   7 WAL 归档在 target 之前结束（最后 index != target）
#
# 用法：
#   bash scripts/linux/pitr_restore.sh \
#     --snapshot-archive artifacts/backup-verify/backup \
#     --wal-archive artifacts/backup-verify/node0/wal \
#     --target-index 13 \
#     --output-dir artifacts/pitr-restore
#   可选：--state-machine kv|log（只写入 PITR_INFO，默认 kv）、--force
set -euo pipefail

SNAPSHOT_ARCHIVE=""
WAL_ARCHIVE=""
TARGET=""
OUT=""
STATE_MACHINE="kv"
FORCE=0

usage() {
  sed -n '2,39p' "$0" | sed 's/^# \{0,1\}//'
  exit 2
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --snapshot-archive) SNAPSHOT_ARCHIVE="${2:-}"; shift 2 ;;
    --wal-archive) WAL_ARCHIVE="${2:-}"; shift 2 ;;
    --target-index) TARGET="${2:-}"; shift 2 ;;
    --output-dir) OUT="${2:-}"; shift 2 ;;
    --state-machine) STATE_MACHINE="${2:-}"; shift 2 ;;
    --force) FORCE=1; shift ;;
    -h|--help) usage ;;
    *) echo "pitr_restore: unknown arg: $1" >&2; usage ;;
  esac
done

if [[ -z "$SNAPSHOT_ARCHIVE" || -z "$WAL_ARCHIVE" || -z "$TARGET" || -z "$OUT" ]]; then
  echo "pitr_restore: --snapshot-archive/--wal-archive/--target-index/--output-dir 均为必填" >&2
  usage
fi
if [[ ! "$TARGET" =~ ^[0-9]+$ ]] || (( 10#$TARGET <= 0 )); then
  echo "pitr_restore: --target-index 必须是正整数（got '$TARGET'）" >&2
  exit 2
fi
TARGET=$(( 10#$TARGET ))

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
PYTHON="${PYTHON:-python3}"
if ! command -v "$PYTHON" >/dev/null 2>&1; then
  echo "pitr_restore: 需要 python3（可用 PYTHON=<path> 覆盖）" >&2
  exit 2
fi
TRUNC="$ROOT/scripts/linux/pitr_truncate_wal.py"
if [[ ! -f "$TRUNC" ]]; then
  echo "pitr_restore: 找不到 $TRUNC" >&2
  exit 2
fi

# ---- 1) 选快照：index <= target 的最大世代 ----------------------------------
if [[ ! -d "$SNAPSHOT_ARCHIVE" ]]; then
  echo "pitr_restore: 快照归档目录不存在: $SNAPSHOT_ARCHIVE" >&2
  exit 3
fi
BEST=""
for dir in "$SNAPSHOT_ARCHIVE"/snap-*; do
  [[ -d "$dir" ]] || continue
  name="$(basename "$dir")"
  suffix="${name#snap-}"
  [[ "$suffix" =~ ^[0-9]+$ ]] || continue
  index=$(( 10#$suffix ))
  (( index <= TARGET )) || continue
  if [[ -z "$BEST" || "$index" -gt "$BEST" ]]; then
    BEST="$index"
  fi
done
if [[ -z "$BEST" ]]; then
  echo "pitr_restore: $SNAPSHOT_ARCHIVE 里没有 index <= $TARGET 的快照世代" >&2
  exit 3
fi
SNAP_DIR="$SNAPSHOT_ARCHIVE/snap-$BEST"
if [[ ! -f "$SNAP_DIR/MANIFEST" || ! -f "$SNAP_DIR/state.bin" ]]; then
  echo "pitr_restore: 快照世代不完整（缺 MANIFEST/state.bin）: $SNAP_DIR" >&2
  exit 3
fi

# ---- 2) 输出目录策略：非空需 --force；失败时清理本次新建的半成品 ------------
CREATED_OUT=0
if [[ -e "$OUT" ]]; then
  if [[ -n "$(ls -A "$OUT" 2>/dev/null || true)" ]]; then
    if [[ "$FORCE" -ne 1 ]]; then
      echo "pitr_restore: 输出目录非空: $OUT（用 --force 覆盖）" >&2
      exit 2
    fi
    rm -rf "$OUT/snap" "$OUT/raft" "$OUT/hard_state.bin" "$OUT/PITR_INFO" "$OUT/PITR_WAL_META"
  fi
else
  mkdir -p "$OUT"
  CREATED_OUT=1
fi
cleanup() {
  local rc=$?
  if [[ "$rc" -ne 0 && "$CREATED_OUT" -eq 1 ]]; then
    rm -rf "$OUT"
  fi
}
trap cleanup EXIT

# ---- 3) 快照+WAL 校验与 WAL 截断（退出码原样透传） ---------------------------
mkdir -p "$OUT/raft"
set +e
"$PYTHON" "$TRUNC" \
  --archive "$WAL_ARCHIVE" \
  --snapshot-dir "$SNAP_DIR" \
  --target "$TARGET" \
  --out "$OUT/raft" \
  --hard-state "$OUT/hard_state.bin" \
  --meta "$OUT/PITR_WAL_META" \
  --state-machine "$STATE_MACHINE"
TRUNC_RC=$?
set -e
if [[ "$TRUNC_RC" -ne 0 ]]; then
  echo "pitr_restore: 快照/WAL 校验或截断失败（exit $TRUNC_RC）" >&2
  exit "$TRUNC_RC"
fi
if [[ ! -f "$OUT/hard_state.bin" || ! -f "$OUT/PITR_WAL_META" ]]; then
  echo "pitr_restore: 截断器没有产出 hard_state.bin/PITR_WAL_META" >&2
  exit 3
fi

# ---- 4) 快照按 snap-<N>/ 原布局复制（绝不摊平） ------------------------------
mkdir -p "$OUT/snap"
rm -rf "${OUT:?}/snap/snap-$BEST"
cp -a "$SNAP_DIR" "$OUT/snap/"
if [[ -e "$OUT/snap/MANIFEST" || ! -f "$OUT/snap/snap-$BEST/MANIFEST" ]]; then
  echo "pitr_restore: 快照复制布局错误（必须保持 snap-$BEST/ 子目录）: $OUT/snap" >&2
  exit 3
fi

# ---- 5) 元数据一致性自检：CURRENT.base_index == 快照 index -------------------
meta_get() {
  sed -n "s/^$1=//p" "$OUT/PITR_WAL_META" | head -n 1
}
CURRENT_BASE="$(sed -n 's/^base_index=//p' "$OUT/raft/CURRENT" | head -n 1)"
if [[ "$CURRENT_BASE" != "$BEST" ]]; then
  echo "pitr_restore: CURRENT.base_index=$CURRENT_BASE 与快照 index=$BEST 不一致" >&2
  exit 3
fi
SNAPSHOT_TERM="$(meta_get snapshot_term)"
LAST_WAL_INDEX="$(meta_get last_wal_index)"
LAST_WAL_TERM="$(meta_get last_wal_term)"
HARD_STATE_TERM="$(meta_get hard_state_term)"
RECORDS_REPLAYED="$(meta_get records_replayed)"
SEGMENTS_EMITTED="$(meta_get segments_emitted)"
if [[ -z "$SNAPSHOT_TERM" || -z "$LAST_WAL_INDEX" || -z "$LAST_WAL_TERM" || -z "$HARD_STATE_TERM" ]]; then
  echo "pitr_restore: PITR_WAL_META 缺字段" >&2
  exit 3
fi
if [[ "$LAST_WAL_INDEX" != "$TARGET" ]]; then
  echo "pitr_restore: 截断后 last_wal_index=$LAST_WAL_INDEX != target=$TARGET" >&2
  exit 7
fi

# ---- 6) 可审计的恢复元数据 ---------------------------------------------------
cat > "$OUT/PITR_INFO" <<EOF
format=1
snapshot_index=$BEST
snapshot_term=$SNAPSHOT_TERM
target_index=$TARGET
target_term=$LAST_WAL_TERM
last_wal_index=$LAST_WAL_INDEX
last_wal_term=$LAST_WAL_TERM
records_replayed=$RECORDS_REPLAYED
segments_emitted=$SEGMENTS_EMITTED
hard_state_term=$HARD_STATE_TERM
voted_for=-1
state_machine=$STATE_MACHINE
restore_mode=snapshot+truncated_wal
snapshot_dir=$OUT/snap
snapshot_generation=$OUT/snap/snap-$BEST
wal_dir=$OUT/raft
hard_state_file=$OUT/hard_state.bin
source_snapshot_archive=$SNAPSHOT_ARCHIVE
source_wal_archive=$WAL_ARCHIVE
created_at_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)
EOF

echo "[pitr] restored snapshot=$BEST (term=$SNAPSHOT_TERM) target=$TARGET last_index=$LAST_WAL_INDEX to $OUT"
echo "[pitr] layout: $OUT/snap/snap-$BEST/ (kept) + $OUT/raft/ (CURRENT.base_index=$BEST) + $OUT/hard_state.bin (term=$HARD_STATE_TERM voted_for=-1)"
echo "[pitr] start with: replicationd --id 0 --port <PORT> --peers 0:127.0.0.1:<PORT> \\"
echo "[pitr]   --data-dir '$OUT/raft' --snapshot-dir '$OUT/snap' --hard-state '$OUT/hard_state.bin' --state-machine '$STATE_MACHINE'"
