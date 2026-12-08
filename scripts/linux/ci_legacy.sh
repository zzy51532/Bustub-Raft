#!/usr/bin/env bash
#
# P2-4 L5（docs/整合/_drafts/49c_readability_p2.md §5.3）：legacy replication job（ON）。
#
# 背景：P2-4 把默认构建翻成 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF`，35 个 legacy 用例
# 因此移出默认 TARGETS。本脚本用独立目录 build-legacy/ 以 **ON** 配置构建 8 个 legacy
# target 并逐个运行，保证这些历史回归仍有 CI 覆盖（full 档由 ci.sh 调用；也可手动/nightly）。
#
# 用法：
#   bash scripts/linux/ci_legacy.sh
#   BUILD_DIR=/tmp/build-legacy bash scripts/linux/ci_legacy.sh
#   SKIP_BUILD=1 bash scripts/linux/ci_legacy.sh          # 复用已构建目录，只跑测试
#
# 退出码：0 = 8 target / 35 用例全绿；1 = 配置/构建/测试/符号检查失败；2 = 环境错误。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2

BUILD_DIR="${BUILD_DIR:-$ROOT/build-legacy}"
JOBS="${JOBS:-$( (command -v nproc >/dev/null 2>&1 && nproc) || echo 4)}"
SKIP_BUILD="${SKIP_BUILD:-0}"
EXPECTED_CASES=35

LEGACY_TARGETS=(log_replication_test replication_concurrency_test wal_file_test idempotency_test \
                election_test snapshot_test partition_test compaction_test)

if ! command -v cmake >/dev/null 2>&1; then
  echo "[legacy] FAILED：未找到 cmake（本脚本是 Linux/WSL 侧构建检查）" >&2
  exit 2
fi

echo "[legacy] root=$ROOT"
echo "[legacy] build-dir=$BUILD_DIR"
echo "[legacy] BUSTUB_ENABLE_LEGACY_REPLICATION=ON（legacy job）"

gen_args=()
if command -v ninja >/dev/null 2>&1; then
  gen_args=(-G Ninja)
fi

if [ "$SKIP_BUILD" = "0" ]; then
  echo "[legacy] == configure =="
  cmake -S "$ROOT" -B "$BUILD_DIR" "${gen_args[@]}" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DBUSTUB_ENABLE_LEGACY_REPLICATION=ON >/tmp/p2_4_legacy_configure.log 2>&1 || {
    echo "[legacy] FAILED：configure 失败（见 /tmp/p2_4_legacy_configure.log）" >&2
    tail -30 /tmp/p2_4_legacy_configure.log >&2
    exit 1
  }
  legacy_opt=$(grep -E '^BUSTUB_ENABLE_LEGACY_REPLICATION:' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null | cut -d= -f2)
  if [ "$legacy_opt" != "ON" ]; then
    echo "[legacy] FAILED：cache 中 BUSTUB_ENABLE_LEGACY_REPLICATION=${legacy_opt:-<missing>}（要求 ON）" >&2
    exit 1
  fi
  echo "[legacy] PASS configure：BUSTUB_ENABLE_LEGACY_REPLICATION=ON"

  echo "[legacy] == build 8 legacy targets =="
  if ! cmake --build "$BUILD_DIR" -j"$JOBS" --target "${LEGACY_TARGETS[@]}" \
    >/tmp/p2_4_legacy_build.log 2>&1; then
    echo "[legacy] FAILED：legacy target 构建失败（见 /tmp/p2_4_legacy_build.log）" >&2
    tail -40 /tmp/p2_4_legacy_build.log >&2
    exit 1
  fi
  echo "[legacy] PASS build：${#LEGACY_TARGETS[@]} 个 legacy target"
fi

# 库存在性 + 符号方向：legacy 库含 ReplicatedWal；生产库 libbustub.a 仍不含（P4b 解耦不回归）
LEGACY_LIB="$BUILD_DIR/lib/libbustub_legacy_replication.a"
if [ ! -f "$LEGACY_LIB" ]; then
  echo "[legacy] FAILED：缺少 $LEGACY_LIB" >&2
  exit 1
fi
# 注意：本脚本开 pipefail，`nm | grep -q` 在命中时会让 nm 收到 SIGPIPE(141) 使整体判负，
# 因此先完整收集符号再判断（grep -c 读完整个输入，不会提前退出）。
legacy_syms=$(nm -C "$LEGACY_LIB" 2>/dev/null | grep -c 'ReplicatedWal' || true)
if [ "${legacy_syms:-0}" -eq 0 ]; then
  echo "[legacy] FAILED：$LEGACY_LIB 不含 ReplicatedWal 符号（legacy 库异常）" >&2
  exit 1
fi
echo "[legacy] PASS symbol：libbustub_legacy_replication.a 含 ${legacy_syms} 个 ReplicatedWal 符号"
# ON 构建下生产库 libbustub.a 不应含 legacy harness 类 ReplicatedWal（P4b 解耦不回归）；
# 但 LogManager::AttachReplicatedWal 是 ON-only 测试后门（P2-4 L3 设计），按设计存在，单独断言。
prod_legacy_syms=$(nm -C "$BUILD_DIR/lib/libbustub.a" 2>/dev/null | grep -E 'replication::ReplicatedWal' || true)
if [ -n "$prod_legacy_syms" ]; then
  echo "[legacy] FAILED：ON 构建下生产库 libbustub.a 仍含 legacy 类 ReplicatedWal 符号（P4b 解耦回归）" >&2
  echo "$prod_legacy_syms" | head -5 >&2
  exit 1
fi
attach_syms=$(nm -C "$BUILD_DIR/lib/libbustub.a" 2>/dev/null | grep -c 'AttachReplicatedWal' || true)
if [ "${attach_syms:-0}" -eq 0 ]; then
  echo "[legacy] FAILED：ON 构建缺 LogManager::AttachReplicatedWal 测试后门（L3 收口异常）" >&2
  exit 1
fi
echo "[legacy] PASS symbol：ON 构建下生产库无 legacy 类 ReplicatedWal 符号（AttachReplicatedWal 测试后门=${attach_syms}，按设计存在）"

echo "[legacy] == run ${#LEGACY_TARGETS[@]} 个 legacy target =="
total_cases=0
run_rc=0
for target in "${LEGACY_TARGETS[@]}"; do
  bin="$BUILD_DIR/test/$target"
  if [ ! -x "$bin" ]; then
    echo "[legacy] FAILED：缺少 $bin" >&2
    run_rc=1
    continue
  fi
  cases=$("$bin" --gtest_list_tests 2>/dev/null | grep -cE '^  ')
  total_cases=$((total_cases + cases))
  if "$bin" --gtest_brief=1 >"/tmp/p2_4_legacy_${target}.log" 2>&1; then
    echo "[legacy] PASS $target（${cases} 例）"
  else
    echo "[legacy] FAILED：$target（见 /tmp/p2_4_legacy_${target}.log）" >&2
    tail -20 "/tmp/p2_4_legacy_${target}.log" >&2
    run_rc=1
  fi
done
if [ "$run_rc" -ne 0 ]; then
  echo "[legacy] RESULT: FAILED" >&2
  exit 1
fi
if [ "$total_cases" -ne "$EXPECTED_CASES" ]; then
  echo "[legacy] FAILED：用例总数 ${total_cases} != 期望 ${EXPECTED_CASES}" >&2
  exit 1
fi
echo "[legacy] RESULT: PASS（8 target / ${total_cases} 用例全绿；默认构建仍是 OFF）"
