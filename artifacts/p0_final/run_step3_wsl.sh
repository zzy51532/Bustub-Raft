#!/usr/bin/env bash
# P0 最终验证：第 3 组（WSL/Linux，全部门禁 + 恢复 e2e）。
#   1) verify_dir1.sh --static-only
#   2) verify_phase6.sh --static-only
#   3) verify_backup.sh ×3
#   4) verify_pitr.sh（真实 3 节点 SQL → 快照 → file:// 归档 → backup/PITR → 重启 Query）
#   5) recovery_e2e_test（带 BUSTUB_PITR_BIN，覆盖进程级 PITR 子用例）
# 只写 artifacts/p0_final/，不动源码 / CMake / build*。
set -u
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ART="$ROOT/artifacts/p0_final"
LOG="$ART/logs"
mkdir -p "$LOG"
cd "$ROOT" || exit 1

TSV="$LOG/step3_results.tsv"
printf 'item\trc\tduration_seconds\tlog\n' >"$TSV"

run_item() {
  local name="$1"; shift
  local log="$LOG/$name.log"
  local start end dur rc
  start=$(date +%s)
  "$@" >"$log" 2>&1
  rc=$?
  end=$(date +%s)
  dur=$((end - start))
  printf '%s\t%s\t%s\t%s\n' "$name" "$rc" "$dur" "${log#$ROOT/}" >>"$TSV"
  echo "[$name] rc=$rc dur=${dur}s"
  tail -2 "$log" | sed 's/^/    /'
}

# 0) 前置：确认没有残留进程占用端口
pkill -f 'bustub-replica' 2>/dev/null || true
pkill -f 'replicationd' 2>/dev/null || true
sleep 0.3

run_item verify_dir1_static bash scripts/linux/verify_dir1.sh --static-only
run_item verify_phase6_static bash scripts/linux/verify_phase6.sh --static-only

for i in 1 2 3; do
  run_item "verify_backup_run$i" env BUILD_DIR="$ROOT/build-linux" bash scripts/linux/verify_backup.sh
done

run_item verify_pitr env BUILD_DIR="$ROOT/build-linux" WORK_DIR="$ART/verify_pitr_work" bash scripts/linux/verify_pitr.sh

run_item recovery_e2e env BUSTUB_PITR_BIN="$ROOT/build-linux/bin/bustub-pitr" \
  ./build-linux/test/recovery_e2e_test --gtest_brief=1

echo "== step3 done: $(date -Is) =="
cat "$TSV"
