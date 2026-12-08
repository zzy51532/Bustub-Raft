#!/usr/bin/env bash
# P2-5b：ci.sh --quick 验收（format 阶段应绿；其它阶段应 ok）。WSL 内执行。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P2_5b_20261202/_meta/evidence"

{
  echo "=== P2-5b ci.sh --quick ==="
  echo "start: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "ci.sh sha256: $(sha256sum scripts/linux/ci.sh | awk '{print $1}') bytes=$(wc -c <scripts/linux/ci.sh)"
  echo "HEAD n/a (repo has no git)"
} | tee "$EV/ci_quick_meta.txt"

set +e
bash scripts/linux/ci.sh --quick 2>&1 | tee "$EV/ci_quick_after_format.log"
rc=${PIPESTATUS[0]}
set -e
{
  echo
  echo "end: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "CI_RC=$rc"
} | tee -a "$EV/ci_quick_after_format.log"
exit "$rc"
