#!/usr/bin/env bash
# P1-S9（证据补拍）：CI 的 /tmp 逐 target 日志已被 WSL 清理；这里在 build-linux 上重跑 65 target
# 单测（不含 sanitizer），逐 target 日志落 evidence/unit_tests/ 并汇总用例数（与 CI unit tests 阶段同口径）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P1_S8S9_20261202/_meta/evidence/unit_tests"
mkdir -p "$EV"
TARGETS=$(sed -n '/^TARGETS=(/p' scripts/linux/ci.sh | sed 's/^TARGETS=(//; s/)$//')
SUMMARY="$EV/summary.tsv"
printf 'target\trc\tsec\tran\tpassed\tfailed\tskipped\n' >"$SUMMARY"
: >"$EV/failures.txt"
for t in $TARGETS; do
  exe="build-linux/test/$t"
  log="$EV/$t.log"
  start=$(date +%s)
  timeout 180 "$exe" --gtest_brief=1 >"$log" 2>&1 </dev/null
  rc=$?
  dur=$(( $(date +%s) - start ))
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1); ran=${ran:-0}
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); passed=${passed:-0}
  failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); failed=${failed:-0}
  skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); skipped=${skipped:-0}
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" >>"$SUMMARY"
  [ "$rc" -eq 0 ] || echo "[FAIL rc=$rc] $t" >>"$EV/failures.txt"
done
echo "== unit tests aggregate（65 target，build-linux）=="
awk -F'\t' 'NR>1 {n++; ran+=$4; passed+=$5; failed+=$6; skipped+=$7;
  if ($2!="0") bad++}
  END {printf "targets=%d ran=%d passed=%d failed=%d skipped=%d bad_rc=%d\n", n, ran, passed, failed, skipped, bad}' "$SUMMARY"
echo "failures: $(wc -l <"$EV/failures.txt") 行"
cat "$EV/failures.txt"
