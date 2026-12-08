#!/usr/bin/env bash
# T16 / S6：build-linux 增量构建 + 任务指定的 5 个关键测试（election / multi_node /
# linearizability / chunked_snapshot / log_replication）。
# 结果落 artifacts/ci/t16_s6/logs；不触碰 Windows build/。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t16_s6"
TARGETS="election_test multi_node_test linearizability_test chunked_snapshot_test log_replication_test"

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

{
  sha256sum src/include/replication/raft_node.h
  sha256sum src/replication/raft_node.cpp
  sha256sum src/include/replication/tcp_transport.h
  sha256sum src/replication/tcp_transport.cpp
} >"$OUT/tree_before_build.sha256"

parse_passed() { grep -oE '\[  PASSED  \] [0-9]+ test' "$1" | tail -1 | grep -oE '[0-9]+' || echo 0; }

fail=0
echo "===== BUILD ====="
start=$(date +%s)
cmake --build build-linux -j16 --target $TARGETS >"$OUT/logs/build_key.log" 2>&1
build_rc=$?
dur=$(( $(date +%s) - start ))
echo "BUILD_EXIT=$build_rc duration=${dur}s"
tail -8 "$OUT/logs/build_key.log"
warn=$(grep -cE "warning:|error:" "$OUT/logs/build_key.log" || true)
echo "build warning/error lines: $warn"
[ "$build_rc" -ne 0 ] && fail=1

: >"$OUT/logs/key_tests.log"
if [ "$build_rc" -eq 0 ]; then
  for t in $TARGETS; do
    start=$(date +%s)
    ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
    rc=$?
    dur=$(( $(date +%s) - start ))
    passed=$(parse_passed "$OUT/logs/$t.log")
    echo "----- $t EXIT=$rc PASSED=$passed (${dur}s) -----"
    tail -2 "$OUT/logs/$t.log"
    [ "$rc" -ne 0 ] && fail=1
    printf '%-32s exit=%d passed=%s duration=%ss\n' "$t" "$rc" "$passed" "$dur" >>"$OUT/logs/key_tests.log"
  done
fi

echo "===== SUMMARY ====="
cat "$OUT/logs/key_tests.log"
if [ "$fail" -ne 0 ]; then echo "RESULT: FAILED"; exit 1; fi
echo "RESULT: PASS"
