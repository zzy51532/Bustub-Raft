#!/usr/bin/env bash
# P2-5b：ci.sh --quick 第二次验收（先清掉并发 build 损坏的 libbustub.a，等 build 空闲再跑）。
# 背景：第一次 quick 在 build 阶段失败 `libbustub.a: file truncated`——P2-3 S0 报告 09:33 前后
# 两个 build 并发导致归档损坏；本脚本删除该归档后由单一 ninja 重新归档/链接，再跑完整 quick。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
EV="$ROOT/artifacts/rollback/P2_5b_20261202/_meta/evidence"

echo "== 等待 build 空闲（最多 60s） ==" | tee "$EV/ci_quick_build_recovery.log"
for i in $(seq 1 30); do
  busy=$(ps -eo args | grep -E 'ninja|cc1plus|ld\.bfd' | grep -v grep | wc -l)
  if [ "$busy" -eq 0 ]; then break; fi
  sleep 2
done
ps -eo pid,etime,args | grep -E 'ninja|cc1plus|ld\.bfd' | grep -v grep | head -5 | tee -a "$EV/ci_quick_build_recovery.log" || true

echo "== 删除可能损坏的 libbustub.a（对象文件保留，由 ninja 重新归档） ==" | tee -a "$EV/ci_quick_build_recovery.log"
ls -l build-linux/lib/libbustub.a 2>/dev/null | tee -a "$EV/ci_quick_build_recovery.log" || true
rm -f build-linux/lib/libbustub.a
echo "removed: $( [ -e build-linux/lib/libbustub.a ] && echo NO || echo YES )" | tee -a "$EV/ci_quick_build_recovery.log"

{
  echo "=== P2-5b ci.sh --quick (attempt2 after archive recovery) ==="
  echo "start: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "ci.sh sha256: $(sha256sum scripts/linux/ci.sh | awk '{print $1}')"
} | tee "$EV/ci_quick_meta_attempt2.txt"

set +e
bash scripts/linux/ci.sh --quick 2>&1 | tee "$EV/ci_quick_after_format_attempt2.log"
rc=${PIPESTATUS[0]}
set -e
{
  echo
  echo "end: $(date '+%Y-%m-%d %H:%M:%S %z')"
  echo "CI_RC=$rc"
} | tee -a "$EV/ci_quick_after_format_attempt2.log"
exit "$rc"
