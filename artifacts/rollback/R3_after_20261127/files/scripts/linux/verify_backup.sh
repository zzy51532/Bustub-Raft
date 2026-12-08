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
WORK="${WORK_DIR:-$ROOT/artifacts/backup-verify}"
RAFTCTL="$BUILD_DIR/bin/raftctl"
REPLICATIOND="$BUILD_DIR/bin/replicationd"
BACKUP="$ROOT/scripts/linux/backup_snapshot.sh"
RESTORE="$ROOT/scripts/linux/restore_snapshot.sh"

[[ -x "$RAFTCTL" && -x "$REPLICATIOND" ]] || { echo "verify_backup: 先构建 $BUILD_DIR" >&2; exit 1; }

rm -rf "$WORK"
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
