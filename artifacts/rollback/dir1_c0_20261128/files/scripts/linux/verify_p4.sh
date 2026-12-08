#!/usr/bin/env bash
#
# P4 验收：部署/运维相关的行为，必须从进程外部观察，不能只看单元测试。
#
#   1) --check-config：坏配置在启动前被拒绝；
#   2) 3 节点集群起来后能提交、能追平；
#   3) SIGTERM 优雅停机：退出码 0，已 ACK 的写入重启后还在；
#   4) leader 被杀后能重新选主（记录不可用时间）；
#   5) 滚动重启 3 个节点，集群始终有 leader；
#   6) 备份恢复演练：从一份数据目录副本起一个单节点，日志条数对得上。
#
# 用法：scripts/linux/verify_p4.sh [base_port]
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
BASE_PORT="${1:-21000}"
WORK="$(mktemp -d /tmp/replicationd-p4.XXXXXX)"
PIDS=()
FAILED=0

log() { printf '[p4] %s\n' "$*"; }
fail() {
  printf '[p4] FAILED: %s\n' "$*"
  FAILED=1
}

cleanup() {
  for pid in "${PIDS[@]:-}"; do
    kill -9 "$pid" 2>/dev/null || true
  done
  wait 2>/dev/null || true
}
trap cleanup EXIT

port_of() { echo $((BASE_PORT + $1 * 10)); }
metrics_of() { echo $((BASE_PORT + 100 + $1)); }

# start_node <id> <wal_dir> <snap_dir> <hs_path> [extra args...]
# 注意：不能用 $(start_node ...) 取 pid —— 命令替换会开子 shell，daemon 变成
# 孙进程，主 shell 既 wait 不到也杀不准。这里通过 LAST_PID 回传。
start_node() {
  local id="$1" wal="$2" snap="$3" hs="$4"
  shift 4
  local port
  port="$(port_of "$id")"
  "$BUILD_DIR/bin/replicationd" \
    --id "$id" --port "$port" \
    --peers "0:$(port_of 0),1:$(port_of 1),2:$(port_of 2)" \
    --data-dir "$wal" --snapshot-dir "$snap" --hard-state "$hs" \
    --state-machine kv --snapshot-interval-ms 100 \
    --metrics-port "$(metrics_of "$id")" "$@" >>"$WORK/node-$id.log" 2>&1 &
  LAST_PID=$!
}

wait_leader() {
  "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" \
    --wait-leader --timeout-ms "${1:-15000}" >/dev/null 2>&1
}

wait_log() {
  "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" \
    --wait-log "$1" --timeout-ms "${2:-20000}" >/dev/null 2>&1
}

propose() {
  "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" \
    --propose "$1" --count "$2" >/dev/null
}

echo "== build =="
if [[ ! -x "$BUILD_DIR/bin/replicationd" || ! -x "$BUILD_DIR/bin/raftctl" ]]; then
  fail "missing $BUILD_DIR/bin/replicationd or raftctl (build first)"
  exit 1
fi

echo "== 1. --check-config rejects a bad config =="
if "$BUILD_DIR/bin/replicationd" --check-config --id 0 --port 7000 --metrics-port 7000 \
  --data-dir "$WORK/bad" >/dev/null 2>&1; then
  fail "bad config (metrics_port == port) should be rejected"
else
  log "bad config rejected"
fi
if ! "$BUILD_DIR/bin/replicationd" --check-config --id 0 --port 7000 --metrics-port 7001 \
  --data-dir "$WORK/ok/wal" --snapshot-dir "$WORK/ok/snap" --hard-state "$WORK/ok/hs" >/dev/null 2>&1; then
  fail "valid config should pass --check-config"
else
  log "valid config accepted"
fi

echo "== 2. start a 3-node cluster and commit =="
for id in 0 1 2; do
  start_node "$id" "$WORK/wal-$id" "$WORK/snap-$id" "$WORK/hs-$id"
  PIDS[$id]=$LAST_PID
done
if ! wait_leader 20000; then
  fail "no leader in 20s"
  tail -20 "$WORK"/node-*.log
  exit 1
fi
log "leader elected"
if ! propose "k" 20; then
  fail "proposals failed"
  exit 1
fi
if ! wait_log 20 20000; then
  fail "replicas did not reach log 20"
  exit 1
fi
log "20 entries committed on all 3 nodes"

echo "== 3. SIGTERM follower: exit code 0, nothing lost after restart =="
victim=2
kill -TERM "${PIDS[$victim]}"
wait "${PIDS[$victim]}"
rc=$?
if [[ $rc -ne 0 ]]; then
  fail "node $victim exited with $rc (expected 0 on SIGTERM)"
else
  log "node $victim exited 0 on SIGTERM"
fi
if ! grep -q "shutdown_complete" "$WORK/node-$victim.log"; then
  fail "no shutdown_complete log record"
fi
start_node "$victim" "$WORK/wal-$victim" "$WORK/snap-$victim" "$WORK/hs-$victim"
PIDS[$victim]=$LAST_PID
if ! wait_log 20 20000; then
  fail "restarted node $victim did not recover its log"
else
  log "restarted node recovered 20 committed entries"
fi

echo "== 4. kill the leader and measure re-election =="
leader_port="$("$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" --leader)"
leader_id=$(( (leader_port - BASE_PORT) / 10 ))
log "current leader is node $leader_id (port $leader_port)"
start_ns=$(date +%s%N)
kill -9 "${PIDS[$leader_id]}"
wait "${PIDS[$leader_id]}" 2>/dev/null
if ! wait_leader 10000; then
  fail "no leader after killing node $leader_id"
else
  elapsed_ms=$(( ($(date +%s%N) - start_ns) / 1000000 ))
  log "new leader in ${elapsed_ms}ms after kill -9"
fi
start_node "$leader_id" "$WORK/wal-$leader_id" "$WORK/snap-$leader_id" "$WORK/hs-$leader_id"
PIDS[$leader_id]=$LAST_PID
if ! wait_log 20 20000; then
  fail "node $leader_id did not catch up after restart"
fi

echo "== 5. rolling restart =="
for id in 0 1 2; do
  kill -TERM "${PIDS[$id]}"
  wait "${PIDS[$id]}"
  rc=$?
  [[ $rc -eq 0 ]] || fail "rolling restart: node $id exited $rc"
  start_node "$id" "$WORK/wal-$id" "$WORK/snap-$id" "$WORK/hs-$id"
  PIDS[$id]=$LAST_PID
  if ! wait_leader 15000; then
    fail "no leader after restarting node $id"
  fi
done
log "rolling restart kept a leader throughout"
if ! propose "r" 10; then
  fail "proposals after rolling restart failed"
fi
if ! wait_log 30 20000; then
  fail "cluster did not reach log 30 after rolling restart"
fi

echo "== 6. backup/restore drill =="
for id in 0 1 2; do
  kill -TERM "${PIDS[$id]}"
  wait "${PIDS[$id]}"
done
mkdir -p "$WORK/restore"
cp -a "$WORK/wal-0" "$WORK/restore/wal"
cp -a "$WORK/snap-0" "$WORK/restore/snap"
cp -a "$WORK/hs-0" "$WORK/restore/hs"
restore_port=$((BASE_PORT + 500))
"$BUILD_DIR/bin/replicationd" --id 0 --port "$restore_port" --peers "0:$restore_port" \
  --data-dir "$WORK/restore/wal" --snapshot-dir "$WORK/restore/snap" --hard-state "$WORK/restore/hs" \
  --state-machine kv >>"$WORK/restore.log" 2>&1 &
restore_pid=$!
PIDS+=("$restore_pid")
if ! "$BUILD_DIR/bin/raftctl" --port "$restore_port" --wait-leader --timeout-ms 15000 >/dev/null 2>&1; then
  fail "restored node did not become leader"
else
  "$BUILD_DIR/bin/raftctl" --port "$restore_port" --status
  restored_log="$("$BUILD_DIR/bin/raftctl" --port "$restore_port" --status | sed -n 's/.*log=\([0-9]*\).*/\1/p')"
  if [[ "${restored_log:-0}" -lt 20 ]]; then
    fail "restored node has log=$restored_log (expected >= 20)"
  else
    log "restored node has log=$restored_log"
  fi
fi

if [[ $FAILED -eq 0 ]]; then
  echo "[p4] PASS"
  exit 0
fi
echo "[p4] RESULT: FAIL"
exit 1
