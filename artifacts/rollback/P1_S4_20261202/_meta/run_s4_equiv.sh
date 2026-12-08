#!/usr/bin/env bash
# P1-S4 等价性校验 runner：运行 s4_equiv.py 并保存原始日志。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S4_20261202"
cd "$REPO" || exit 1
python3 "$ROLL/_meta/s4_equiv.py" > "$ROLL/_meta/evidence/s4_equiv.log" 2>&1
rc=$?
echo "S4_EQUIV_RC=$rc"
grep -E "^(FAIL|== RESULT|      )" "$ROLL/_meta/evidence/s4_equiv.log" | tail -20
exit "$rc"
