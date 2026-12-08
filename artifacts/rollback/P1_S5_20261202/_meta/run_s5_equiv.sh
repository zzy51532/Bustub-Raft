#!/usr/bin/env bash
# P1-S5 等价性校验 runner：运行 s5_equiv.py 并保存原始日志。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S5_20261202"
cd "$REPO" || exit 1
python3 "$ROLL/_meta/s5_equiv.py" > "$ROLL/_meta/evidence/s5_equiv.log" 2>&1
rc=$?
echo "S5_EQUIV_RC=$rc"
tail -3 "$ROLL/_meta/evidence/s5_equiv.log"
exit "$rc"
