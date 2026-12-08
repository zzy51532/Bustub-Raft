#!/usr/bin/env bash
# P6 S7: full Linux CI (16 phases, 50 targets). Runs inside WSL from the /mnt/c workspace.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p6_s7
cd "$ROOT" || exit 1
mkdir -p "$OUT/wsl_tmp_logs"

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

# preserve every per-target log and CI stage log from /tmp
cp -a /tmp/ci_*.log "$OUT/wsl_tmp_logs/" 2>/dev/null
cp -a /tmp/ci_valgrind.log "$OUT/wsl_tmp_logs/" 2>/dev/null

# preserve coverage raw data (ci.sh writes these to /tmp)
cp -a /tmp/ci_cov.info "$OUT/coverage_full.info" 2>/dev/null
cp -a /tmp/ci_cov_repl.info "$OUT/coverage_replication.info" 2>/dev/null
if [ -f /tmp/ci_cov_repl.info ]; then
  lcov --summary /tmp/ci_cov_repl.info --rc branch_coverage=1 \
    --ignore-errors "inconsistent,corrupt,missing,unused,source,mismatch,negative,gcov,format,deprecated" \
    >"$OUT/coverage_summary.txt" 2>&1 || true
fi

exit "$rc"
