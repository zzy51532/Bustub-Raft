#!/usr/bin/env bash
# T02 full CI runner (detached inside WSL). Does not modify repo sources/scripts.
set -uo pipefail

ROOT=/home/administrator/bustub
cd "$ROOT" || exit 3

LOG=/tmp/t02_ci_full.log
EXITF=/tmp/t02_ci_full.exit
rm -f "$LOG" "$EXITF"

{
  echo "===== T02 FULL CI ====="
  echo "START: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "HOST:  $(uname -a)"
  echo "PWD:   $(pwd)"
  echo "GCC:   $(g++ --version | head -1)"
  echo "CMAKE: $(cmake --version | head -1)"
  echo "NINJA: $(ninja --version)"
  echo "NPROC: $(nproc)"
  echo "======================="
} > "$LOG"

timeout --signal=TERM --kill-after=120 14400 bash scripts/linux/ci.sh >> "$LOG" 2>&1
rc=$?
{
  echo "===== T02 FULL CI END ====="
  echo "END: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "RC: $rc"
} >> "$LOG"
echo "$rc" > "$EXITF"
