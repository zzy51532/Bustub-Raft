#!/usr/bin/env bash
# P1-S9：Linux/WSL 全量 CI（49b §4.10 / 65 target / 19 阶段），证据落盘。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P1_S8S9_20261202/_meta/evidence"
mkdir -p "$EV"
start=$(date +%s)
echo "[s9_linux_ci] start $(date '+%F %T %Z') root=$ROOT"
bash scripts/linux/ci.sh >"$EV/linux_ci_full.log" 2>&1
rc=$?
end=$(date +%s)
{
  echo "ci_rc=$rc"
  echo "duration_s=$((end - start))"
  echo "start=$start end=$end"
  echo "finished=$(date '+%F %T %Z')"
} | tee "$EV/linux_ci_full.rc.txt"
sed -n '/===== CI summary =====/,$p' "$EV/linux_ci_full.log" >"$EV/linux_ci_full_summary.txt" || true
tail -40 "$EV/linux_ci_full_summary.txt"
exit "$rc"
