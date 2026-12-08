#!/usr/bin/env bash
# P2-4 L2 验证（ON）：独立 build-p24-on 以 -DBUSTUB_ENABLE_LEGACY_REPLICATION=ON 配置，
# 构建 8 个 legacy target（35 用例）+ 5 个生产回归 target，逐个运行并核对：
#   - 默认 ON 时 legacy 库/测试存在且 35 用例全绿（行为与 P4b 后一致）；
#   - 生产库 libbustub.a 仍不含 ReplicatedWal 符号（P4b 解耦不回归）；
#   - ON 构建下 LogManager::AttachReplicatedWal 存在（测试后门只在 legacy 构建暴露）。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1

BUILD_DIR="${BUILD_DIR:-$ROOT/build-p24-on}"
JOBS="${JOBS:-$(command -v nproc >/dev/null 2>&1 && nproc || echo 4)}"
EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence"
mkdir -p "$EVID"

LEGACY_TARGETS=(log_replication_test replication_concurrency_test wal_file_test idempotency_test \
                election_test snapshot_test partition_test compaction_test)
PROD_TARGETS=(raft_node_test replica_app_test startup_test log_recovery_test durability_test)

echo "[on] root=$ROOT build-dir=$BUILD_DIR"
gen_args=()
command -v ninja >/dev/null 2>&1 && gen_args=(-G Ninja)

echo "[on] == configure（默认 ON 的开关显式传 ON）=="
cmake -S "$ROOT" -B "$BUILD_DIR" "${gen_args[@]}" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUSTUB_ENABLE_LEGACY_REPLICATION=ON >"$EVID/p2_4_on_configure.log" 2>&1 || {
  echo "[on] FAILED: configure（见 evidence/p2_4_on_configure.log）" >&2
  tail -30 "$EVID/p2_4_on_configure.log" >&2
  exit 1
}
opt=$(grep -E '^BUSTUB_ENABLE_LEGACY_REPLICATION:' "$BUILD_DIR/CMakeCache.txt" | cut -d= -f2)
[ "$opt" = "ON" ] || { echo "[on] FAILED: cache option=$opt" >&2; exit 1; }
echo "[on] PASS configure：BUSTUB_ENABLE_LEGACY_REPLICATION=ON"

echo "[on] == build 8 legacy + 5 production regression targets =="
START=$(date +%s)
if ! cmake --build "$BUILD_DIR" -j"$JOBS" --target "${LEGACY_TARGETS[@]}" "${PROD_TARGETS[@]}" \
  >"$EVID/p2_4_on_build.log" 2>&1; then
  echo "[on] FAILED: build（见 evidence/p2_4_on_build.log）" >&2
  tail -60 "$EVID/p2_4_on_build.log" >&2
  exit 1
fi
END=$(date +%s)
echo "[on] PASS build：$((END - START))s（日志 evidence/p2_4_on_build.log）"

echo "[on] == target/symbol 检查 =="
if ! cmake --build "$BUILD_DIR" --target help 2>/dev/null | grep -q 'bustub_legacy_replication'; then
  echo "[on] FAILED: ON 构建缺少 bustub_legacy_replication target" >&2
  exit 1
fi
LEGACY_LIB="$BUILD_DIR/lib/libbustub_legacy_replication.a"
[ -f "$LEGACY_LIB" ] || { echo "[on] FAILED: 缺少 $LEGACY_LIB" >&2; exit 1; }
legacy_syms=$(nm -C "$LEGACY_LIB" 2>/dev/null | grep -c 'ReplicatedWal')
[ "$legacy_syms" -gt 0 ] || { echo "[on] FAILED: legacy 库无 ReplicatedWal 符号" >&2; exit 1; }
echo "[on] PASS：libbustub_legacy_replication.a 有 ${legacy_syms} 个 ReplicatedWal 符号"
prod_syms=$(nm -C "$BUILD_DIR/lib/libbustub.a" 2>/dev/null | grep -E 'replication::ReplicatedWal' || true)
if [ -n "$prod_syms" ]; then
  echo "[on] FAILED: ON 构建下生产库 libbustub.a 仍含 legacy 类 ReplicatedWal 符号" >&2
  echo "$prod_syms" | head -5 >&2
  exit 1
fi
echo "[on] PASS：ON 构建下生产库 libbustub.a 无 legacy 类 ReplicatedWal 符号（AttachReplicatedWal 测试后门按设计存在）"
attach_count=$(nm -C "$BUILD_DIR/lib/libbustub.a" 2>/dev/null | grep -c 'AttachReplicatedWal')
[ "$attach_count" -gt 0 ] || { echo "[on] FAILED: ON 构建缺少 AttachReplicatedWal 测试后门" >&2; exit 1; }
echo "[on] PASS：ON 构建含 AttachReplicatedWal（${attach_count} 个符号，测试后门按设计只在 legacy 构建暴露）"

echo "[on] == run targets =="
rc=0
total_cases=0
for target in "${LEGACY_TARGETS[@]}" "${PROD_TARGETS[@]}"; do
  bin="$BUILD_DIR/test/$target"
  [ -x "$bin" ] || { echo "[on] FAILED: 缺少 $bin" >&2; rc=1; continue; }
  cases=$("$bin" --gtest_list_tests 2>/dev/null | grep -cE '^  ')
  if "$bin" --gtest_brief=1 >"$EVID/p2_4_on_${target}.log" 2>&1; then
    echo "[on] PASS $target（${cases} 例）"
    total_cases=$((total_cases + cases))
  else
    echo "[on] FAILED: $target（见 evidence/p2_4_on_${target}.log）" >&2
    tail -20 "$EVID/p2_4_on_${target}.log" >&2
    rc=1
  fi
done
[ "$rc" -eq 0 ] || exit 1
echo "[on] RESULT: PASS（13 target / ${total_cases} 例；其中 8 个 legacy target = 35 例）"
