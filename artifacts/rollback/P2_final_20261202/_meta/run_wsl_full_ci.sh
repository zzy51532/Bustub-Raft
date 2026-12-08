#!/usr/bin/env bash
# P2 最终验证：WSL 串行跑 `ci.sh` 全量（默认 OFF，含 sanitizer/coverage/legacy job），
# 随后单独跑 `ci_legacy.sh`（ON，8 target / 35 例）。证据落 Windows 侧 artifacts。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ART="$ROOT/artifacts/rollback/P2_final_20261202"
EV="$ART/_meta/evidence"
LOGS="$EV/wsl_ci_logs"
mkdir -p "$EV" "$LOGS"
cd "$ROOT" || exit 2

{
  echo "time=$(date -Is)"
  echo "pwd=$(pwd)"
  uname -a
  echo "nproc=$(nproc)"
  free -g | head -2
  echo "cmake=$(cmake --version | head -1)"
  echo "ninja=$(ninja --version)"
  echo "gcc=$(gcc --version | head -1)"
  echo "g++=$(g++ --version | head -1)"
  echo "python3=$(python3 --version 2>&1)"
  echo "lcov=$(lcov --version 2>&1 | head -1)"
  echo "valgrind=$(valgrind --version 2>&1)"
  if command -v "$HOME/.local/opt/clang-format-19.1.5/bin/clang-format" >/dev/null 2>&1; then
    echo "clang-format=$("$HOME/.local/opt/clang-format-19.1.5/bin/clang-format" --version)"
  fi
  echo "repo_df=$(df -h "$ROOT" | tail -1)"
  echo "git_describe=no .git (非 git 仓库，回滚靠 artifacts/rollback 快照)"
} >"$EV/wsl_env.txt" 2>&1

echo "=== [1/2] ci.sh 全量 start $(date -Is) ==="
CI_START=$(date +%s)
bash scripts/linux/ci.sh >"$EV/linux_ci_full.log" 2>&1
CI_RC=$?
CI_END=$(date +%s)
{
  echo "command=bash scripts/linux/ci.sh"
  echo "CI_RC=$CI_RC"
  echo "start=$(date -Is -d "@$CI_START")"
  echo "end=$(date -Is -d "@$CI_END")"
  echo "duration_s=$((CI_END - CI_START))"
} >"$EV/linux_ci_full.rc.txt"
echo "=== [1/2] ci.sh done rc=$CI_RC duration=$((CI_END - CI_START))s ==="

# 把 ci.sh 写到 /tmp 的逐 target/阶段日志与覆盖率数据落到 Windows 侧（WSL 重启会清 /tmp）。
cp -f /tmp/ci_*.log "$LOGS"/ 2>/dev/null || true
cp -f /tmp/ci_cov*.info "$LOGS"/ 2>/dev/null || true
cp -f /tmp/ci_cov*summary* "$LOGS"/ 2>/dev/null || true
ls "$LOGS" | wc -l >"$EV/wsl_ci_logs_count.txt"

echo "=== [2/2] ci_legacy.sh standalone start $(date -Is) ==="
LG_START=$(date +%s)
bash scripts/linux/ci_legacy.sh >"$EV/linux_ci_legacy.log" 2>&1
LG_RC=$?
LG_END=$(date +%s)
{
  echo "command=bash scripts/linux/ci_legacy.sh"
  echo "LEGACY_RC=$LG_RC"
  echo "start=$(date -Is -d "@$LG_START")"
  echo "end=$(date -Is -d "@$LG_END")"
  echo "duration_s=$((LG_END - LG_START))"
} >"$EV/linux_ci_legacy.rc.txt"
echo "=== [2/2] ci_legacy done rc=$LG_RC duration=$((LG_END - LG_START))s ==="

echo "ALL_DONE ci_rc=$CI_RC legacy_rc=$LG_RC"
