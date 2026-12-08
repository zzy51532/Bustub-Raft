#!/usr/bin/env bash
# T14 / S5e 最终补充：RaftNode 单测 / 分层检查（改动直接落在 raft_node.h/.cpp 上）。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t14_s5e"
cd "$ROOT" || exit 1

fail=0
TARGETS="raft_node_test raft_state_test transport_port_test"
echo "===== BUILD ====="
cmake --build build-linux -j16 --target $TARGETS >"$OUT/logs/build_unit.log" 2>&1
rc=$?
echo "UNIT_BUILD_EXIT=$rc"; tail -6 "$OUT/logs/build_unit.log"
[ "$rc" -ne 0 ] && fail=1

parse_passed() { grep -oE '\[  PASSED  \] [0-9]+ test' "$1" | tail -1 | grep -oE '[0-9]+' || echo 0; }
if [ "$rc" -eq 0 ]; then
  : >"$OUT/logs/unit.log"
  for t in $TARGETS; do
    ./build-linux/test/"$t" --gtest_brief=1 >"$OUT/logs/$t.log" 2>&1
    trc=$?
    passed=$(parse_passed "$OUT/logs/$t.log")
    echo "----- $t EXIT=$trc PASSED=$passed -----"; tail -2 "$OUT/logs/$t.log"
    [ "$trc" -ne 0 ] && fail=1
    printf '%-32s exit=%d passed=%s\n' "$t" "$trc" "$passed" >>"$OUT/logs/unit.log"
  done
fi

echo "===== LAYERS ====="
bash scripts/linux/check_layers.sh >"$OUT/logs/check_layers.log" 2>&1
lrc=$?
echo "LAYERS_EXIT=$lrc"; cat "$OUT/logs/check_layers.log"
[ "$lrc" -ne 0 ] && fail=1

echo "UNIT_OVERALL_FAIL=$fail"
exit "$fail"
