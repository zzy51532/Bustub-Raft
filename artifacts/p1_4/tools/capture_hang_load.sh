#!/usr/bin/env bash
# 负载放大下的 hang 复现：12 个 CPU burner 制造"刚跑完重负载 CI"的调度压力，
# 再循环跑 replica_no_setter_after_start_test（gdb 作为父进程，abort 时抓全线程栈）。
# 用法：capture_hang_load.sh <max_runs> <outdir> [burners]
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
MAX=${1:-120}
OUT=${2:?outdir}
BURNERS=${3:-10}
mkdir -p "$OUT"
BIN=./build-linux/test/replica_no_setter_after_start_test

burner_pids=()
for _ in $(seq 1 "$BURNERS"); do
  (while :; do :; done) &
  burner_pids+=("$!")
done
cleanup() {
  for pid in "${burner_pids[@]}"; do kill "$pid" 2>/dev/null || true; done
}
trap cleanup EXIT

echo "burners=$BURNERS max_runs=$MAX load=$(cut -d' ' -f1-3 /proc/loadavg)"
found=1
for i in $(seq 1 "$MAX"); do
  tmp=$(mktemp -d "/tmp/p1_hangload.XXXXXX")
  log="$OUT/hangload.$i.log"
  TMPDIR="$tmp" gdb -q -batch \
    -ex "set pagination off" \
    -ex "set print thread-events off" \
    -ex "run" \
    -ex "thread apply all bt" \
    --args "$BIN" --gtest_brief=1 >"$log" 2>&1
  rc=$?
  rm -rf "$tmp"
  if grep -q "watchdog timeout" "$log"; then
    echo "CAPTURED run=$i rc=$rc log=$log"
    found=0
    break
  fi
  if [ "$rc" -ne 0 ]; then
    echo "nonzero run=$i rc=$rc log=$log"
  fi
done
echo "load_after=$(cut -d' ' -f1-3 /proc/loadavg)"
exit "$found"
