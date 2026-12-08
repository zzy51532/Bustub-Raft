#!/usr/bin/env bash
# 诊断 format ratchet 当前状态：基线覆盖、内容漂移、clang-format 实际失败清单。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"
BASELINE="scripts/linux/format_baseline.txt"

echo "== clang-format =="; "$CF" --version
echo
echo "== 基线统计 =="
awk '!/^#/ && NF{print $1}' "$BASELINE" | sort | uniq -c
echo "total: $(grep -cvE '^#|^$' "$BASELINE")"

shopt -s nullglob globstar
SCOPE=(src/replication/**/*.cpp src/include/replication/**/*.h src/bustub_replica/**/*.cpp src/include/bustub_replica/**/*.h test/replica/**/*.cpp test/recovery/**/*.cpp test/support/**/*.cpp test/support/**/*.h)
declare -A KIND=() HASH=()
while read -r kind hash path; do
  [ -z "${kind:-}" ] && continue
  case "$kind" in \#*) continue ;; esac
  KIND["$path"]="$kind"; HASH["$path"]="$hash"
done <"$BASELINE"

missing=() changed=() cleanfail=()
for f in "${SCOPE[@]}"; do
  cur=$(sha256sum -- "$f" | awk '{print $1}')
  if [ -z "${KIND[$f]:-}" ]; then
    missing+=("$f")
    if "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then st=CLEAN; else st=DIRTY; fi
    printf 'NEW     %-6s %s\n' "$st" "$f"
  elif [ "${KIND[$f]}" = "debt" ] && [ "$cur" != "${HASH[$f]}" ]; then
    changed+=("$f")
    if "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then st=CLEAN; else st=DIRTY; fi
    printf 'CHANGED-debt %-6s %s\n' "$st" "$f"
  elif [ "${KIND[$f]}" = "clean" ]; then
    if ! "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then
      cleanfail+=("$f"); printf 'CLEAN-REGRESS   %s\n' "$f"
    fi
  fi
done
echo
echo "new(基线外)=${#missing[@]}  changed-debt(内容变了)=${#changed[@]}  clean 回退=${#cleanfail[@]}"
