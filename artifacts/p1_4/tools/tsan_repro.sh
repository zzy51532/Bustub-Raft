#!/usr/bin/env bash
# 用 build-tsan 已有的 TSan 构建复跑 replica_no_setter_after_start_test：
# TSan 的死锁检测器会对"锁序反转"直接打印两侧调用栈（不依赖真的挂住）。
# 注意：只读使用 build-tsan（P0 阶段的既有产物），不在此任务里重建 sanitizer 树。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
MAX=${1:-20}
OUT=${2:?outdir}
mkdir -p "$OUT"
BIN=./build-tsan/test/replica_no_setter_after_start_test
[ -x "$BIN" ] || {
  echo "missing $BIN（跳过 TSan 复现）"
  exit 0
}
for i in $(seq 1 "$MAX"); do
  tmp=$(mktemp -d "/tmp/p1_tsan.XXXXXX")
  log="$OUT/tsan.$i.log"
  start=$(date +%s)
  TMPDIR="$tmp" TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1 history_size=7" \
    timeout 180 "$BIN" --gtest_brief=1 >"$log" 2>&1
  rc=$?
  dur=$(($(date +%s) - start))
  rm -rf "$tmp"
  if grep -q "lock-order-inversion" "$log"; then
    echo "TSAN_LOCK_ORDER run=$i rc=$rc seconds=$dur log=$log"
    exit 0
  fi
  if grep -q "watchdog timeout" "$log"; then
    echo "TSAN_HANG run=$i rc=$rc seconds=$dur log=$log"
    exit 0
  fi
  if [ "$rc" -ne 0 ]; then
    echo "run=$i rc=$rc seconds=$dur (no lock-order report)"
  else
    echo "run=$i ok seconds=$dur"
  fi
done
echo "NO_TSAN_REPORT in $MAX runs"
exit 1
