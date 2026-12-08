#!/usr/bin/env bash
# P2-4 最终验证：默认构建（OFF）下跑 scripts/linux/ci.sh --quick + 独立静态门禁。
# 前置：清理 build-linux 里属于旧构建面的 8 个 legacy 测试二进制/库（避免"target 已删但文件残留"）。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1
EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence"
mkdir -p "$EVID"

LEGACY_TARGETS=(log_replication_test replication_concurrency_test wal_file_test idempotency_test \
                election_test snapshot_test partition_test compaction_test)

echo "[quick] == 清理 build-linux 旧 legacy 产物（默认构建已无这些 target）=="
for t in "${LEGACY_TARGETS[@]}"; do
  rm -f "build-linux/test/$t" "build-linux/test/$t"[[]*[]]"_tests.cmake" \
        "build-linux/test/$t"[[]*[]]"_include.cmake" "build-linux/test/$t.xml" \
        "build-linux/test/CMakeFiles/$t.dir" -r 2>/dev/null || true
  rm -rf "build-linux/test/CMakeFiles/$t.dir"
done
rm -f build-linux/lib/libbustub_legacy_replication.a
echo "[quick] 清理完成"

echo "[quick] == 重新 configure（默认值应生效为 OFF）=="
cmake -S "$ROOT" -B "$ROOT/build-linux" >"$EVID/p2_4_final_configure.log" 2>&1 || {
  echo "[quick] FAILED: configure（见 evidence/p2_4_final_configure.log）" >&2
  tail -30 "$EVID/p2_4_final_configure.log" >&2
  exit 1
}
opt=$(grep -E '^BUSTUB_ENABLE_LEGACY_REPLICATION:' build-linux/CMakeCache.txt | cut -d= -f2)
echo "[quick] BUSTUB_ENABLE_LEGACY_REPLICATION=$opt（不传 -D 时的默认值）"
[ "$opt" = "OFF" ] || { echo "[quick] FAILED: 默认值不是 OFF" >&2; exit 1; }

echo "[quick] == ci.sh --quick（默认 OFF 构建）=="
START=$(date +%s)
bash scripts/linux/ci.sh --quick >"$EVID/p2_4_ci_quick_off.log" 2>&1
rc=$?
END=$(date +%s)
echo "[quick] ci.sh --quick rc=$rc，耗时 $((END - START))s"
echo "[quick] ---- summary ----"
sed -n '/===== CI summary =====/,$p' "$EVID/p2_4_ci_quick_off.log" | sed 's/^/  /'
exit "$rc"
