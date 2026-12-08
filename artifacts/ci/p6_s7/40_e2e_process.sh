#!/usr/bin/env bash
# P6 S7: process-level 3-node SQL e2e (3 × bustub-replica --serve + bustub-sql-client --ports):
#   elect → CREATE/INSERT/SELECT → kill follower → more writes → restart follower with same data →
#   verify follower catch-up via /metrics (raft_last_applied >= leader raft_commit_index) → SELECT.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p6_s7/e2e_process
BIN=$ROOT/build-linux/bin/bustub-replica
CLIENT=$ROOT/build-linux/bin/bustub-sql-client
WORK=/tmp/p6_s7_e2e
rm -rf "$OUT" "$WORK"; mkdir -p "$OUT" "$WORK"
cd "$ROOT" || exit 1

echo "== build tools ==" | tee "$OUT/e2e.log"
cmake --build build-linux -j"$(nproc)" --target bustub-replica bustub-sql-client >"$OUT/tools_build.log" 2>&1
echo "tools_build_rc=$?" | tee -a "$OUT/e2e.log"

PORTS=(32600 32610 32620)
METRICS=(32700 32701 32702)
PEERS="32600,32610,32620"
PIDS=()
LOGS=()
FAILED=0
log() { printf '[e2e] %s\n' "$*"; }
fail() { printf '[e2e] FAILED: %s\n' "$*"; FAILED=1; }

cleanup() {
  local pid
  for pid in ${PIDS[@]+"${PIDS[@]}"}; do kill -TERM "$pid" 2>/dev/null || true; done
  sleep 1
  for pid in ${PIDS[@]+"${PIDS[@]}"}; do kill -9 "$pid" 2>/dev/null || true; done
}
trap cleanup EXIT

start_node() {
  local i=$1
  local dir="$WORK/node$1"
  mkdir -p "$dir"
  "$BIN" --id "$i" --port "${PORTS[$i]}" --peers "$PEERS" --metrics-port "${METRICS[$i]}" \
    --db "$dir/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hs.bin" --pid-file "$dir/pid" --wait-ms 15000 --serve \
    >"$dir/node.log" 2>&1 </dev/null &
  PIDS[$i]=$!
  LOGS[$i]="$dir/node.log"
}

wait_ready() {
  local i=$1 tries=${2:-60}
  for _ in $(seq 1 "$tries"); do
    if curl -fsS "http://127.0.0.1:${METRICS[$i]}/readyz" >/dev/null 2>&1; then return 0; fi
    sleep 1
  done
  return 1
}

metric() { # port name
  curl -fsS "http://127.0.0.1:$1/metrics" 2>/dev/null | grep -E "^$2\{" | head -1 | sed -E 's/.*\} +//'
}

wait_leader() {
  for _ in $(seq 1 60); do
    for i in 0 1 2; do
      l=$(metric "${METRICS[$i]}" raft_leader_id)
      if [ -n "${l:-}" ] && [ "${l%.*}" != "-1" ] && [ "${l%.*}" -ge 0 ] 2>/dev/null; then
        echo "${l%.*}"; return 0
      fi
    done
    sleep 1
  done
  return 1
}

run_sql() { # ports sql expect-substring label
  local ports=$1 sql=$2 expect=$3 label=$4
  local out rc
  out=$("$CLIENT" --ports "$ports" --sql "$sql" 2>&1); rc=$?
  echo "--- $label: sql=[$sql] rc=$rc" >>"$OUT/sql.log"
  echo "$out" >>"$OUT/sql.log"
  if [ "$rc" != "0" ]; then fail "$label client rc=$rc"; return 1; fi
  if ! printf '%s' "$out" | grep -q "$expect"; then fail "$label output missing [$expect]"; return 1; fi
  log "$label OK"
  return 0
}

echo "== start 3 nodes ==" | tee "$OUT/e2e.log"
for i in 0 1 2; do
  start_node "$i"; echo "node$i pid=${PIDS[$i]} log=${LOGS[$i]}" | tee -a "$OUT/e2e.log"
done
for i in 0 1 2; do
  if wait_ready "$i"; then log "node$i /readyz ok"; else fail "node$i /readyz timeout"; fi
done
leader=$(wait_leader); echo "leader_id=${leader:-none}" | tee -a "$OUT/e2e.log"
[ -z "${leader:-}" ] && fail "no leader in 60s"

sleep 2
run_sql "$PEERS" "CREATE TABLE e2e(v int);" "OK" "create"
run_sql "$PEERS" "INSERT INTO e2e VALUES (42);" "OK" "insert-42"
run_sql "$PEERS" "SELECT v FROM e2e;" "42" "select-42"
run_sql "$PEERS" "SELECT v FROM e2e;" "42" "select-42-again"

echo "== kill follower node2 ==" | tee -a "$OUT/e2e.log"
kill -TERM "${PIDS[2]}" 2>/dev/null || true
for _ in $(seq 1 30); do kill -0 "${PIDS[2]}" 2>/dev/null || break; sleep 0.2; done
kill -9 "${PIDS[2]}" 2>/dev/null || true
PIDS[2]=""
sleep 2

run_sql "$PEERS" "INSERT INTO e2e VALUES (43);" "OK" "insert-43-with-node2-down"
run_sql "$PEERS" "SELECT v FROM e2e;" "43" "select-43"

echo "== restart node2 (same data dir) ==" | tee -a "$OUT/e2e.log"
start_node 2; echo "node2 restarted pid=${PIDS[2]} log=${LOGS[2]}" | tee -a "$OUT/e2e.log"
if wait_ready 2; then log "node2 /readyz ok after restart"; else fail "node2 /readyz timeout after restart"; fi

echo "== catch-up check via /metrics ==" | tee -a "$OUT/e2e.log"
caught=0
for _ in $(seq 1 40); do
  commits=0
  for i in 0 1 2; do
    v=$(metric "${METRICS[$i]}" raft_commit_index); v=${v%.*}; [ -n "${v:-}" ] && [ "$v" -gt "$commits" ] 2>/dev/null && commits=$v
  done
  applied2=$(metric "${METRICS[2]}" raft_last_applied); applied2=${applied2%.*}
  if [ -n "${applied2:-}" ] && [ "${applied2:-0}" -ge "${commits:-0}" ] 2>/dev/null && [ "${commits:-0}" -gt 0 ]; then
    caught=1
    echo "node2 last_applied=$applied2 >= max_commit=$commits" | tee -a "$OUT/e2e.log"
    break
  fi
  sleep 1
done
[ "$caught" = "1" ] || fail "node2 did not catch up in 40s (last_applied=$(metric "${METRICS[2]}" raft_last_applied) commits=$(for i in 0 1 2; do printf '%s ' "$(metric "${METRICS[$i]}" raft_commit_index)"; done))"

run_sql "$PEERS" "SELECT v FROM e2e;" "43" "select-after-restart"
run_sql "$PEERS" "INSERT INTO e2e VALUES (44);" "OK" "insert-44-after-restart"
run_sql "$PEERS" "SELECT v FROM e2e;" "44" "select-44-after-restart"

echo "== /healthz + /metrics snapshot ==" | tee -a "$OUT/e2e.log"
for i in 0 1 2; do
  code=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:${METRICS[$i]}/healthz" || true)
  echo "node$i healthz=$code" | tee -a "$OUT/e2e.log"
  curl -fsS "http://127.0.0.1:${METRICS[$i]}/metrics" >"$OUT/metrics_node$i.txt" 2>/dev/null || true
done
grep -oE '^[a-z_]+' "$OUT/metrics_node0.txt" | sort -u >"$OUT/metric_names_node0.txt" 2>/dev/null || true
echo "metric_names=$(wc -l <"$OUT/metric_names_node0.txt" 2>/dev/null || echo 0)" | tee -a "$OUT/e2e.log"

echo "== graceful shutdown ==" | tee -a "$OUT/e2e.log"
for i in 0 1 2; do [ -n "${PIDS[$i]:-}" ] && kill -TERM "${PIDS[$i]}" 2>/dev/null || true; done
sleep 2
for i in 0 1 2; do [ -n "${PIDS[$i]:-}" ] && kill -9 "${PIDS[$i]}" 2>/dev/null || true; done
PIDS=()

if [ "$FAILED" = "0" ]; then echo "E2E_RESULT=PASS" | tee -a "$OUT/e2e.log"; else echo "E2E_RESULT=FAIL" | tee -a "$OUT/e2e.log"; fi
exit "$FAILED"
