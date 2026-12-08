#!/usr/bin/env bash
# P1-S7 证据采集（WSL）：重建 3 个可执行 target + 8 个测试 target，逐个跑测试并落日志。
# 由主控在 /mnt/c/.../bustub-master 下以 bash 执行；输出目录 artifacts/rollback/P1_S7_20261202/_meta/evidence/。
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 1
EVD=artifacts/rollback/P1_S7_20261202/_meta/evidence
mkdir -p "$EVD"
touch src/replication/raft_node.cpp src/replication/raft_snapshot.cpp

echo "===== build binaries（touch 两个源码以证明实际重编） ====="
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica > "$EVD/build_linux.log" 2>&1
rc=$?
echo "BUILD_LINUX_RC=$rc" >> "$EVD/build_linux.log"
echo "build binaries RC=$rc"

echo "===== build tests ====="
cmake --build build-linux -j16 --target snapshot_test snapshot_state_test chunked_snapshot_test \
  snapshot_atomicity_test install_atomicity_test recovery_determinism_test compaction_test crash_points_test \
  > "$EVD/build_linux_tests.log" 2>&1
rc=$?
echo "BUILD_LINUX_TESTS_RC=$rc" >> "$EVD/build_linux_tests.log"
echo "build tests RC=$rc"

summary="$EVD/run_tests_summary.txt"
: > "$summary"
run_one() {
  local t="$1"; local suffix="$2"; shift 2
  local log="$EVD/run_${t}${suffix}_linux.log"
  ./build-linux/test/"$t" "$@" > "$log" 2>&1
  local rc=$?
  echo "RC=$rc" >> "$log"
  local passed skipped failed
  passed=$(grep -oE '\[  PASSED  \] [0-9]+ test' "$log" | tail -1 | grep -oE '[0-9]+')
  skipped=$(grep -oE '\[  SKIPPED \] [0-9]+ test' "$log" | tail -1 | grep -oE '[0-9]+')
  failed=$(grep -oE '\[  FAILED  \] [0-9]+ test' "$log" | tail -1 | grep -oE '[0-9]+')
  printf '%-34s RC=%s  PASS=%-3s SKIP=%-3s FAIL=%s\n' "$t$suffix" "$rc" "${passed:-0}" "${skipped:-0}" "${failed:-0}" >> "$summary"
  echo "run $t$suffix RC=$rc PASS=${passed:-0} SKIP=${skipped:-0} FAIL=${failed:-0}"
}

for t in snapshot_test snapshot_state_test chunked_snapshot_test snapshot_atomicity_test \
         install_atomicity_test recovery_determinism_test compaction_test; do
  run_one "$t" ""
done
run_one crash_points_test "_I_filter" --gtest_filter=CrashPointsTest.I*
run_one crash_points_test "" --gtest_brief=1
echo "ALL_DONE"
