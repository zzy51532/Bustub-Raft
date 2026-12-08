#!/usr/bin/env bash
# P1-4 验收：单 build-linux、无并行构建，前台跑 scripts/linux/ci.sh --quick 并留证据。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
OUT=artifacts/p1_4
mkdir -p "$OUT"
{
  echo "start=$(date -Is)"
  echo "load=$(cut -d' ' -f1-3 /proc/loadavg)"
  echo "nproc=$(nproc)"
  git_commit="(no git repo)"
  echo "git=$git_commit"
} >"$OUT/ci_quick.meta.txt" 2>&1
start=$(date +%s)
bash scripts/linux/ci.sh --quick >"$OUT/ci_quick.log" 2>&1
rc=$?
end=$(date +%s)
{
  echo "exit_code=$rc"
  echo "duration_seconds=$((end - start))"
  echo "end=$(date -Is)"
  echo "load_after=$(cut -d' ' -f1-3 /proc/loadavg)"
} | tee "$OUT/ci_quick.rc.txt"
exit "$rc"
