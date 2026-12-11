#!/usr/bin/env bash
#
# 在线快照备份 MVP 的端到端验证：
#   1) 起 3 节点、写入并触发快照备份；
#   2) 备份后继续写（不应进入备份）；
#   3) 用备份恢复一个单节点，校验快照点状态可读、备份之后的写不可见；
#   4) 清理所有进程。
#
# 用法：bash scripts/linux/verify_backup.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
# 默认用 ext4 上的临时目录：WSL 的 /mnt/c（drvfs）上 snapshot 发布 rename 偶发
# Permission denied，测试不应该依赖 Windows 盘的可写语义。
if [[ -n "${WORK_DIR:-}" ]]; then
  WORK="$WORK_DIR"
  if [[ -e "$WORK" ]] && [[ -n "$(ls -A "$WORK" 2>/dev/null || true)" ]]; then
    echo "verify_backup: WORK_DIR 非空，拒绝覆盖: $WORK" >&2
    exit 2
  fi
else
  WORK="$(mktemp -d "${TMPDIR:-/tmp}/bustub-backup-verify.XXXXXX")"
fi
RAFTCTL="$BUILD_DIR/bin/raftctl"
REPLICATIOND="$BUILD_DIR/bin/replicationd"
BACKUP="$ROOT/scripts/linux/backup_snapshot.sh"
RESTORE="$ROOT/scripts/linux/restore_snapshot.sh"

[[ -x "$RAFTCTL" && -x "$REPLICATIOND" ]] || { echo "verify_backup: 先构建 $BUILD_DIR" >&2; exit 1; }

mkdir -p "$WORK"

PIDS=()
cleanup() {
  for pid in "${PIDS[@]:-}"; do
    kill -TERM "$pid" 2>/dev/null || true
  done
  sleep 0.2
  for pid in "${PIDS[@]:-}"; do
    kill -KILL "$pid" 2>/dev/null || true
  done
}
trap cleanup EXIT

pick_port() {
  python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
}

PORTS=()
while [[ ${#PORTS[@]} -lt 4 ]]; do
  p="$(pick_port)"
  duplicate=0
  for old in "${PORTS[@]:-}"; do [[ "$old" == "$p" ]] && duplicate=1; done
  [[ "$duplicate" -eq 0 ]] && PORTS+=("$p")
done
P0="${PORTS[0]}"; P1="${PORTS[1]}"; P2="${PORTS[2]}"; P4="${PORTS[3]}"
PEERS="0:127.0.0.1:$P0,1:127.0.0.1:$P1,2:127.0.0.1:$P2"
CSV="$P0,$P1,$P2"
echo "[verify] ports: $P0 $P1 $P2 (restore: $P4)"

start_node() {
  local id="$1" port="$2" peers="$3" base="$4"
  mkdir -p "$base"
  "$REPLICATIOND" --id "$id" --port "$port" --peers "$peers" \
    --data-dir "$base/wal" --snapshot-dir "$base/snap" --hard-state "$base/hard_state.bin" \
    --state-machine kv --metrics-port 0 --log-level warn \
    >"$base/node.log" 2>&1 &
  PIDS+=("$!")
}

for i in 0 1 2; do
  start_node "$i" "${PORTS[$i]}" "$PEERS" "$WORK/node$i"
done

wait_leader() {
  local ports_args=() p
  IFS=',' read -r -a arr <<< "$1"
  for p in "${arr[@]}"; do ports_args+=(--port "$p"); done
  for _ in $(seq 1 200); do
    if "$RAFTCTL" "${ports_args[@]}" --leader >/dev/null 2>&1; then return 0; fi
    sleep 0.05
  done
  return 1
}

echo "[verify] 等待 leader ..."
wait_leader "$CSV" || { echo "verify_backup: 3 节点没有选出 leader" >&2; exit 1; }
LEADER_PORT="$("$RAFTCTL" --port "$P0" --port "$P1" --port "$P2" --leader)"
LEADER_ID=0
[[ "$LEADER_PORT" == "$P1" ]] && LEADER_ID=1
[[ "$LEADER_PORT" == "$P2" ]] && LEADER_ID=2
LEADER_SNAP="$WORK/node$LEADER_ID/snap"
echo "[verify] leader=node$LEADER_ID port=$LEADER_PORT snap=$LEADER_SNAP"

echo "[verify] 写 10 条 ..."
for i in $(seq 0 9); do
  "$RAFTCTL" --port "$P0" --port "$P1" --port "$P2" --propose "k$i=v$i" >/dev/null
done

echo "[verify] 触发在线备份 ..."
bash "$BACKUP" --build-dir "$BUILD_DIR" --ports "$CSV" --snapshot-dir "$LEADER_SNAP" \
  --backup-dir "$WORK/backup"
[[ -f "$WORK/backup/backup.meta" ]] || { echo "verify_backup: 没有 backup.meta" >&2; exit 1; }

echo "[verify] 备份后再写 k0=after ..."
"$RAFTCTL" --port "$P0" --port "$P1" --port "$P2" --propose "k0=after" >/dev/null

echo "[verify] 恢复到一个全新单节点 ..."
bash "$RESTORE" --backup-dir "$WORK/backup" --snapshot-dir "$WORK/restore/snap"
# 方向一 C4（docs/整合/34 §12.2）：RecoverFromWal 现在要求 HST1.term ≥ 快照/日志最大 term。
# 恢复节点的 hard state 是全新的（不存在 = term 0），而备份快照的 MANIFEST 带 last_term：
# 直接启动会被正确的"term 回退"保护 FENCE。恢复工具的正确行为是**按备份点初始化 hard state**，
# 因此这里从 MANIFEST 读 last_term 生成一份合法的 20 字节 HST1
# （magic(4)='HST1' | version(1)=1 | reserved(3) | term(4) | voted_for(4)=-1 | crc32(4)，全小端）。
RESTORE_INDEX="$(sed -n 's/^snapshot_index=//p' "$WORK/backup/backup.meta")"
python3 - "$WORK/backup/snap-$RESTORE_INDEX/MANIFEST" "$WORK/restore/hard_state.bin" <<'PY'
import struct
import sys
import zlib

manifest_path, output_path = sys.argv[1], sys.argv[2]
fields = {}
with open(manifest_path, encoding="utf-8") as manifest:
    for line in manifest:
        if "=" in line:
            key, value = line.strip().split("=", 1)
            fields[key] = value
term = int(fields["last_term"])
voted_for = 0xFFFFFFFF  # -1：未投票
head = struct.pack("<IB3xII", 0x31545348, 1, term, voted_for)
crc = zlib.crc32(head) & 0xFFFFFFFF
with open(output_path, "wb") as out:
    out.write(head + struct.pack("<I", crc))
PY
echo "[restore] 已按备份点 last_term 初始化 hard state：$WORK/restore/hard_state.bin"

# 方向一 C4 后复验（docs/整合/37 P0-6）：脚本生成的"启动前 HST1"必须合法——
# 20 字节 / magic 'HST1' / version 1 / term == MANIFEST.last_term / voted_for=-1 / CRC32，
# 否则严格 FENCE 会拒绝启动。这里留档 + 断言，避免"恢复成功"只靠进程行为反推。
cp "$WORK/restore/hard_state.bin" "$WORK/restore/hard_state.pre_start.bin"
python3 - "$WORK/restore/hard_state.pre_start.bin" "$WORK/backup/snap-$RESTORE_INDEX/MANIFEST" <<'PY'
import struct
import sys
import zlib

hst_path, manifest_path = sys.argv[1], sys.argv[2]
with open(hst_path, "rb") as handle:
    data = handle.read()
fields = {}
with open(manifest_path, encoding="utf-8") as manifest:
    for line in manifest:
        if "=" in line:
            key, value = line.strip().split("=", 1)
            fields[key] = value
want_term = int(fields["last_term"])
if len(data) != 20:
    raise SystemExit(f"C4 HST1 长度 {len(data)} != 20")
magic, version = struct.unpack_from("<IB", data, 0)
hst_term, voted_for, crc = struct.unpack_from("<III", data, 8)
if magic != 0x31545348 or version != 1:
    raise SystemExit("C4 HST1 magic/version 非法")
if zlib.crc32(data[:16]) & 0xFFFFFFFF != crc:
    raise SystemExit("C4 HST1 CRC32 非法")
if hst_term != want_term:
    raise SystemExit(f"C4 HST1 term={hst_term} != MANIFEST.last_term={want_term}")
if voted_for != 0xFFFFFFFF:
    raise SystemExit(f"C4 HST1 voted_for={voted_for} != -1")
print(f"[restore] C4 HST1 ok: magic=HST1 version=1 bytes=20 term={hst_term} (==MANIFEST.last_term) voted_for=-1 crc32={crc:08x}")
PY
start_node 0 "$P4" "0:127.0.0.1:$P4" "$WORK/restore"
wait_leader "$P4" || { echo "verify_backup: 恢复节点没有选出 leader" >&2; tail -40 "$WORK/restore/node.log" >&2; exit 1; }

# 恢复节点是新 leader：no-op 提交前 Query 会 fail-closed，重试到读成功。
QUERY0=""
for _ in $(seq 1 100); do
  if QUERY0="$("$RAFTCTL" --port "$P4" --query k0 2>/dev/null)" && grep -q "found=1" <<< "$QUERY0"; then
    break
  fi
  sleep 0.05
done
echo "[verify] 恢复节点 query k0 -> $QUERY0"
grep -q "found=1" <<< "$QUERY0" || { echo "verify_backup: k0 没恢复出来" >&2; exit 1; }
grep -q "value=v0" <<< "$QUERY0" || { echo "verify_backup: k0 的值不是备份点状态" >&2; exit 1; }

QUERY_AFTER="$("$RAFTCTL" --port "$P4" --query k0_after 2>/dev/null || true)"
# 备份之后写的是 k0=after（覆盖 k0），恢复点应仍是 v0；上面已经校验。
echo "[verify] 备份之后的覆盖写未进入恢复点 ✓"

echo "[verify] ALL PASS：在线快照备份 + 恢复闭环"
echo "[verify] work=$WORK"

# 可选：显式要求把产物拷贝回仓库/指定目录（默认不碰 artifacts/backup-verify）
if [[ -n "${COPY_TO:-}" ]]; then
  rm -rf "$COPY_TO"
  mkdir -p "$COPY_TO"
  cp -a "$WORK"/. "$COPY_TO"/
  echo "[verify] 产物已拷贝到 $COPY_TO"
fi
