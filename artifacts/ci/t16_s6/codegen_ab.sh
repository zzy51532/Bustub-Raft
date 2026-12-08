#!/usr/bin/env bash
# 验证 S6 前后 raft_node.cpp / tcp_transport.cpp 的 build-tsan 目标码是否一致：
# 一致 => S6 不改变这些 TU 的运行时行为，TSan/ASan 阶段失败只能归因于既有测试断言的时序窗口
# （raft_p0_regression_test.cpp:197 在 WaitUntil(role==LEADER) 之后立即读 append_calls，
#   而 leader 首轮 ReplicateOnce 在其后执行；sanitizer 放大了该窗口）。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
EVID="$ROOT/artifacts/ci/t16_s6"
OUT="$EVID/logs/codegen_ab"
cd "$ROOT" || exit 1
mkdir -p "$OUT"
CXXFLAGS=(-I"$ROOT/src" -I"$ROOT/src/include" -I"$ROOT/test/include" -I"$ROOT/third_party"
  -I"$ROOT/third_party/fmt/include" -I"$ROOT/third_party/libpg_query/include"
  -I"$ROOT/third_party/argparse/include" -I"$ROOT/third_party/cpp_random_distributions"
  -I"$ROOT/third_party/backward-cpp" -fsanitize=thread -g -O1 -O2 -g -DNDEBUG -std=gnu++17 -fPIC -c)

apply_phase() { # phase：整套 4 文件一起切，保证 .h/.cpp 配套
  local phase="$1"
  cp -f "$EVID/$phase/raft_node.h" src/include/replication/raft_node.h
  cp -f "$EVID/$phase/tcp_transport.h" src/include/replication/tcp_transport.h
  cp -f "$EVID/$phase/raft_node.cpp" src/replication/raft_node.cpp
  cp -f "$EVID/$phase/tcp_transport.cpp" src/replication/tcp_transport.cpp
}

for phase in before after; do
  apply_phase "$phase"
  /usr/bin/c++ "${CXXFLAGS[@]}" -o "$OUT/${phase}_raft_node.o" src/replication/raft_node.cpp \
    2>"$OUT/${phase}_raft_node.err"
  echo "$phase raft_node compile_exit=$?"
  /usr/bin/c++ "${CXXFLAGS[@]}" -o "$OUT/${phase}_tcp_transport.o" src/replication/tcp_transport.cpp \
    2>"$OUT/${phase}_tcp_transport.err"
  echo "$phase tcp_transport compile_exit=$?"
done

# 还原 after 源码（工作区最终状态必须是 R6_after），并校验 sha
apply_phase after
sha256sum src/include/replication/raft_node.h src/replication/raft_node.cpp \
  src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp >"$OUT/source_restored.sha256"

echo "=== 目标码比较 ==="
for obj in raft_node tcp_transport; do
  a="$OUT/before_${obj}.o"; b="$OUT/after_${obj}.o"
  echo "--- $obj"
  ls -la "$a" "$b" | awk '{print "  ", $5, $9}'
  echo "  whole_o_cmp: $(cmp -s "$a" "$b" && echo IDENTICAL || echo DIFFER)"
  for sec in .text .rodata; do
    rm -f "$OUT/${obj}_before${sec}.bin" "$OUT/${obj}_after${sec}.bin"
    objcopy -O binary --only-section="$sec" "$a" "$OUT/${obj}_before${sec}.bin" 2>/dev/null || true
    objcopy -O binary --only-section="$sec" "$b" "$OUT/${obj}_after${sec}.bin" 2>/dev/null || true
    if [ -f "$OUT/${obj}_before${sec}.bin" ] && [ -f "$OUT/${obj}_after${sec}.bin" ]; then
      echo "  ${sec}_cmp: $(cmp -s "$OUT/${obj}_before${sec}.bin" "$OUT/${obj}_after${sec}.bin" && echo IDENTICAL || echo DIFFER)"
      echo "  before${sec}=$(stat -c %s "$OUT/${obj}_before${sec}.bin")B after${sec}=$(stat -c %s "$OUT/${obj}_after${sec}.bin")B"
      sha256sum "$OUT/${obj}_before${sec}.bin" "$OUT/${obj}_after${sec}.bin" | sed 's/^/    /'
    fi
  done
done
