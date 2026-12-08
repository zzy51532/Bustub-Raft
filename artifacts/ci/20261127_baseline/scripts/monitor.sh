#!/usr/bin/env bash
# T02 monitor: block up to N seconds until full CI finishes, then print status.
set -uo pipefail
SECS="${1:-300}"
LOG=/tmp/t02_ci_full.log
EXITF=/tmp/t02_ci_full.exit
tries=$(( SECS / 10 ))
for ((i = 0; i < tries; i++)); do
  if [ -f "$EXITF" ]; then
    break
  fi
  sleep 10
done

echo "===== MONITOR $(date '+%Y-%m-%d %H:%M:%S') ====="
if [ -f "$EXITF" ]; then
  echo "CI_EXIT_CODE=$(cat "$EXITF")"
  echo "CI_FINISHED=yes"
else
  echo "CI_FINISHED=no"
fi
echo "--- stages (== xxx ==) ---"
grep -E '^== ' "$LOG" | tail -20
echo "--- summary/blob tail ---"
tail -40 "$LOG"
echo "--- live procs ---"
ps -eo pid,etimes,cmd | grep -E 'scripts/linux/ci.sh|cmake --build|ninja|build-(asan|tsan|ubsan|cov)' | grep -v grep | head -8
