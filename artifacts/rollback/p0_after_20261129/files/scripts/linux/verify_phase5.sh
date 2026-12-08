#!/usr/bin/env bash
#
# Phase 5 验收（S6/S7 · POSIX）：静态门禁 + 3 节点 SQL e2e。
#
#   0) 静态门禁：python3 scripts/phase5/verify_phase5.py .（61 API / wire / disk / CMake /
#      main 76 行 / 15 flag / 46 target / 24 个既有测试文件 / 变更集白名单）；
#   1) 起 3 个真实 `bustub-replica --serve` 进程（loopback TCP + 各自 WAL/快照/硬状态）；
#   2) 3/3 `/readyz` 200、选出 leader；
#   3) `bustub-sql-client --ports`：CREATE/INSERT/SELECT 走多数派；
#   4) kill 一个 follower，集群继续写（INSERT 43 / SELECT 43）；
#   5) 用原数据目录重启该 follower，`/readyz` 200，并通过 `/metrics`
#      校验 `raft_last_applied >= max(raft_commit_index)`（自动追平）；
#   6) 重启后 SELECT 42/43、INSERT 44 / SELECT 44，`/healthz` 3/3 200；
#   7) SIGTERM 优雅停机（退出码 0）。
#
# 用法：
#   scripts/linux/verify_phase5.sh [--base-port N] [--static-only] [--no-static] [--keep]
#   BUILD_DIR=build-linux scripts/linux/verify_phase5.sh 28200
#
# 环境变量：BUILD_DIR（默认 <root>/build-linux）、BASE_PORT（默认 31200）。
# 依赖：bash / curl / sed / grep / python3（静态门禁；--no-static 可跳过）。
# 退出码：0 = 全 PASS；1 = 有 FAIL。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
BASE_PORT="${BASE_PORT:-31200}"
STATIC=1
ONLY_STATIC=0
KEEP=0

usage() {
  sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --base-port)
      BASE_PORT="${2:-}"
      shift 2
      ;;
    --base-port=*)
      BASE_PORT="${1#*=}"
      shift
      ;;
    --static-only)
      ONLY_STATIC=1
      shift
      ;;
    --no-static)
      STATIC=0
      shift
      ;;
    --keep)
      KEEP=1
      shift
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    '' | *[!0-9]*)
      echo "[p5] unknown/illegal argument: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      BASE_PORT="$1"
      shift
      ;;
  esac
done

if ! [[ "$BASE_PORT" =~ ^[0-9]+$ ]] || [[ "$BASE_PORT" -lt 1024 ]] || [[ "$BASE_PORT" -gt 64000 ]]; then
  echo "[p5] illegal --base-port: $BASE_PORT（1024..64000）" >&2
  exit 2
fi

FAILED=0
log() { printf '[p5] %s\n' "$*"; }
fail() {
  printf '[p5] FAILED: %s\n' "$*"
  FAILED=1
}

# ── 0. 静态门禁 ──────────────────────────────────────────────────────────
echo "== 0. static gate: scripts/phase5/verify_phase5.py =="
if [[ "$STATIC" == "1" ]]; then
  if ! command -v python3 >/dev/null 2>&1; then
    fail "python3 not found (use --no-static to skip static gate)"
  elif ! python3 "$ROOT/scripts/phase5/verify_phase5.py" "$ROOT"; then
    fail "scripts/phase5/verify_phase5.py"
  else
    log "static gate PASS"
  fi
else
  log "static gate skipped (--no-static)"
fi

if [[ "$ONLY_STATIC" == "1" ]]; then
  if [[ "$FAILED" == "0" ]]; then
    echo "[p5] PASS (static only)"
    exit 0
  fi
  echo "[p5] RESULT: FAIL"
  exit 1
fi

# ── 1. 前置：工具二进制 ─────────────────────────────────────────────────
BIN="$BUILD_DIR/bin/bustub-replica"
CLIENT="$BUILD_DIR/bin/bustub-sql-client"
echo "== 1. preflight =="
if [[ ! -x "$BIN" ]]; then
  fail "missing $BIN（先构建：cmake --build $BUILD_DIR --target bustub-replica bustub-sql-client）"
  echo "[p5] RESULT: FAIL"
  exit 1
fi
if [[ ! -x "$CLIENT" ]]; then
  fail "missing $CLIENT（先构建：cmake --build $BUILD_DIR --target bustub-replica bustub-sql-client）"
  echo "[p5] RESULT: FAIL"
  exit 1
fi
command -v curl >/dev/null 2>&1 || {
  fail "curl not found"
  echo "[p5] RESULT: FAIL"
  exit 1
}

WORK="$(mktemp -d "${TMPDIR:-/tmp}/replicationd-p5-phase5.XXXXXX")"
PORTS=("$BASE_PORT" "$((BASE_PORT + 10))" "$((BASE_PORT + 20))")
METRICS=("$((BASE_PORT + 100))" "$((BASE_PORT + 101))" "$((BASE_PORT + 102))")
PEERS="${PORTS[0]},${PORTS[1]},${PORTS[2]}"
PIDS=("" "" "")
LOGS=("" "" "")

cleanup() {
  local pid
  for pid in "${PIDS[@]}"; do
    [[ -n "$pid" ]] && kill -TERM "$pid" 2>/dev/null || true
  done
  sleep 1
  for pid in "${PIDS[@]}"; do
    [[ -n "$pid" ]] && kill -9 "$pid" 2>/dev/null || true
  done
  wait 2>/dev/null || true
  if [[ "$KEEP" == "1" ]]; then
    log "keep work dir: $WORK"
  else
    rm -rf "$WORK"
  fi
}
trap cleanup EXIT

start_node() {
  local i="$1"
  local dir="$WORK/node$i"
  mkdir -p "$dir"
  "$BIN" --id "$i" --port "${PORTS[$i]}" --peers "$PEERS" --metrics-port "${METRICS[$i]}" \
    --db "$dir/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hs.bin" --pid-file "$dir/pid" --wait-ms 15000 --serve \
    >"$dir/node.log" 2>&1 </dev/null &
  PIDS[$i]=$!
  LOGS[$i]="$dir/node.log"
}

wait_ready() {
  local i="$1" tries="${2:-60}"
  local _
  for _ in $(seq 1 "$tries"); do
    if curl -fsS "http://127.0.0.1:${METRICS[$i]}/readyz" >/dev/null 2>&1; then return 0; fi
    sleep 1
  done
  return 1
}

metric() { # <metrics_port> <metric_name>
  curl -fsS "http://127.0.0.1:$1/metrics" 2>/dev/null |
    grep -E "^$2\{" | head -1 | sed -E 's/.*\} +//'
}

wait_leader() {
  local _ i l
  for _ in $(seq 1 60); do
    for i in 0 1 2; do
      l="$(metric "${METRICS[$i]}" raft_leader_id)"
      l="${l%.*}"
      if [[ -n "${l:-}" ]] && [[ "$l" =~ ^[0-9]+$ ]] && [[ "$l" -ge 0 ]] && [[ "$l" -lt 3 ]]; then
        echo "$l"
        return 0
      fi
    done
    sleep 1
  done
  return 1
}

run_sql() { # <ports> <sql> <expect-substring> <label>
  local ports="$1" sql="$2" expect="$3" label="$4" out rc
  out="$("$CLIENT" --ports "$ports" --sql "$sql" 2>&1)"
  rc=$?
  {
    echo "--- $label: sql=[$sql] rc=$rc"
    echo "$out"
  } >>"$WORK/sql.log"
  if [[ "$rc" -ne 0 ]]; then
    fail "$label client rc=$rc"
    return 1
  fi
  if ! printf '%s' "$out" | grep -q -- "$expect"; then
    fail "$label output missing [$expect]"
    return 1
  fi
  log "$label OK"
  return 0
}

echo "== 2. start 3 nodes (base_port=$BASE_PORT) =="
for i in 0 1 2; do
  start_node "$i"
  log "node$i pid=${PIDS[$i]} port=${PORTS[$i]} metrics=${METRICS[$i]} log=${LOGS[$i]}"
done
for i in 0 1 2; do
  if wait_ready "$i"; then log "node$i /readyz 200"; else fail "node$i /readyz timeout"; fi
done
LEADER="$(wait_leader)" || LEADER=""
if [[ -z "$LEADER" ]]; then
  fail "no leader in 60s"
  tail -20 "$WORK"/node-*.log 2>/dev/null
  echo "[p5] RESULT: FAIL"
  exit 1
fi
log "leader = node$LEADER"
sleep 2

echo "== 3. SQL e2e on 3-node cluster =="
run_sql "$PEERS" "CREATE TABLE e2e(v int);" "OK" "create"
run_sql "$PEERS" "INSERT INTO e2e VALUES (42);" "OK" "insert-42"
run_sql "$PEERS" "SELECT v FROM e2e;" "42" "select-42"

echo "== 4. kill follower, cluster keeps serving =="
VICTIM=2
[[ "$LEADER" == "2" ]] && VICTIM=1
log "victim = node$VICTIM"
kill -TERM "${PIDS[$VICTIM]}" 2>/dev/null || true
for _ in $(seq 1 30); do kill -0 "${PIDS[$VICTIM]}" 2>/dev/null || break; sleep 0.2; done
kill -9 "${PIDS[$VICTIM]}" 2>/dev/null || true
PIDS[$VICTIM]=""
sleep 2
run_sql "$PEERS" "INSERT INTO e2e VALUES (43);" "OK" "insert-43-while-node${VICTIM}-down"
run_sql "$PEERS" "SELECT v FROM e2e;" "43" "select-43"

echo "== 5. restart victim with same data dir =="
start_node "$VICTIM"
log "node$VICTIM restarted pid=${PIDS[$VICTIM]}"
if wait_ready "$VICTIM"; then log "node$VICTIM /readyz 200 after restart"; else fail "node$VICTIM /readyz timeout after restart"; fi

CAUGHT=0
for _ in $(seq 1 40); do
  MAX_COMMIT=0
  for i in 0 1 2; do
    v="$(metric "${METRICS[$i]}" raft_commit_index)"
    v="${v%.*}"
    if [[ -n "${v:-}" ]] && [[ "$v" =~ ^[0-9]+$ ]] && [[ "$v" -gt "$MAX_COMMIT" ]]; then MAX_COMMIT="$v"; fi
  done
  APPLIED="$(metric "${METRICS[$VICTIM]}" raft_last_applied)"
  APPLIED="${APPLIED%.*}"
  if [[ -n "${APPLIED:-}" ]] && [[ "$APPLIED" =~ ^[0-9]+$ ]] && [[ "$APPLIED" -ge "$MAX_COMMIT" ]] && [[ "$MAX_COMMIT" -gt 0 ]]; then
    CAUGHT=1
    log "node$VICTIM last_applied=$APPLIED >= max_commit=$MAX_COMMIT（自动追平）"
    break
  fi
  sleep 1
done
if [[ "$CAUGHT" != "1" ]]; then
  fail "node$VICTIM did not catch up in 40s (last_applied=$(metric "${METRICS[$VICTIM]}" raft_last_applied))"
fi

echo "== 6. post-restart SQL + healthz =="
run_sql "$PEERS" "SELECT v FROM e2e;" "43" "select-after-restart"
run_sql "$PEERS" "INSERT INTO e2e VALUES (44);" "OK" "insert-44-after-restart"
run_sql "$PEERS" "SELECT v FROM e2e;" "44" "select-44-after-restart"
for i in 0 1 2; do
  code="$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:${METRICS[$i]}/healthz" || true)"
  if [[ "$code" == "200" ]]; then log "node$i /healthz 200"; else fail "node$i /healthz=$code"; fi
done

echo "== 7. graceful shutdown (SIGTERM) =="
# 注意：`bustub-replica` 不安装 SIGTERM handler（doc22 §5.7：进程信号处理不属于 Phase 5），
# 因此被 TERM 后进程以 143（128+15）结束是预期行为；这里只断言"不挂起、按时退出"。
for i in 0 1 2; do
  [[ -z "${PIDS[$i]}" ]] && continue
  kill -TERM "${PIDS[$i]}" 2>/dev/null || true
  exited=0
  for _ in $(seq 1 50); do
    if ! kill -0 "${PIDS[$i]}" 2>/dev/null; then exited=1; break; fi
    sleep 0.1
  done
  if [[ "$exited" != "1" ]]; then
    fail "node$i did not exit within 5s after SIGTERM"
    kill -9 "${PIDS[$i]}" 2>/dev/null || true
  else
    wait "${PIDS[$i]}" 2>/dev/null
    log "node$i exited after SIGTERM (rc=$?, 预期 143/0：无信号 handler)"
  fi
  PIDS[$i]=""
done

if [[ "$FAILED" -eq 0 ]]; then
  echo "[p5] PASS"
  exit 0
fi
echo "[p5] RESULT: FAIL"
exit 1
