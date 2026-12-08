#!/usr/bin/env bash
# S7: full Linux CI (14 phases, 46 targets). Runs inside WSL from /mnt/c workspace.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p5_s7
cd "$ROOT" || exit 1
mkdir -p "$OUT/wsl_tmp_logs"

# ensure the two production tools are current before CI drills use them
cmake --build build-linux -j"$(nproc)" --target bustub-replica replicationd >"$OUT/tools_build.log" 2>&1
echo "tools_build_rc=$?" | tee "$OUT/tools_build.log.append" >/dev/null

start=$(date +%s)
bash scripts/linux/ci.sh >"$OUT/linux_full_ci.log" 2>&1
rc=$?
end=$(date +%s)
{
  echo
  echo "=============================================="
  echo "CI_EXIT_CODE=$rc"
  echo "CI_ELAPSED_SECONDS=$((end - start))"
  echo "CI_START=$(date -d "@$start" '+%F %T %Z')"
  echo "CI_END=$(date -d "@$end" '+%F %T %Z')"
} >>"$OUT/linux_full_ci.log"

cp -a /tmp/ci_*.log "$OUT/wsl_tmp_logs/" 2>/dev/null
exit "$rc"
