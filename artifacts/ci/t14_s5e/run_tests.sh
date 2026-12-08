#!/usr/bin/env bash
# T14 / S5e：在 WSL build-linux 下构建并运行指定 target，日志落到 artifacts/ci/t14_s5e/logs。
# 结果：election_test prevote_test multi_node_test partition_test log_replication_test
#       symmetric_raft_test linearizability_test chunked_snapshot_test（任务指定的 8 个 target）。
# 额外：第二轮重复 + multi_node_test --gtest_repeat=10 + raft_p0_regression_test +
#       s4_lifecycle_regression_test（直接走 ReplicaServer 公有 API / 生命周期路径）。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t14_s5e"
TARGETS="election_test prevote_test multi_node_test partition_test log_replication_test symmetric_raft_test linearizability_test chunked_snapshot_test"
EXTRA_TARGETS="raft_p0_regression_test s4_lifecycle_regression_test"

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
  echo "extra_targets=$EXTRA_TARGETS"
} >"$OUT/env.txt"

{
  sha256sum src/include/replication/tcp_transport.h
  sha256sum src/replication/tcp_transport.cpp
  sha256sum src/include/replication/raft_node.h
  sha256sum src/replication/raft_node.cpp
} >"$OUT/tree_before_build.sha256"

fail=0

echo "===== BUILD ====="
cmake --build build-linux -j16 --target $TARGETS >"$OUT/logs/build.log" 2>&1
build_rc=$?
echo "BUILD_EXIT=$build_rc"
tail -12 "$OUT/logs/build.log"
[ "$build_rc" -ne 0 ] && fail=1

parse_passed() { grep -oE '\[  PASSED  \] [0-9]+ test' "$1" | tail -1 | grep -oE '[0-9]+' || echo 0; }

if [ "$build_rc" -eq 0 ]; then
  echo "===== RUN round1 ====="
  : >"$OUT/logs/round1.log"
  for t in $TARGETS; do
    start=$(date +%s)
    ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
    rc=$?
    dur=$(( $(date +%s) - start ))
    passed=$(parse_passed "$OUT/logs/$t.log")
    echo "----- $t EXIT=$rc PASSED=$passed (${dur}s) -----"
    tail -2 "$OUT/logs/$t.log"
    [ "$rc" -ne 0 ] && fail=1
    printf '%-32s exit=%d passed=%s\n' "$t" "$rc" "$passed" >>"$OUT/logs/round1.log"
  done

  echo "===== RUN round2 (repeat) ====="
  : >"$OUT/logs/round2.log"
  for t in $TARGETS; do
    ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.repeat.log" 2>&1
    rc=$?
    passed=$(parse_passed "$OUT/logs/$t.repeat.log")
    echo "----- $t(repeat) EXIT=$rc PASSED=$passed -----"
    [ "$rc" -ne 0 ] && fail=1
    printf '%-32s exit=%d passed=%s\n' "$t" "$rc" "$passed" >>"$OUT/logs/round2.log"
  done

  echo "===== EXTRA ====="
  cmake --build build-linux -j16 --target $EXTRA_TARGETS >"$OUT/logs/build_extra.log" 2>&1
  extra_build_rc=$?
  echo "EXTRA_BUILD_EXIT=$extra_build_rc"
  [ "$extra_build_rc" -ne 0 ] && fail=1
  : >"$OUT/logs/extra.log"
  if [ "$extra_build_rc" -eq 0 ]; then
    start=$(date +%s)
    ./build-linux/test/multi_node_test --gtest_repeat=10 --gtest_brief=1 >"$OUT/logs/multi_node_test.repeat10.log" 2>&1
    rc=$?
    echo "----- multi_node_test x10 EXIT=$rc -----"
    tail -2 "$OUT/logs/multi_node_test.repeat10.log"
    [ "$rc" -ne 0 ] && fail=1
    printf '%-32s exit=%d\n' "multi_node_test(repeat10)" "$rc" >>"$OUT/logs/extra.log"
    for t in $EXTRA_TARGETS; do
      ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
      rc=$?
      passed=$(parse_passed "$OUT/logs/$t.log")
      echo "----- $t EXIT=$rc PASSED=$passed -----"
      tail -2 "$OUT/logs/$t.log"
      [ "$rc" -ne 0 ] && fail=1
      printf '%-32s exit=%d passed=%s\n' "$t" "$rc" "$passed" >>"$OUT/logs/extra.log"
    done
    echo "EXTRA_ELAPSED=$(( $(date +%s) - start ))s"
  fi
fi

{
  sha256sum src/include/replication/tcp_transport.h
  sha256sum src/replication/tcp_transport.cpp
  sha256sum src/include/replication/raft_node.h
  sha256sum src/replication/raft_node.cpp
} >"$OUT/after.sha256"

# build.log / build_extra.log 的 warning/error 计数（0 才干净）
for log in build.log build_extra.log; do
  if [ -f "$OUT/logs/$log" ]; then
    warn=$(grep -cE '(^|: )(warning|error):' "$OUT/logs/$log" || true)
    echo "$log warning/error lines: $warn"
  fi
done

echo "OVERALL_FAIL=$fail"
exit "$fail"
