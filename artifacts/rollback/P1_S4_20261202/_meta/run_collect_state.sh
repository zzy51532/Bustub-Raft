#!/usr/bin/env bash
# P1-S4 证据汇总 runner：collect_state.py + 环境信息。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S4_20261202"
cd "$REPO" || exit 1
python3 "$ROLL/_meta/collect_state.py" > "$ROLL/_meta/evidence/collect_state.log" 2>&1
echo "COLLECT_STATE_RC=$?"
tail -12 "$ROLL/_meta/evidence/collect_state.log"

{
  echo "== P1-S4 环境 =="
  echo "date: $(date '+%Y-%m-%d %H:%M:%S %Z (%z)')"
  echo "uname: $(uname -a)"
  echo "nproc: $(nproc)"
  echo "g++: $(g++ --version | head -1)"
  echo "cmake: $(cmake --version | head -1)"
  echo "ninja: $(ninja --version 2>/dev/null || echo n/a)"
  echo "python3: $(python3 --version)"
  echo "clang-format: $(/home/administrator/.local/opt/clang-format-19.1.5/bin/clang-format --version 2>/dev/null || echo n/a)"
  echo "build-linux: $(grep -m1 CMAKE_BUILD_TYPE build-linux/CMakeCache.txt)"
  echo "windows build: $(grep -m1 CMAKE_CXX_COMPILER build/CMakeCache.txt)"
} > "$ROLL/_meta/evidence/env.txt"
cat "$ROLL/_meta/evidence/env.txt"
