#!/usr/bin/env bash
# T16 / S6：在 WSL 下运行 scripts/linux/ci.sh（quick 或 full），日志落 artifacts/ci/t16_s6/logs。
# 运行结束后把 ci.sh 写在 /tmp 的 stage 日志也归档到 artifacts（WSL /tmp 是 tmpfs，重启即丢）。
# 用法：run_ci.sh quick|full
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t16_s6"
phase="${1:-quick}"
log="$OUT/logs/ci_${phase}.log"
mkdir -p "$OUT/logs"
cd "$ROOT" || exit 1

{
  echo "started_at=$(date -Ins)"
  echo "loadavg_before=$(cat /proc/loadavg)"
  echo "uptime=$(uptime -p)"
} >"$OUT/logs/ci_${phase}.env.txt"

start=$(date +%s)
if [ "$phase" = "quick" ]; then
  bash scripts/linux/ci.sh --quick >"$log" 2>&1
else
  bash scripts/linux/ci.sh >"$log" 2>&1
fi
rc=$?
dur=$(( $(date +%s) - start ))

# 归档 /tmp 下的 stage 日志（失败排查必需；WSL /tmp 可能被重启清空）
archive="$OUT/logs/tmp_${phase}"
mkdir -p "$archive"
cp -f /tmp/ci_*.log "$archive"/ 2>/dev/null || true
cp -f /tmp/ci_cov_repl.info "$archive"/ 2>/dev/null || true

{
  echo "phase=$phase"
  echo "exit=$rc"
  echo "duration=${dur}s"
  echo "finished_at=$(date -Ins)"
  echo "loadavg_after=$(cat /proc/loadavg)"
  echo "archived_tmp_logs=$(ls "$archive" 2>/dev/null | wc -l)"
} >"$OUT/logs/ci_${phase}.status.txt"
echo "===== ci.sh $phase EXIT=$rc duration=${dur}s ====="
tail -40 "$log"
exit "$rc"
