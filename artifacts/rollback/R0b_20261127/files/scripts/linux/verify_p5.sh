#!/usr/bin/env bash
#
# P5 验收：故障注入 + 强制崩溃 + soak。
#
#   1) fault_injection_test：WAL/快照/安装失败时，不能回 ACK、不能回收日志、不能改状态机；
#   2) crash_matrix_test：在 fsync 前/后 fork 子进程直接 _Exit(9)，恢复语义必须自洽；
#   3) soak：3 节点持续写入 N 秒，期间 kill -9 + 重启节点，最后所有副本追上已 ACK 的写入，
#      且内存/线程数没有失控增长。
#
# 用法：scripts/linux/verify_p5.sh [base_port]
#   SOAK_SECONDS=30 scripts/linux/verify_p5.sh 24000
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
BASE_PORT="${1:-24000}"
SOAK_SECONDS="${SOAK_SECONDS:-30}"
WORK="$(mktemp -d /tmp/replicationd-p5.XXXXXX)"
PIDS=()
FAILED=0
LAST_PID=0

log() { printf '[p5] %s\n' "$*"; }
fail() {
  printf '[p5] FAILED: %s\n' "$*"
  FAILED=1
}

cleanup() {
  for pid in "${PIDS[@]:-}"; do kill -9 "$pid" 2>/dev/null || true; done
  wait 2>/dev/null || true
}
trap cleanup EXIT

port_of() { echo $((BASE_PORT + $1 * 10)); }

start_node() {
  local id="$1"
  "$BUILD_DIR/bin/replicationd" \
    --id "$id" --port "$(port_of "$id")" \
    --peers "0:$(port_of 0),1:$(port_of 1),2:$(port_of 2)" \
    --data-dir "$WORK/wal-$id" --snapshot-dir "$WORK/snap-$id" --hard-state "$WORK/hs-$id" \
    --state-machine kv --snapshot-interval-ms 100 \
    --metrics-port $((BASE_PORT + 100 + id)) >>"$WORK/node-$id.log" 2>&1 &
  LAST_PID=$!
}

wait_leader() {
  "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" \
    --wait-leader --timeout-ms "$1" >/dev/null 2>&1
}

wait_log() {
  "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" \
    --wait-log "$1" --timeout-ms "$2" >/dev/null 2>&1
}

min_commit() {
  "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" --status 2>/dev/null |
    sed -n 's/.*commit=\([0-9]*\).*/\1/p' | sort -n | head -1
}

echo "== 1. fault injection =="
if [[ -x "$BUILD_DIR/test/fault_injection_test" ]]; then
  if ! "$BUILD_DIR/test/fault_injection_test" --gtest_brief=1 >"$WORK/fault.log" 2>&1; then
    fail "fault_injection_test"
    tail -20 "$WORK/fault.log"
  else
    log "fault_injection_test passed"
  fi
else
  fail "missing $BUILD_DIR/test/fault_injection_test"
fi

echo "== 2. crash matrix (fork + _Exit before/after fsync) =="
if [[ -x "$BUILD_DIR/test/crash_matrix_test" ]]; then
  if ! "$BUILD_DIR/test/crash_matrix_test" --gtest_brief=1 >"$WORK/crash.log" 2>&1; then
    fail "crash_matrix_test"
    tail -20 "$WORK/crash.log"
  else
    log "crash_matrix_test passed"
  fi
else
  fail "missing $BUILD_DIR/test/crash_matrix_test"
fi

echo "== 3. soak: ${SOAK_SECONDS}s with random kill -9 =="
for id in 0 1 2; do
  start_node "$id"
  PIDS[$id]=$LAST_PID
done
if ! wait_leader 20000; then
  fail "no leader at soak start"
  tail -10 "$WORK"/node-*.log
  exit 1
fi

acked=0
round=0
max_rss_kb=0
max_threads=0
soak_end=$((SECONDS + SOAK_SECONDS))
while [[ $SECONDS -lt $soak_end ]]; do
  round=$((round + 1))
  if "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" \
    --propose "s$round" --count 3 >/dev/null 2>&1; then
    acked=$((acked + 3))
  fi
  # 每 6 轮制造一次节点故障（轮换，避免总是打同一个）
  if ((round % 6 == 0)); then
    victim=$((round / 6 % 3))
    kill -9 "${PIDS[$victim]}" 2>/dev/null
    wait "${PIDS[$victim]}" 2>/dev/null
    start_node "$victim"
    PIDS[$victim]=$LAST_PID
    log "killed and restarted node $victim at round $round (acked=$acked)"
    wait_leader 10000 || true
  fi
  for id in 0 1 2; do
    pid="${PIDS[$id]}"
    if [[ -d "/proc/$pid" ]]; then
      rss=$(awk '/VmRSS/{print $2}' "/proc/$pid/status" 2>/dev/null || echo 0)
      threads=$(ls "/proc/$pid/task" 2>/dev/null | wc -l)
      [[ ${rss:-0} -gt $max_rss_kb ]] && max_rss_kb=$rss
      [[ ${threads:-0} -gt $max_threads ]] && max_threads=$threads
    fi
  done
  sleep 0.2
done
log "proposed and ACKed $acked entries in $round rounds"

if ! wait_log "$acked" 45000; then
  fail "replicas did not catch up to $acked entries"
else
  log "all 3 replicas reached log >= $acked"
fi
# commit 点可能比 log 落后一点（心跳推进）；而且 kill 过 leader 之后，
# 新 leader 必须靠"当前任期的一条新记录"才能把旧任期的尾部一起带进 commit
# （Raft 只按当前任期推 commit）。所以收尾先补一条 drain 提案，再等 commit。
drain_deadline=$((SECONDS + 30))
while [[ $SECONDS -lt $drain_deadline ]]; do
  if "$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" \
    --propose "drain" >/dev/null 2>&1; then
    acked=$((acked + 1))
    log "drain proposal committed (acked=$acked)"
    break
  fi
  sleep 0.3
done
commit_deadline=$((SECONDS + 20))
while [[ $SECONDS -lt $commit_deadline ]]; do
  c=$(min_commit)
  [[ -n "${c:-}" && "$c" -ge "$acked" ]] && break
  sleep 0.2
done
log "min commit index = ${c:-unknown} (acked=$acked)"
if [[ -z "${c:-}" || "$c" -lt "$acked" ]]; then
  fail "commit index below acked entries"
fi

log "max RSS=${max_rss_kb}KB, max threads=$max_threads"
if [[ $max_rss_kb -gt 524288 ]]; then
  fail "RSS above 512MB (${max_rss_kb}KB)"
fi
if [[ $max_threads -gt 200 ]]; then
  fail "thread count above 200 (${max_threads})"
fi

# 最终一致性：每个节点都至少到 acked，且没有节点日志比另一个少一截
status=$("$BUILD_DIR/bin/raftctl" --port "$(port_of 0)" --port "$(port_of 1)" --port "$(port_of 2)" --status)
echo "$status"
logs=$(echo "$status" | sed -n 's/.*log=\([0-9]*\).*/\1/p' | sort -n)
min_log=$(echo "$logs" | head -1)
max_log=$(echo "$logs" | tail -1)
if [[ $((max_log - min_log)) -gt 3 ]]; then
  fail "replica logs diverge: min=$min_log max=$max_log"
fi

for id in 0 1 2; do
  kill -TERM "${PIDS[$id]}" 2>/dev/null
  wait "${PIDS[$id]}" 2>/dev/null
  rc=$?
  [[ $rc -eq 0 ]] || fail "node $id exited $rc on SIGTERM after soak"
done

if [[ $FAILED -eq 0 ]]; then
  echo "[p5] PASS"
  exit 0
fi
echo "[p5] RESULT: FAIL"
exit 1
