#!/usr/bin/env bash
#
# P2-4 L4（docs/整合/_drafts/49c_readability_p2.md §5.3）：no-legacy（默认生产）构建检查。
#
# 目的：证明在 `-DBUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 下，生产 target（bustub /
# bustub-replica / replicationd）能独立构建、可跑关键冒烟测试，且**不含**任何 legacy
# `ReplicatedWal` 符号。
#
# 用法：
#   bash scripts/linux/build_nolegacy_check.sh                 # 配置+build+冒烟测试
#   BUILD_DIR=/tmp/build-nolegacy bash scripts/linux/build_nolegacy_check.sh
#   SKIP_TESTS=1 bash scripts/linux/build_nolegacy_check.sh    # 只 build（CI 冒烟可选）
#
# 退出码：0 = 全绿；1 = 配置/构建/测试/符号检查失败；2 = 环境错误。
# 说明：默认使用独立构建目录 build-nolegacy/（不污染 build-linux），可重复执行。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2

BUILD_DIR="${BUILD_DIR:-$ROOT/build-nolegacy}"
JOBS="${JOBS:-$( (command -v nproc >/dev/null 2>&1 && nproc) || echo 4)}"
SKIP_TESTS="${SKIP_TESTS:-0}"

if ! command -v cmake >/dev/null 2>&1; then
  echo "[nolegacy] FAILED：未找到 cmake（本脚本是 Linux/WSL 侧构建检查）" >&2
  exit 2
fi

echo "[nolegacy] root=$ROOT"
echo "[nolegacy] build-dir=$BUILD_DIR"
echo "[nolegacy] BUSTUB_ENABLE_LEGACY_REPLICATION=OFF（默认生产构建）"

gen_args=()
if command -v ninja >/dev/null 2>&1; then
  gen_args=(-G Ninja)
fi

echo "[nolegacy] == configure =="
cmake -S "$ROOT" -B "$BUILD_DIR" "${gen_args[@]}" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUSTUB_ENABLE_LEGACY_REPLICATION=OFF >/tmp/p2_4_nolegacy_configure.log 2>&1 || {
  echo "[nolegacy] FAILED：configure 失败（见 /tmp/p2_4_nolegacy_configure.log）" >&2
  tail -30 /tmp/p2_4_nolegacy_configure.log >&2
  exit 1
}

legacy_opt=$(grep -E '^BUSTUB_ENABLE_LEGACY_REPLICATION:' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null | cut -d= -f2)
if [ "$legacy_opt" != "OFF" ]; then
  echo "[nolegacy] FAILED：cache 中 BUSTUB_ENABLE_LEGACY_REPLICATION=${legacy_opt:-<missing>}（要求 OFF）" >&2
  exit 1
fi
echo "[nolegacy] PASS configure：BUSTUB_ENABLE_LEGACY_REPLICATION=OFF"

echo "[nolegacy] == build production targets（bustub / bustub-replica / replicationd）=="
if ! cmake --build "$BUILD_DIR" -j"$JOBS" --target bustub bustub-replica replicationd \
  >/tmp/p2_4_nolegacy_build.log 2>&1; then
  echo "[nolegacy] FAILED：生产 target 构建失败（见 /tmp/p2_4_nolegacy_build.log）" >&2
  tail -40 /tmp/p2_4_nolegacy_build.log >&2
  exit 1
fi
echo "[nolegacy] PASS build：bustub + bustub-replica + replicationd"

# legacy target 必须不存在
if cmake --build "$BUILD_DIR" --target help 2>/dev/null | grep -q 'bustub_legacy_replication'; then
  echo "[nolegacy] FAILED：OFF 构建仍存在 bustub_legacy_replication target" >&2
  exit 1
fi
echo "[nolegacy] PASS target：无 bustub_legacy_replication"

# 生产静态库/可执行文件不得含 legacy 符号
check_no_legacy_symbols() {
  local file="$1" label="$2"
  if [ ! -f "$file" ]; then
    echo "[nolegacy] FAILED：缺少 $label（$file）" >&2
    return 1
  fi
  # 注意：脚本开 pipefail，`nm | grep -q` 命中时 nm 会 SIGPIPE(141) 使判定反转；
  # 先完整收集输出再判断（grep -E 读完输入，不提前退出）。
  local syms
  syms=$(nm -C "$file" 2>/dev/null | grep -E 'ReplicatedWal|AttachReplicatedWal|ReplicatedLogPort' || true)
  if [ -n "$syms" ]; then
    echo "[nolegacy] FAILED：$label 含 legacy 符号（ReplicatedWal/AttachReplicatedWal/ReplicatedLogPort）" >&2
    echo "$syms" | head -5 >&2
    return 1
  fi
  echo "[nolegacy] PASS symbol：$label 无 legacy 符号"
}

sym_rc=0
check_no_legacy_symbols "$BUILD_DIR/lib/libbustub.a" "libbustub.a" || sym_rc=1
for bin in "$BUILD_DIR/bin/bustub-replica" "$BUILD_DIR/bin/replicationd"; do
  [ -f "$bin" ] && { check_no_legacy_symbols "$bin" "$(basename "$bin")" || sym_rc=1; }
done
[ "$sym_rc" -eq 0 ] || exit 1

if [ "$SKIP_TESTS" = "1" ]; then
  echo "[nolegacy] PASS（SKIP_TESTS=1，跳过冒烟测试）"
  exit 0
fi

echo "[nolegacy] == build + run 冒烟 tests（raft_node_test / replica_app_test / startup_test）=="
smoke_targets=(raft_node_test replica_app_test startup_test)
if ! cmake --build "$BUILD_DIR" -j"$JOBS" --target "${smoke_targets[@]}" \
  >/tmp/p2_4_nolegacy_smoke_build.log 2>&1; then
  echo "[nolegacy] FAILED：冒烟测试构建失败（见 /tmp/p2_4_nolegacy_smoke_build.log）" >&2
  tail -40 /tmp/p2_4_nolegacy_smoke_build.log >&2
  exit 1
fi
test_rc=0
for target in "${smoke_targets[@]}"; do
  bin="$BUILD_DIR/test/$target"
  if [ ! -x "$bin" ]; then
    echo "[nolegacy] FAILED：缺少 $bin" >&2
    test_rc=1
    continue
  fi
  if "$bin" --gtest_brief=1 >"/tmp/p2_4_nolegacy_${target}.log" 2>&1; then
    cases=$("$bin" --gtest_list_tests 2>/dev/null | grep -cE '^  ')
    echo "[nolegacy] PASS test：$target（${cases} 例）"
  else
    echo "[nolegacy] FAILED：$target（见 /tmp/p2_4_nolegacy_${target}.log）" >&2
    tail -20 "/tmp/p2_4_nolegacy_${target}.log" >&2
    test_rc=1
  fi
done
[ "$test_rc" -eq 0 ] || exit 1

echo "[nolegacy] RESULT: PASS（OFF 生产构建 + 冒烟测试全绿，0 legacy 符号）"
