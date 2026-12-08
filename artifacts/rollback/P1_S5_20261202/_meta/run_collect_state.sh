#!/usr/bin/env bash
# P1-S5 证据汇总 runner：生成 state_before/state_after/token_accounting/moved_functions。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S5_20261202"
cd "$REPO" || exit 1
python3 "$ROLL/_meta/collect_state.py" > "$ROLL/_meta/evidence/collect_state.log" 2>&1
echo "COLLECT_STATE_RC=$?"
tail -8 "$ROLL/_meta/evidence/collect_state.log"
