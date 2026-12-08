#!/usr/bin/env bash
# 复现 replica_no_setter_after_start_test 的 watchdog hang，并在 abort 时抓全线程栈。
# 用 gdb --args 启动（gdb 是父进程，规避 yama ptrace_scope=1），watchdog abort 后
# gdb 在 SIGABRT 停住 → thread apply all bt 记录所有线程。
# 用法：capture_hang.sh <max_runs> <outdir>
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
MAX=${1:-120}
OUT=${2:?outdir}
mkdir -p "$OUT"
BIN=./build-linux/test/replica_no_setter_after_start_test
for i in $(seq 1 "$MAX"); do
  tmp=$(mktemp -d "/tmp/p1_hang.XXXXXX")
  log="$OUT/hang.$i.log"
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
    exit 0
  fi
  if [ "$rc" -ne 0 ]; then
    echo "nonzero-exit run=$i rc=$rc log=$log (no watchdog string)"
  fi
  echo "run=$i ok"
done
echo "NOT_CAPTURED in $MAX runs"
exit 1
