#!/usr/bin/env bash
# P1-S4 等价性最终日志（两个路径同步：s4_equiv.log / s4_equiv_final.log）。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S4_20261202"
cd "$REPO" || exit 1
python3 "$ROLL/_meta/s4_equiv.py" > "$ROLL/_meta/evidence/s4_equiv.log" 2>&1
rc=$?
cp -p "$ROLL/_meta/evidence/s4_equiv.log" "$ROLL/_meta/evidence/s4_equiv_final.log"
echo "S4_EQUIV_RC=$rc"
grep -E "^== RESULT" "$ROLL/_meta/evidence/s4_equiv.log"
exit "$rc"
