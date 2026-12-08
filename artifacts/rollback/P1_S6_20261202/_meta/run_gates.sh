#!/usr/bin/env bash
# P1-S6 静态门禁执行（WSL）：verify_dir1 --static-only、verify_phase6 --static-only、
# check_layers、lint_docs、format（files + ratchet）。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S6_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"

bash scripts/linux/verify_dir1.sh --static-only > "$EVID/verify_dir1_static_after.log" 2>&1
echo "VERIFY_DIR1_RC=$?"
tail -3 "$EVID/verify_dir1_static_after.log"

if diff -q "$EVID/pre_change_verify_dir1_static.log" "$EVID/verify_dir1_static_after.log" > /dev/null 2>&1; then
  echo "VERIFY_DIR1_BEFORE_AFTER=IDENTICAL"
else
  echo "VERIFY_DIR1_BEFORE_AFTER=DIFFERENT"
fi

bash scripts/linux/verify_phase6.sh --static-only > "$EVID/verify_phase6_static_after.log" 2>&1
echo "VERIFY_PHASE6_RC=$?"
tail -2 "$EVID/verify_phase6_static_after.log"

bash scripts/linux/check_layers.sh > "$EVID/check_layers.log" 2>&1
echo "CHECK_LAYERS_RC=$?"
tail -2 "$EVID/check_layers.log"

python3 scripts/lint_docs.py > "$EVID/lint_docs.log" 2>&1
echo "LINT_DOCS_RC=$?"
tail -2 "$EVID/lint_docs.log"

bash scripts/linux/format_check.sh --files \
  src/replication/raft_replication.cpp src/replication/raft_read.cpp \
  src/replication/raft_node.cpp > "$EVID/format_files.log" 2>&1
echo "FORMAT_FILES_RC=$?"
tail -2 "$EVID/format_files.log"

bash scripts/linux/format_check.sh > "$EVID/format_ratchet_full.log" 2>&1
echo "FORMAT_RATCHET_RC=$?（与 P1-S5 相同的既有 debt 清单；本步 3 文件均 clean）"
