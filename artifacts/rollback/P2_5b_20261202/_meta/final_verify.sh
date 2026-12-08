#!/usr/bin/env bash
# P2-5b 终验：ci.sh --quick + 3 个可执行目标构建 + CLI 冒烟 + 单测日志归档。
# 仅在 lead 确认归档修复/构建空闲后执行。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P2_5b_20261202/_meta/evidence"
mkdir -p "$EV/ci_quick_unit_tests"

echo "== 0) 构建空闲检查 =="
busy=$(ps -eo args | grep -E 'ninja|cc1plus|ld\.bfd' | grep -v grep | wc -l)
echo "busy_build_procs=$busy"
if [ "$busy" -ne 0 ]; then
  echo "[final_verify] 有其它 build 在跑，中止（避免并发损坏）" >&2
  exit 3
fi

echo
echo "== 1) ci.sh --quick =="
{
  echo "=== P2-5b ci.sh --quick (final) ==="
  echo "start: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "ci.sh sha256: $(sha256sum scripts/linux/ci.sh | awk '{print $1}')"
} > "$EV/ci_quick_meta_final.txt"
set +e
bash scripts/linux/ci.sh --quick 2>&1 | tee "$EV/ci_quick_final.log"
CI_RC=${PIPESTATUS[0]}
set -e
{
  echo
  echo "end: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "CI_RC=$CI_RC"
} | tee -a "$EV/ci_quick_final.log"

# 汇总 quick 阶段表
sed -n '/===== CI summary =====/,/RESULT:/p' "$EV/ci_quick_final.log" > "$EV/ci_quick_summary.txt"
# 单测 target 日志归档与统计
rm -f /tmp/ci_base_*.log__none
files=(/tmp/ci_base_*.log)
if [ -e "${files[0]}" ]; then
  cp -p /tmp/ci_base_*.log "$EV/ci_quick_unit_tests/" 2>/dev/null || true
fi
{
  echo "unit_test_logs=$(ls "$EV/ci_quick_unit_tests"/ci_base_*.log 2>/dev/null | wc -l)"
  echo "failed_logs=$(grep -l 'FAILED' "$EV"/ci_quick_unit_tests/ci_base_*.log 2>/dev/null | wc -l)"
  echo "targets_in_ci_sh=$(grep -cE '^TARGETS=\(' scripts/linux/ci.sh)"
  grep -oE '^TARGETS=\(.*\)$' scripts/linux/ci.sh | tr ' ' '\n' | grep -cE '_test$'
} > "$EV/ci_quick_unit_tests_summary.txt"

echo
echo "== 2) 构建 replicationd / raftctl / bustub-replica =="
set +e
cmake --build build-linux -j"$(nproc)" --target replicationd raftctl bustub-replica > "$EV/build_three_targets.log" 2>&1
build_rc=$?
set -e
echo "build_rc=$build_rc" | tee -a "$EV/build_three_targets.log"
tail -5 "$EV/build_three_targets.log"

echo
echo "== 3) CLI 冒烟（无 server 行为依赖） =="
set +e
{
  echo "--- replicationd --help ---"
  ./build-linux/bin/replicationd --help 2>&1 | head -8
  echo "rc=$?"
  echo "--- bustub-replica --help ---"
  ./build-linux/bin/bustub-replica --help 2>&1 | head -8
  echo "rc=$?"
  echo "--- raftctl (no args -> usage) ---"
  ./build-linux/bin/raftctl 2>&1 | head -6
  echo "rc=$?"
  echo "--- binaries ---"
  ls -l build-linux/bin/replicationd build-linux/bin/raftctl build-linux/bin/bustub-replica
} > "$EV/cli_smoke.log" 2>&1
cat "$EV/cli_smoke.log"
set -e

echo
echo "== 4) format 阶段复核 =="
grep -E "format check" "$EV/ci_quick_summary.txt" || true

echo
echo "[final_verify] CI_RC=$CI_RC build_rc=$build_rc"
# 只要 quick 非 0 或构建失败即失败
if [ "$CI_RC" -ne 0 ] || [ "$build_rc" -ne 0 ]; then
  exit 1
fi
exit 0
