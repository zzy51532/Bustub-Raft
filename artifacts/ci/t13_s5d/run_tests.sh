#!/usr/bin/env bash
# T13 / S5d：在 WSL build-linux 下构建并运行指定 target，日志落到 artifacts/ci/t13_s5d/logs。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t13_s5d"
TARGETS="election_test prevote_test multi_node_test partition_test log_replication_test symmetric_raft_test linearizability_test"

cd "$ROOT" || exit 1
mkdir -p "$OUT/logs"

{
  echo "generated_at=$(date -Ins)"
  echo "host=$(uname -a)"
  echo "cmake=$(cmake --version | head -1)"
  echo "ninja=$(ninja --version)"
  echo "gxx=$(g++ --version | head -1)"
  echo "nproc=$(nproc)"
  echo "build_type=RelWithDebInfo"
  echo "targets=$TARGETS"
} >"$OUT/env.txt"

fail=0

echo "===== BUILD ====="
cmake --build build-linux -j16 --target $TARGETS >"$OUT/logs/build.log" 2>&1
build_rc=$?
echo "BUILD_EXIT=$build_rc"
tail -12 "$OUT/logs/build.log"
[ "$build_rc" -ne 0 ] && fail=1

if [ "$build_rc" -eq 0 ]; then
  echo "===== RUN ====="
  for t in $TARGETS; do
    start=$(date +%s)
    ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
    rc=$?
    dur=$(( $(date +%s) - start ))
    echo "----- $t EXIT=$rc (${dur}s) -----"
    tail -4 "$OUT/logs/$t.log"
    [ "$rc" -ne 0 ] && fail=1
  done
fi

{
  sha256sum src/include/replication/tcp_transport.h
  sha256sum src/replication/tcp_transport.cpp
  sha256sum src/include/replication/raft_node.h
  sha256sum src/replication/raft_node.cpp
} >"$OUT/after.sha256"

echo "OVERALL_FAIL=$fail"
exit "$fail"
