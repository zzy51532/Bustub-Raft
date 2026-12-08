#!/usr/bin/env bash
# P1-S4 可重放性证明：把 3 个改动文件还原成 before 后重跑 apply_s4_split.py，
# 校验产物与记录的 after sha256 逐字节一致（确定性机械搬移）。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S4_20261202"
EVID="$ROLL/_meta/evidence"
cd "$REPO" || exit 1

echo "== P1-S4 apply_s4_split.py 重放 =="
echo "-- 1) 记录当前 after sha256（应与 _meta/after_files.sha256 相同，忽略注释行）--"
grep -v '^#' "$ROLL/_meta/after_files.sha256" | sort > /tmp/s4_after_recorded.sha256
sha256sum src/replication/raft_node.cpp src/replication/raft_recovery.cpp src/replication/raft_apply.cpp \
  src/replication/raft_node_internal.h src/replication/CMakeLists.txt src/include/replication/raft_node.h \
  | sort > /tmp/s4_after_before_replay.sha256
diff -q /tmp/s4_after_recorded.sha256 /tmp/s4_after_before_replay.sha256 > /dev/null \
  || { echo "当前 after 与记录不一致，中止"; diff -u /tmp/s4_after_recorded.sha256 /tmp/s4_after_before_replay.sha256; exit 1; }

echo "-- 2) 还原 before（3 文件）+ 删除 3 个 S4 新文件 --"
cp -p "$ROLL/files/src/replication/raft_node.cpp" src/replication/raft_node.cpp
cp -p "$ROLL/files/src/replication/CMakeLists.txt" src/replication/CMakeLists.txt
cp -p "$ROLL/files/src/include/replication/raft_node.h" src/include/replication/raft_node.h
rm -f src/replication/raft_recovery.cpp src/replication/raft_apply.cpp src/replication/raft_node_internal.h

echo "-- 3) 重跑 apply_s4_split.py --"
python3 "$ROLL/_meta/apply_s4_split.py" > "$ROLL/_meta/apply_s4_split.log" 2>&1
rc=$?
echo "APPLY_REPLAY_RC=$rc"
tail -12 "$ROLL/_meta/apply_s4_split.log"
[ "$rc" -eq 0 ] || exit "$rc"

echo "-- 4) 重放产物 vs 记录的 after sha256 --"
cd "$REPO"
if sha256sum -c "$ROLL/_meta/after_files.sha256" > "$EVID/replay_after_check.log" 2>&1; then
  echo "REPLAY_IDENTICAL=YES"
  cat "$EVID/replay_after_check.log"
else
  echo "REPLAY_IDENTICAL=NO"
  cat "$EVID/replay_after_check.log"
  exit 1
fi
