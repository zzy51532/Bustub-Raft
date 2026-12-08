#!/usr/bin/env bash
# A/B：同一台机器上对比 R6_before（S5e 完成树）与 R6_after 的 build-tsan
# raft_p0_regression_test 数据竞争暴露率，用于判定 TSan 阶段失败是否为 S6 引入的回归
# （竞态本身在 InMemoryRaftTransport 的非原子计数器上，测试/替身文件 S6 未改）。
#
# 用法：ab_tsan.sh <before|after> <runs>
# 说明：脚本只在 <before|after> 间切换 4 个源文件；用前请确认 after/ 与 before/ 快照存在。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
EVID="$ROOT/artifacts/ci/t16_s6"
phase="${1:?before|after}"; N="${2:-20}"
cd "$ROOT" || exit 1
mkdir -p "$EVID/logs/tsan_ab_${phase}"

sha() { sha256sum src/include/replication/raft_node.h src/replication/raft_node.cpp \
  src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp | awk '{print $1}'; }

echo "=== phase=$phase：切换源文件 ==="
cp -f "$EVID/$phase/raft_node.h" src/include/replication/raft_node.h
cp -f "$EVID/$phase/raft_node.cpp" src/replication/raft_node.cpp
cp -f "$EVID/$phase/tcp_transport.h" src/include/replication/tcp_transport.h
cp -f "$EVID/$phase/tcp_transport.cpp" src/replication/tcp_transport.cpp
sha >"$EVID/logs/tsan_ab_${phase}/source.sha256"
cat "$EVID/logs/tsan_ab_${phase}/source.sha256"

echo "=== 构建 build-tsan raft_p0_regression_test ==="
cmake --build build-tsan -j16 --target raft_p0_regression_test >"$EVID/logs/tsan_ab_${phase}/build.log" 2>&1
echo "BUILD_EXIT=$?"
tail -3 "$EVID/logs/tsan_ab_${phase}/build.log"

warn=0; failed=0; ok=0
for i in $(seq 1 "$N"); do
  TSAN_OPTIONS="halt_on_error=0" ./build-tsan/test/raft_p0_regression_test --gtest_brief=1 \
    >"$EVID/logs/tsan_ab_${phase}/run_$i.log" 2>&1
  rc=$?
  w=$(grep -c "WARNING: ThreadSanitizer" "$EVID/logs/tsan_ab_${phase}/run_$i.log" || true)
  f=$(grep -c "\[  FAILED  \]" "$EVID/logs/tsan_ab_${phase}/run_$i.log" || true)
  [ "$w" -gt 0 ] && warn=$((warn+1))
  [ "$f" -gt 0 ] && failed=$((failed+1))
  [ "$rc" -eq 0 ] && ok=$((ok+1))
  printf 'run %2d: rc=%d tsan_warning=%d gtest_failed=%d\n' "$i" "$rc" "$w" "$f"
done
echo "SUMMARY phase=$phase: ok=$ok/$N tsan_warning=$warn/$N gtest_failed=$failed/$N" \
  | tee "$EVID/logs/tsan_ab_${phase}/summary.txt"
