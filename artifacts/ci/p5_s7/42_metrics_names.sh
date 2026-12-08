#!/usr/bin/env bash
# S7: /metrics metric-name set comparison between the pre-S5 golden binary (old main.cpp) and the
# current build-linux/bin/bustub-replica. Names must be identical (S7 action item).
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p5_s7/metrics_names
GOLD=/mnt/c/Users/Administrator/AppData/Local/Temp/p5_s5_backup/pkg/p5_pre_s5_bin
NEW=$ROOT/build-linux/bin/bustub-replica
WORK=/tmp/p5_s7_metrics
rm -rf "$OUT" "$WORK"; mkdir -p "$OUT" "$WORK"

run_one() { # name bin port metrics
  local name=$1
  local bin=$2
  local port=$3
  local mp=$4
  local dir="$WORK/$name"
  mkdir -p "$dir"
  "$bin" --id 0 --port "$port" --peers "$port" --metrics-port "$mp" \
    --db "$dir/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hs.bin" --wait-ms 15000 --serve >"$dir/node.log" 2>&1 </dev/null &
  local pid=$!
  local ok=0
  for _ in $(seq 1 40); do
    if curl -fsS "http://127.0.0.1:$mp/healthz" >/dev/null 2>&1; then ok=1; break; fi
    sleep 0.5
  done
  if [ "$ok" = 1 ]; then
    curl -fsS "http://127.0.0.1:$mp/metrics" >"$OUT/$name.metrics.txt" 2>/dev/null || true
    sed -E 's/\{.*//' "$OUT/$name.metrics.txt" | grep -v '^#' | awk 'NF{print $1}' | sort -u >"$OUT/$name.names.txt"
    echo "$name metric_names=$(wc -l <"$OUT/$name.names.txt")"
  else
    echo "$name FAILED to become healthy (see $dir/node.log)"; head -20 "$dir/node.log"
  fi
  kill -TERM "$pid" 2>/dev/null || true
  for _ in $(seq 1 20); do kill -0 "$pid" 2>/dev/null || break; sleep 0.2; done
  kill -9 "$pid" 2>/dev/null || true
}

run_one pre_s5 "$GOLD" 32800 32900
run_one post_s7 "$NEW" 32810 32910

{
  echo "== names diff (pre_s5 vs post_s7) =="
  if diff -u "$OUT/pre_s5.names.txt" "$OUT/post_s7.names.txt"; then
    echo "IDENTICAL metric name sets"
  fi
} | tee "$OUT/diff.txt"
