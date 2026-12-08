#!/usr/bin/env bash
# P2-4 收尾证据：在最终代码状态上重跑 ON/OFF 双构建 + legacy job（复用已构建目录，快速）。
# 产物全部写入 _meta/evidence/。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1
EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence"
S="$ROOT/artifacts/rollback/P2_4_20261202/_meta/scripts"
rc=0

echo "[final] == 1) ON 构建复验（build-p24-on 复用）=="
if BUILD_DIR="$ROOT/build-p24-on" bash "$S/build_on_verify.sh" >"$EVID/p2_4_on_verify_final.log" 2>&1; then
  grep -E "^\[on\] (PASS|RESULT)" "$EVID/p2_4_on_verify_final.log" | tail -6 | sed 's/^/  /'
else
  echo "[final] FAILED on-verify" >&2; tail -30 "$EVID/p2_4_on_verify_final.log" >&2; rc=1
fi

echo "[final] == 2) OFF 构建复验（build-p24-off 复用）=="
if BUILD_DIR="$ROOT/build-p24-off" bash "$S/build_off_verify.sh" >"$EVID/p2_4_off_verify_final.log" 2>&1; then
  grep -E "\[nolegacy\] (PASS|RESULT)" "$EVID/p2_4_off_verify_final.log" | sed 's/^/  /'
else
  echo "[final] FAILED off-verify" >&2; tail -30 "$EVID/p2_4_off_verify_final.log" >&2; rc=1
fi

echo "[final] == 3) legacy job（ON，build-legacy 复用，SKIP_BUILD=1）=="
if SKIP_BUILD=1 bash scripts/linux/ci_legacy.sh >"$EVID/p2_4_ci_legacy_final.log" 2>&1; then
  grep -E "^\[legacy\] (PASS|RESULT)" "$EVID/p2_4_ci_legacy_final.log" | sed 's/^/  /'
else
  echo "[final] FAILED legacy job" >&2; tail -30 "$EVID/p2_4_ci_legacy_final.log" >&2; rc=1
fi

if [ "$rc" -eq 0 ]; then
  echo "[final] RESULT: PASS"
else
  echo "[final] RESULT: FAILED" >&2
fi
exit "$rc"
