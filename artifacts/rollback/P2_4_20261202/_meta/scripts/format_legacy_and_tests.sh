#!/usr/bin/env bash
# P2-4：对因 include 变更触发 format ratchet 还账的 4 个 legacy 测试 + 2 个迁移后 legacy
# 源文件执行 clang-format 19.1.5，并保存 before/after diff 证据。
# 用法（WSL）：bash artifacts/rollback/P2_4_20261202/_meta/scripts/format_legacy_and_tests.sh
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1

CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"
if [ ! -x "$CF" ]; then
  echo "[fmt] FAILED: missing $CF" >&2
  exit 1
fi
echo "[fmt] $("$CF" --version)"

EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence/format"
mkdir -p "$EVID"
rm -f "$EVID"/*.diff

FILES=(
  test/recovery/election_test.cpp
  test/recovery/log_replication_test.cpp
  test/recovery/replication_concurrency_test.cpp
  test/recovery/wal_file_test.cpp
  src/legacy/replication/replicated_wal.cpp
  src/include/legacy/replication/replicated_wal.h
)

changed=0
for f in "${FILES[@]}"; do
  name=$(echo "$f" | tr '/' '_')
  cp -p "$f" "/tmp/${name}.before"
  "$CF" -i "$f"
  if ! cmp -s "/tmp/${name}.before" "$f"; then
    changed=$((changed + 1))
    diff -u "/tmp/${name}.before" "$f" >"$EVID/${name}.diff" || true
    echo "[fmt] CHANGED: $f（$(grep -c '^+' "$EVID/${name}.diff") 行新增/重排）"
  else
    echo "[fmt] UNCHANGED: $f"
  fi
done

echo "[fmt] changed=${changed}/${#FILES[@]}；diff 保存在 $EVID"
# 幂等性：再跑一遍必须 0 diff
idem=0
for f in "${FILES[@]}"; do
  "$CF" --dry-run --Werror "$f" >/dev/null 2>&1 || idem=1
done
if [ "$idem" -ne 0 ]; then
  echo "[fmt] FAILED: not idempotent/clean after format" >&2
  exit 1
fi
echo "[fmt] idempotent-check OK: 6/6 文件 clang-format --dry-run --Werror 干净"
