#!/usr/bin/env bash
# P5-S1 恢复 dry-run：把 artifacts/rollback/p5_s1_20261127/files/ 恢复到独立临时树，
# 逐字节校验"恢复动作可 100% 复现当前工作区"，**不写工作区源码**。
#
# 用法：bash artifacts/ci/p5_s1_baseline/restore_dryrun.sh
# 输出：artifacts/rollback/p5_s1_20261127/DRYRUN.log（+ artifacts/ci/p5_s1_baseline/logs/restore_dryrun.log）
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
SNAP="$ROOT/artifacts/rollback/p5_s1_20261127"
CI_LOGS="$SCRIPT_DIR/logs"
LOG="$SNAP/DRYRUN.log"
mkdir -p "$CI_LOGS"
: >"$LOG"

SCRATCH="$(mktemp -d "${TMP:-/tmp}/p5_s1_dryrun.XXXXXX")"
RESTORE="$SCRATCH/restore-repo"
mkdir -p "$RESTORE"

say() { echo "$@" | tee -a "$LOG"; }

say "# P5-S1 恢复 dry-run（$(date '+%Y-%m-%d %H:%M:%S %z')）"
say "# 快照: $SNAP"
say "# 临时恢复树: $RESTORE（独立目录；不写工作区）"
say ""
say "## 1) 恢复动作：cp -a files/. <restore-tree>/"
if cp -a "$SNAP/files/." "$RESTORE/"; then
  say "   cp: OK"
else
  say "   cp: FAILED"; say "RESULT: FAIL"; rm -rf "$SCRATCH"; exit 1
fi
n_restored="$(find "$RESTORE" -type f | wc -l | tr -d ' ')"
say "   restored_files=$n_restored"
say ""

say "## 2) 对恢复树执行 sha256sum -c（把 SHA256SUMS 的 files/ 前缀去掉后校验）"
sed 's#^\([0-9a-f]\{64\}\)  files/#\1  #' "$SNAP/SHA256SUMS" >"$SCRATCH/SHA256SUMS.noprefix"
( cd "$RESTORE" && sha256sum -c "$SCRATCH/SHA256SUMS.noprefix" ) >"$SCRATCH/check.log" 2>&1
ok="$(grep -c ': OK$' "$SCRATCH/check.log" || true)"
bad="$(grep -c ': FAILED$' "$SCRATCH/check.log" || true)"
say "   sha256sum -c: OK=$ok FAILED=$bad"
grep ': FAILED$' "$SCRATCH/check.log" >>"$LOG" 2>/dev/null || true
if [ "$bad" != "0" ] || [ "$ok" != "$n_restored" ]; then say "RESULT: FAIL"; rm -rf "$SCRATCH"; exit 1; fi
say ""

say "## 3) 恢复树 vs 工作区逐文件 cmp（115/115；证明恢复后与冻结时点逐字节一致）"
say ""
drift=0
i=0
while IFS= read -r rel <&3; do
  i=$((i + 1))
  repo_rel="${rel#files/}"
  if ! cmp -s "$SNAP/$rel" "$ROOT/$repo_rel"; then
    say "   DRIFT $repo_rel"
    drift=$((drift + 1))
  fi
done 3<"$SNAP/logs/files.list"
say "   compared=$i drift=$drift"
say ""

say "## 4) 目录级 diff -r（恢复树 vs 工作区 9 个路径）"
diff_rc=0
for d in src/include/replication src/replication src/bustub_replica src/include/bustub_replica \
         tools/bustub-replica tools/replicationd test/recovery test/replica scripts/linux/ci.sh; do
  if diff -r "$RESTORE/$d" "$ROOT/$d" >/dev/null 2>&1; then
    say "   identical: $d"
  else
    say "   DIFF:      $d"
    diff_rc=1
  fi
done
say ""

say "## 5) 回滚命令演练（复制 8 个 P0 文件到恢复树副本，校验后丢弃）"
ROLLBACK="$SCRATCH/rollback-test"
mkdir -p "$ROLLBACK"
cp -a "$RESTORE/." "$ROLLBACK/"
cp -a "$SNAP/files/src/include/replication/raft_node.h"      "$ROLLBACK/src/include/replication/raft_node.h"
cp -a "$SNAP/files/src/replication/raft_node.cpp"            "$ROLLBACK/src/replication/raft_node.cpp"
cp -a "$SNAP/files/src/include/replication/tcp_transport.h"  "$ROLLBACK/src/include/replication/tcp_transport.h"
cp -a "$SNAP/files/src/replication/tcp_transport.cpp"        "$ROLLBACK/src/replication/tcp_transport.cpp"
cp -a "$SNAP/files/src/include/replication/snapshot_service.h" "$ROLLBACK/src/include/replication/snapshot_service.h"
cp -a "$SNAP/files/src/replication/snapshot_service.cpp"     "$ROLLBACK/src/replication/snapshot_service.cpp"
cp -a "$SNAP/files/test/replica/raft_p0_regression_test.cpp" "$ROLLBACK/test/replica/raft_p0_regression_test.cpp"
cp -a "$SNAP/files/test/recovery/multi_node_test.cpp"        "$ROLLBACK/test/recovery/multi_node_test.cpp"
badroll=0
for f in src/include/replication/raft_node.h src/replication/raft_node.cpp \
         src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
         src/include/replication/snapshot_service.h src/replication/snapshot_service.cpp \
         test/replica/raft_p0_regression_test.cpp test/recovery/multi_node_test.cpp; do
  cmp -s "$SNAP/files/$f" "$ROLLBACK/$f" || badroll=$((badroll + 1))
done
say "   rollback-replay mismatches=$badroll（应 0）"
say ""

rm -rf "$SCRATCH"
if [ "$drift" = "0" ] && [ "$diff_rc" = "0" ] && [ "$badroll" = "0" ] && [ "$ok" = "$n_restored" ]; then
  say "RESULT: PASS（恢复 $ok/$n_restored 文件 OK；与工作区 drift=0；回滚演练 0 mismatch；临时树已清理）"
  cp "$LOG" "$CI_LOGS/restore_dryrun.log"
  exit 0
else
  say "RESULT: FAIL（ok=$ok n=$n_restored drift=$drift diff_rc=$diff_rc badroll=$badroll）"
  cp "$LOG" "$CI_LOGS/restore_dryrun.log"
  exit 1
fi
