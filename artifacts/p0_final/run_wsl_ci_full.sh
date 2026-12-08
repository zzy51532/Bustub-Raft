#!/usr/bin/env bash
# P0 最终验证：WSL 串行跑 scripts/linux/ci.sh 全量（19 阶段 / 64 target）。
# 只写 artifacts/p0_final/，不动源码 / CMake / build*。
set -u
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ART="$ROOT/artifacts/p0_final"
LOG="$ART/logs"
mkdir -p "$LOG/tmp_ci"
cd "$ROOT" || exit 1

{
  echo "== start: $(date -Is)"
  echo "== host: $(uname -a)"
  echo "== nproc: $(nproc)"
  echo "== gcc: $(gcc --version | head -1)"
  echo "== cmake: $(cmake --version | head -1)"
  echo "== ninja: $(ninja --version)"
  echo "== lcov: $(lcov --version 2>&1 | head -1)"
  echo "== valgrind: $(valgrind --version 2>&1 | head -1)"
  echo "== python3: $(python3 --version 2>&1)"
  echo "== cwd: $ROOT"
} >"$LOG/wsl_env.txt" 2>&1

rm -f /tmp/ci_*.log /tmp/ci_cov*.info /tmp/ci_valgrind.log
start=$(date +%s)
bash scripts/linux/ci.sh >"$LOG/wsl_ci_full.log" 2>&1
rc=$?
end=$(date +%s)
dur=$((end - start))
{
  printf 'exit_code=%s\n' "$rc"
  printf 'duration_seconds=%s\n' "$dur"
  printf 'start=%s\n' "$(date -d "@$start" -Is)"
  printf 'end=%s\n' "$(date -d "@$end" -Is)"
} >"$LOG/wsl_ci_full.rc.txt"

cp -f /tmp/ci_*.log "$LOG/tmp_ci/" 2>/dev/null
cp -f /tmp/ci_cov*.info "$LOG/tmp_ci/" 2>/dev/null
cp -f /tmp/ci_valgrind.log "$LOG/tmp_ci/" 2>/dev/null
echo "WSL_CI_RC=$rc DURATION=${dur}s"
exit "$rc"
