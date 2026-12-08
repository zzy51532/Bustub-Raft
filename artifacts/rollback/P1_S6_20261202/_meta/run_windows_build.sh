#!/usr/bin/env bash
# P1-S6 Windows（MinGW）构建证据：bustub_replication OBJECT 目标。
# 先删受影响 .obj 强制重编，确保日志含 raft_node.cpp / raft_replication.cpp / raft_read.cpp 实际编译行。
set -uo pipefail
REPO="/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S6_20261202/_meta/evidence"
CMAKE="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
cd "$REPO" || exit 1
mkdir -p "$EVID"
rm -f build/src/replication/CMakeFiles/bustub_replication.dir/raft_node.cpp.obj \
      build/src/replication/CMakeFiles/bustub_replication.dir/raft_replication.cpp.obj \
      build/src/replication/CMakeFiles/bustub_replication.dir/raft_read.cpp.obj \
      build/src/replication/CMakeFiles/bustub_replication.dir/raft_apply.cpp.obj \
      build/src/replication/CMakeFiles/bustub_replication.dir/raft_recovery.cpp.obj \
      build/src/replication/CMakeFiles/bustub_replication.dir/raft_election.cpp.obj
"$CMAKE" --build build -j8 --target bustub_replication > "$EVID/build_windows_bustub_replication.log" 2>&1
rc=$?
echo "WINDOWS_BUILD_RC=$rc" | tee -a "$EVID/build_windows_bustub_replication.log"
tail -10 "$EVID/build_windows_bustub_replication.log"
exit "$rc"
