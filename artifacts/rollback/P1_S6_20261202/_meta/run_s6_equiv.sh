#!/usr/bin/env bash
# P1-S6 等价性校验 runner：运行 s6_equiv.py 并保存原始日志。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S6_20261202"
cd "$REPO" || exit 1
python3 "$ROLL/_meta/s6_equiv.py" > "$ROLL/_meta/evidence/s6_equiv.log" 2>&1
rc=$?
echo "S6_EQUIV_RC=$rc"
tail -3 "$ROLL/_meta/evidence/s6_equiv.log"
exit "$rc"
