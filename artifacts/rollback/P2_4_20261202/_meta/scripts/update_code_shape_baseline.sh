#!/usr/bin/env bash
# P2-4：legacy 文件移出 code_shape scope（EXCLUDED_SUBSTRINGS=/legacy/）后重建 baseline，
# 并验证 --check 通过。预期：deleted_baseline_files 清理、债务只减不增。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1

EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence/code_shape"
mkdir -p "$EVID"
cp -p scripts/readability/code_shape_baseline.json "$EVID/code_shape_baseline.before.json"

echo "[shape] == before =="
bash scripts/readability/code_shape_check.sh --report >"$EVID/report.before.log" 2>&1 || true
grep -E "^\[shape\] (scope|基线)" "$EVID/report.before.log" | sed 's/^/  /'

bash scripts/readability/code_shape_check.sh --update-baseline >"$EVID/update_baseline.log" 2>&1 || {
  echo "[shape] FAILED: update-baseline" >&2
  cat "$EVID/update_baseline.log" >&2
  exit 1
}
tail -5 "$EVID/update_baseline.log" | sed 's/^/  /'
cp -p scripts/readability/code_shape_baseline.json "$EVID/code_shape_baseline.after.json"

echo "[shape] == check =="
if ! bash scripts/readability/code_shape_check.sh --check >"$EVID/check.after.log" 2>&1; then
  echo "[shape] FAILED: --check" >&2
  tail -30 "$EVID/check.after.log" >&2
  exit 1
fi
grep -E "^\[shape\]" "$EVID/check.after.log" | tail -3 | sed 's/^/  /'
echo "[shape] RESULT: PASS"
