#!/usr/bin/env bash
# P1-S5 重放脚本：从 before 备份重放机械拆分（apply_s5_split.py 幂等前置条件：
# 工作区 == before 基线）。仅用于复核，不是 CI 路径。
#
# 用法（先回滚到 before，再重放）：
#   bash artifacts/rollback/P1_S5_20261202/_meta/rollback.sh --yes   # 回滚到 P1-S4 结束态
#   bash artifacts/rollback/P1_S5_20261202/_meta/replay_split.sh     # 重放 S5 拆分
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S5_20261202"
cd "$REPO" || exit 1
python3 "$ROLL/_meta/apply_s5_split.py" > "$ROLL/_meta/apply_s5_split.log" 2>&1
rc=$?
echo "APPLY_SPLIT_RC=$rc"
tail -8 "$ROLL/_meta/apply_s5_split.log"
exit "$rc"
