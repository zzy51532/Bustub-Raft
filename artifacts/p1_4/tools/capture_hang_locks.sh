#!/usr/bin/env bash
# 带锁对象诊断的 hang 复现：abort 时打印相关 mutex 结构（含 __owner）与关键对象地址。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
MAX=${1:-150}
OUT=${2:?outdir}
mkdir -p "$OUT"
BIN=./build-linux/test/replica_no_setter_after_start_test
for i in $(seq 1 "$MAX"); do
  tmp=$(mktemp -d "/tmp/p1_hang2.XXXXXX")
  log="$OUT/hangdiag.$i.log"
  TMPDIR="$tmp" gdb -q -batch \
    -ex "set pagination off" \
    -ex "set print thread-events off" \
    -ex "run" \
    -ex "thread apply all bt" \
    -ex "thread 1" -ex "frame 7" -ex "p this" -ex "p this->apply_mutex_" -ex "p this->apply_latch_" -ex "p this->latch_" -ex "p this->log_append_latch_" -ex "info frame" \
    -ex "thread 6" -ex "frame 7" -ex "p this" -ex "p this->latch_" -ex "p this->state_machine_" -ex "info frame" \
    --args "$BIN" --gtest_brief=1 >"$log" 2>&1
  rc=$?
  rm -rf "$tmp"
  if grep -q "watchdog timeout" "$log"; then
    echo "CAPTURED run=$i rc=$rc log=$log"
    exit 0
  fi
  echo "run=$i ok"
done
echo "NOT_CAPTURED in $MAX runs"
exit 1
