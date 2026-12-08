#!/usr/bin/env bash
# P0-6 证据运行器：backup 10 次 + PITR 15 + PITR CLI 7 + recovery_e2e。
# 前置：build-linux 已用当前树构建。不构建、不并发 ninja。
#
# 用法（WSL Linux，仓库根目录）：
#   bash artifacts/p0_6/run_p0_6_tests.sh
#
# 退出码：0 = 全部 PASS；1 = 有失败。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="${P0_6_OUT:-$ROOT/artifacts/p0_6/logs}"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
mkdir -p "$OUT"
cd "$ROOT" || exit 1

FAILED=0
SUMMARY="$OUT/summary.txt"
: >"$SUMMARY"
note() { printf '%s\n' "$*" | tee -a "$SUMMARY"; }

# ---- 1) verify_backup.sh x10 -------------------------------------------------
BACKUP_PASS=0
BACKUP_FAIL=0
BACKUP_TOTAL_MS=0
for i in $(seq 1 10); do
  log="$OUT/verify_backup_$(printf '%02d' "$i").log"
  started=$(date +%s%3N)
  if bash scripts/linux/verify_backup.sh >"$log" 2>&1 && grep -q "ALL PASS" "$log"; then
    BACKUP_PASS=$((BACKUP_PASS + 1))
    note "[backup] run $i/10 PASS ($(($(date +%s%3N) - started)) ms)"
  else
    BACKUP_FAIL=$((BACKUP_FAIL + 1))
    FAILED=1
    note "[backup] run $i/10 FAIL（日志 $log）"
  fi
  BACKUP_TOTAL_MS=$((BACKUP_TOTAL_MS + $(($(date +%s%3N) - started))))
done
note "[backup] RESULT: $BACKUP_PASS/10 PASS, $BACKUP_FAIL/10 FAIL, total=${BACKUP_TOTAL_MS}ms"

# ---- 2) pitr_test.py（期望 15/15）--------------------------------------------
if python3 scripts/linux/pitr_test.py --build-dir "$BUILD_DIR" >"$OUT/pitr_test.log" 2>&1 &&
  grep -q "PITR TEST PASSED: 15/15" "$OUT/pitr_test.log"; then
  note "[pitr_test] PASS 15/15"
else
  FAILED=1
  note "[pitr_test] FAIL（日志 $OUT/pitr_test.log）"
fi

# ---- 3) pitr_cli_e2e.py（期望 7/7）-------------------------------------------
if python3 scripts/linux/pitr_cli_e2e.py --build-dir "$BUILD_DIR" >"$OUT/pitr_cli_e2e.log" 2>&1 &&
  grep -q "PITR CLI E2E PASSED: 7/7" "$OUT/pitr_cli_e2e.log"; then
  note "[pitr_cli_e2e] PASS 7/7"
else
  FAILED=1
  note "[pitr_cli_e2e] FAIL（日志 $OUT/pitr_cli_e2e.log）"
fi

# ---- 4) recovery_e2e_test（WAL/快照/term/真崩/PITR 子用例）-------------------
export BUSTUB_PITR_BIN="${BUSTUB_PITR_BIN:-$BUILD_DIR/bin/bustub-pitr}"
if "$BUILD_DIR/test/recovery_e2e_test" --gtest_brief=1 >"$OUT/recovery_e2e.log" 2>&1; then
  note "[recovery_e2e] PASS ($(grep -oE '[0-9]+ tests? from' "$OUT/recovery_e2e.log" | head -1))"
else
  FAILED=1
  note "[recovery_e2e] FAIL（日志 $OUT/recovery_e2e.log）"
fi

note ""
note "P0-6 TEST RESULT: $([[ "$FAILED" -eq 0 ]] && echo PASS || echo FAIL)"
exit "$FAILED"
