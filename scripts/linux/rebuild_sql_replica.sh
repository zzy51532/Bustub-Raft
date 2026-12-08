#!/usr/bin/env bash
# 重建一个被 fence 的 SQL 副本：
#   - 停止旧进程
#   - 把旧数据目录移到 nodeN.fenced.<timestamp>（保留证据）
#   - 以相同 id/port/peers 启动空节点，等 leader 发 InstallSnapshot
#   - 轮询 /readyz 直到恢复
#
# 用法：
#   scripts/linux/rebuild_sql_replica.sh \
#     --node 1 --port 27301 --peers 27300,27301,27302 \
#     --metrics-port 27401 --data-root artifacts/sql-replica/node1 \
#     --build-dir build-linux-debug --pid <old-pid>
#
# 注意：脚本只负责“重建”，不会自动判断 quorum；重建前确认剩余节点仍有多数派。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-build-linux-debug}"
NODE=""
PORT=""
PEERS=""
METRICS_PORT=""
DATA_ROOT=""
PID=""
FORCE=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --node) NODE="$2"; shift 2 ;;
    --port) PORT="$2"; shift 2 ;;
    --peers) PEERS="$2"; shift 2 ;;
    --metrics-port) METRICS_PORT="$2"; shift 2 ;;
    --data-root) DATA_ROOT="$2"; shift 2 ;;
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --pid) PID="$2"; shift 2 ;;
    --force) FORCE=1; shift ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$NODE" || -z "$PORT" || -z "$PEERS" || -z "$DATA_ROOT" ]]; then
  echo "usage: $0 --node N --port P --peers p0,p1,p2 --data-root DIR [--metrics-port M] [--pid PID] [--force]" >&2
  exit 2
fi
DATA_ROOT="$(cd "$(dirname "$DATA_ROOT")" && pwd)/$(basename "$DATA_ROOT")"
FENCE="$DATA_ROOT/FENCE"
if [[ -f "$FENCE" && $FORCE -eq 0 ]]; then
  echo "[rebuild] FENCE exists: $(cat "$FENCE")"
else
  echo "[rebuild] no FENCE (or --force); proceeding"
fi
BIN="$ROOT/$BUILD_DIR/bin/bustub-replica"
if [[ ! -x "$BIN" ]]; then
  echo "[rebuild] missing $BIN; build first" >&2
  exit 1
fi

if [[ -n "$PID" ]] && kill -0 "$PID" 2>/dev/null; then
  echo "[rebuild] stopping pid=$PID"
  kill -TERM "$PID" 2>/dev/null || true
  for _ in $(seq 1 20); do kill -0 "$PID" 2>/dev/null || break; sleep 0.2; done
  kill -9 "$PID" 2>/dev/null || true
fi

STAMP="$(date +%Y%m%d-%H%M%S)"
if [[ -d "$DATA_ROOT" ]]; then
  mv "$DATA_ROOT" "$DATA_ROOT.fenced.$STAMP"
  echo "[rebuild] old data -> $DATA_ROOT.fenced.$STAMP"
fi
mkdir -p "$DATA_ROOT"

LOG="$DATA_ROOT/rebuild.log"
EXTRA=()
if [[ -n "$METRICS_PORT" ]]; then EXTRA=(--metrics-port "$METRICS_PORT"); fi
"$BIN" \
  --id "$NODE" --port "$PORT" --peers "$PEERS" \
  --db "$DATA_ROOT/bustub.db" \
  --raft-data "$DATA_ROOT/raft" \
  --snapshot-dir "$DATA_ROOT/snap" \
  --hard-state "$DATA_ROOT/hs.bin" \
  --pid-file "$DATA_ROOT/rebuild.pid" \
  "${EXTRA[@]}" \
  --wait-ms 3000 --serve >"$LOG" 2>&1 &
NEW_PID=$!
echo "$NEW_PID" > "$DATA_ROOT/rebuild.pid"
echo "[rebuild] started pid=$NEW_PID; log=$LOG"

if [[ -n "$METRICS_PORT" ]]; then
  for _ in $(seq 1 60); do
    if curl -fsS "http://127.0.0.1:$METRICS_PORT/readyz" >/dev/null 2>&1; then
      echo "[rebuild] ready"
      exit 0
    fi
    sleep 1
  done
  echo "[rebuild] not ready in 60s; check $LOG" >&2
  exit 1
fi
echo "[rebuild] started (no metrics-port; cannot wait ready)"
