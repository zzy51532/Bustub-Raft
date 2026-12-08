#!/usr/bin/env bash
# 观察一个 SQL 副本的 /readyz；发现 FENCE 时自动调用 rebuild_sql_replica.sh。
# 适合没有 K8s operator 的单机/演示环境。
#
# 用法：
#   scripts/linux/watch_fenced_sql_replica.sh \
#     --node 1 --port 27301 --peers 27300,27301,27302 \
#     --metrics-port 27401 --data-root artifacts/sql-replica/node1 \
#     --build-dir build-linux-debug [--interval 2] [--once]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
NODE=""; PORT=""; PEERS=""; METRICS_PORT=""; DATA_ROOT=""; BUILD_DIR="build-linux-debug"; INTERVAL=2; ONCE=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --node) NODE="$2"; shift 2 ;;
    --port) PORT="$2"; shift 2 ;;
    --peers) PEERS="$2"; shift 2 ;;
    --metrics-port) METRICS_PORT="$2"; shift 2 ;;
    --data-root) DATA_ROOT="$2"; shift 2 ;;
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --interval) INTERVAL="$2"; shift 2 ;;
    --once) ONCE=1; shift ;;
    *) echo "unknown arg: $1" >&2; exit 2 ;;
  esac
done
if [[ -z "$NODE" || -z "$PORT" || -z "$PEERS" || -z "$METRICS_PORT" || -z "$DATA_ROOT" ]]; then
  echo "usage: $0 --node N --port P --peers p0,p1,p2 --metrics-port M --data-root DIR [--build-dir DIR] [--once]" >&2
  exit 2
fi
PID_FILE="$DATA_ROOT/rebuild.pid"

check_once() {
  local code
  code="$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$METRICS_PORT/readyz" 2>/dev/null || true)"
  if [[ "$code" == "200" ]]; then
    echo "[watch] node$NODE ready"
    return 0
  fi
  if [[ -f "$DATA_ROOT/FENCE" ]]; then
    echo "[watch] node$NODE fenced: $(cat "$DATA_ROOT/FENCE")"
    local pid=""
    if [[ -f "$PID_FILE" ]]; then pid="$(cat "$PID_FILE" 2>/dev/null || true)"; fi
    "$ROOT/scripts/linux/rebuild_sql_replica.sh" \
      --node "$NODE" --port "$PORT" --peers "$PEERS" --metrics-port "$METRICS_PORT" \
      --data-root "$DATA_ROOT" --build-dir "$BUILD_DIR" --force ${pid:+--pid "$pid"}
    return 0
  fi
  echo "[watch] node$NODE not ready (code=${code:-000}) but no FENCE; not rebuilding"
  return 1
}

if [[ "$ONCE" -eq 1 ]]; then
  check_once
  exit $?
fi
while true; do
  check_once || true
  sleep "$INTERVAL"
done
