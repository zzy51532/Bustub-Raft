#!/usr/bin/env bash
# P2-4 L4 验证（OFF）：默认生产构建 = BUSTUB_ENABLE_LEGACY_REPLICATION=OFF。
# 复用 scripts/linux/build_nolegacy_check.sh 到独立 build-p24-off，并把日志复制到证据目录。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1

EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence"
mkdir -p "$EVID"

export BUILD_DIR="${BUILD_DIR:-$ROOT/build-p24-off}"
echo "[off] BUILD_DIR=$BUILD_DIR"
START=$(date +%s)
if ! bash scripts/linux/build_nolegacy_check.sh >"$EVID/p2_4_off_build_nolegacy.log" 2>&1; then
  echo "[off] FAILED: build_nolegacy_check.sh（见 evidence/p2_4_off_build_nolegacy.log）" >&2
  tail -40 "$EVID/p2_4_off_build_nolegacy.log" >&2
  exit 1
fi
END=$(date +%s)
grep -E "^\[nolegacy\]" "$EVID/p2_4_off_build_nolegacy.log" | sed 's/^/  /'
echo "[off] RESULT: PASS（$((END - START))s）"
