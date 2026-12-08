#!/usr/bin/env bash
# P2-4：scope 新增 src/legacy/** 后重建 format ratchet 基线，并验证门禁。
# 预期：旧 2 条 legacy 路径被新路径替换；4 个被还账的 legacy 测试 debt→clean；
#       其余条目保持不变（debt 只减不增）。证据写入 _meta/evidence/format/。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
cd "$ROOT" || exit 1
export PATH="$HOME/.local/opt/clang-format-19.1.5/bin:$PATH"

EVID="$ROOT/artifacts/rollback/P2_4_20261202/_meta/evidence/format"
mkdir -p "$EVID"
cp -p scripts/linux/format_baseline.txt "$EVID/format_baseline.before.txt"

count_kinds() {
  awk '{print $1}' scripts/linux/format_baseline.txt | grep -c "^clean$"
  awk '{print $1}' scripts/linux/format_baseline.txt | grep -c "^debt$"
}
read -r clean_before debt_before < <(count_kinds | paste -sd' ' -)
echo "[format-baseline] before: clean=${clean_before} debt=${debt_before}"

bash scripts/linux/format_check.sh --update-baseline >"$EVID/update_baseline.log" 2>&1 || {
  echo "[format-baseline] FAILED: update-baseline" >&2
  cat "$EVID/update_baseline.log" >&2
  exit 1
}
cp -p scripts/linux/format_baseline.txt "$EVID/format_baseline.after.txt"
read -r clean_after debt_after < <(count_kinds | paste -sd' ' -)
echo "[format-baseline] after : clean=${clean_after} debt=${debt_after}"
echo "[format-baseline] $(tail -1 "$EVID/update_baseline.log")"

if [ "$debt_after" -gt "$debt_before" ]; then
  echo "[format-baseline] FAILED: debt 增加（ratchet 变宽）" >&2
  exit 1
fi
echo "[format-baseline] PASS: debt ${debt_before} -> ${debt_after}（只减不增）"

echo "[format-baseline] == verify format gate (ratchet) =="
bash scripts/linux/format_check.sh >"$EVID/format_gate.after.log" 2>&1 || {
  echo "[format-baseline] FAILED: format gate" >&2
  tail -20 "$EVID/format_gate.after.log" >&2
  exit 1
}
tail -1 "$EVID/format_gate.after.log"
echo "[format-baseline] RESULT: PASS"
