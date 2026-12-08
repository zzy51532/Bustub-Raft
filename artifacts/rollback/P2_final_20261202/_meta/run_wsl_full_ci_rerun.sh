#!/usr/bin/env bash
# P2 最终验证：ci.sh 全量「清缓存复跑」（第一次全量因 build-cov 遗留 legacy 孤儿 .gcda 在
# coverage 阶段红；已清 17 个孤儿 .gcda，本次复跑取干净终态证据）。
# 证据：artifacts/rollback/P2_final_20261202/_meta/evidence/linux_ci_full_rerun.log / wsl_ci_logs_rerun/
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
EV="$ROOT/artifacts/rollback/P2_final_20261202/_meta/evidence"
LOGS="$EV/wsl_ci_logs_rerun"
mkdir -p "$LOGS"
cd "$ROOT" || exit 2

echo "=== ci.sh rerun start $(date -Is) ==="
START=$(date +%s)
bash scripts/linux/ci.sh >"$EV/linux_ci_full_rerun.log" 2>&1
RC=$?
END=$(date +%s)
{
  echo "command=bash scripts/linux/ci.sh (clean coverage cache rerun)"
  echo "CI_RC=$RC"
  echo "start=$(date -Is -d "@$START")"
  echo "end=$(date -Is -d "@$END")"
  echo "duration_s=$((END - START))"
} >"$EV/linux_ci_full_rerun.rc.txt"
cp -f /tmp/ci_*.log "$LOGS"/ 2>/dev/null || true
cp -f /tmp/ci_cov*.info "$LOGS"/ 2>/dev/null || true
echo "=== ci.sh rerun done rc=$RC duration=$((END - START))s ==="
