#!/usr/bin/env bash
#
# 在线快照备份 MVP（目标 B 短周期项）。
#
# 步骤：通过 raftctl 让 leader 立即打一代快照 → 校验 MANIFEST/CRC →
#       把不可变的 snap-<index> 世代复制到备份目录 → 写 backup.meta。
#
# 边界：这是"在线快照备份"，RPO = 触发快照时刻；不是 PITR/连续 WAL 归档。
#
# 用法：
#   bash scripts/linux/backup_snapshot.sh \
#     --build-dir build-linux \
#     --ports 23001,23002,23003 \
#     --snapshot-dir artifacts/showcase/data/node1/snap \
#     --backup-dir artifacts/backup/node1
#
# 可选：--auth-token <token>（所有节点一致时）
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="$ROOT/build-linux"
PORTS=""
SNAPSHOT_DIR=""
BACKUP_DIR=""
AUTH_TOKEN=""
FORCE=0

usage() {
  sed -n '2,26p' "$0" | sed 's/^# \{0,1\}//'
  exit 2
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --ports) PORTS="$2"; shift 2 ;;
    --snapshot-dir) SNAPSHOT_DIR="$2"; shift 2 ;;
    --backup-dir) BACKUP_DIR="$2"; shift 2 ;;
    --auth-token) AUTH_TOKEN="$2"; shift 2 ;;
    --force) FORCE=1; shift ;;
    -h|--help) usage ;;
    *) echo "backup_snapshot: unknown arg: $1" >&2; usage ;;
  esac
done

if [[ -z "$PORTS" || -z "$SNAPSHOT_DIR" || -z "$BACKUP_DIR" ]]; then
  echo "backup_snapshot: --ports/--snapshot-dir/--backup-dir 必填" >&2
  usage
fi
RAFTCTL="$BUILD_DIR/bin/raftctl"
[[ -x "$RAFTCTL" ]] || { echo "backup_snapshot: 找不到 $RAFTCTL（先构建）" >&2; exit 1; }

PORT_ARGS=()
IFS=',' read -r -a PORT_LIST <<< "$PORTS"
for p in "${PORT_LIST[@]}"; do
  [[ "$p" =~ ^[0-9]+$ ]] || { echo "backup_snapshot: 非法端口: $p" >&2; exit 1; }
  PORT_ARGS+=(--port "$p")
done
AUTH_ARGS=()
if [[ -n "$AUTH_TOKEN" ]]; then
  AUTH_ARGS=(--auth-token "$AUTH_TOKEN")
fi

echo "[backup] 触发快照 ..."
SNAP_OUT="$("$RAFTCTL" "${PORT_ARGS[@]}" "${AUTH_ARGS[@]}" --snapshot)"
echo "[backup] $SNAP_OUT"
INDEX="$(printf '%s\n' "$SNAP_OUT" | sed -n 's/.*index=\([0-9][0-9]*\).*/\1/p')"
BYTES="$(printf '%s\n' "$SNAP_OUT" | sed -n 's/.*bytes=\([0-9][0-9]*\).*/\1/p')"
[[ -n "$INDEX" && "$INDEX" -gt 0 ]] || { echo "backup_snapshot: 快照 index 非法: $SNAP_OUT" >&2; exit 1; }

GEN="$SNAPSHOT_DIR/snap-$INDEX"
[[ -f "$GEN/MANIFEST" && -f "$GEN/state.bin" ]] || {
  echo "backup_snapshot: 找不到快照世代 $GEN（检查 --snapshot-dir 是否为 leader 的目录）" >&2
  exit 1
}

if [[ -e "$BACKUP_DIR/snap-$INDEX" && "$FORCE" -ne 1 ]]; then
  echo "backup_snapshot: $BACKUP_DIR/snap-$INDEX 已存在（--force 覆盖）" >&2
  exit 1
fi
mkdir -p "$BACKUP_DIR"
rm -rf "$BACKUP_DIR/snap-$INDEX"
cp -a "$GEN" "$BACKUP_DIR/"

# 校验 MANIFEST 里的 state_bytes/state_crc，防止复制到半截/坏文件。
python3 - "$BACKUP_DIR/snap-$INDEX" <<'PY'
import pathlib, re, sys, zlib
gen = pathlib.Path(sys.argv[1])
manifest = (gen / "MANIFEST").read_text().splitlines()
fields = {}
for line in manifest:
    if "=" in line:
        k, v = line.split("=", 1)
        fields[k.strip()] = v.strip()
state = (gen / "state.bin").read_bytes()
if int(fields["state_bytes"]) != len(state):
    raise SystemExit(f"backup: state_bytes 不匹配: {fields['state_bytes']} != {len(state)}")
crc = zlib.crc32(state) & 0xFFFFFFFF
if f"{crc:08x}" != fields["state_crc"]:
    raise SystemExit(f"backup: state_crc 不匹配: {fields['state_crc']} != {crc:08x}")
print(f"backup: MANIFEST 校验通过 index={fields['last_index']} term={fields['last_term']} bytes={len(state)}")
PY

cat > "$BACKUP_DIR/backup.meta" <<EOF
format=1
snapshot_index=$INDEX
snapshot_bytes=$BYTES
source_snapshot_dir=$SNAPSHOT_DIR
created_at_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)
note=online snapshot backup; RPO=snapshot trigger time; not PITR
EOF

echo "[backup] 完成：$BACKUP_DIR/snap-$INDEX"
echo "[backup] 恢复：bash scripts/linux/restore_snapshot.sh --backup-dir '$BACKUP_DIR' --snapshot-dir <目标节点>/snap"
