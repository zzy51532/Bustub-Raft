#!/usr/bin/env bash
# P1-S0b 证据脚本（只读）：复刻 scripts/linux/format_check.sh 的 ratchet 选择逻辑，
# 输出当前 format 状态（基线计数 / 既有红文件清单 / --all 红文件数），不写任何文件。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"
BASELINE="scripts/linux/format_baseline.txt"
[ -x "$CF" ] || { echo "FAILED: clang-format not found"; exit 2; }
[ -f "$BASELINE" ] || { echo "FAILED: baseline missing"; exit 2; }

shopt -s nullglob globstar
scope_patterns=(
  src/replication/**/*.cpp
  src/include/replication/**/*.h
  src/bustub_replica/**/*.cpp
  src/include/bustub_replica/**/*.h
  test/replica/**/*.cpp
  test/recovery/**/*.cpp
  test/support/**/*.cpp
  test/support/**/*.h
)
mapfile -t SCOPE < <(printf '%s\n' "${scope_patterns[@]}" | sort -u)

declare -A BASE_KIND=() BASE_HASH=()
base_debt=0 base_clean=0
while read -r kind hash path; do
  [ -z "${kind:-}" ] && continue
  case "$kind" in
    \#*) continue ;;
    clean|debt)
      BASE_KIND["$path"]="$kind"; BASE_HASH["$path"]="$hash"
      if [ "$kind" = debt ]; then base_debt=$((base_debt+1)); else base_clean=$((base_clean+1)); fi
      ;;
  esac
done <"$BASELINE"

sha_of() { sha256sum -- "$1" | awk '{print $1}'; }

echo "== format state @ $(date -Iseconds)"
echo "clang-format: $("$CF" --version)"
echo "scope_files: ${#SCOPE[@]}"
echo "baseline: debt=${base_debt} clean=${base_clean} total=$((base_debt+base_clean))"
echo

# 1) 基线条目 hash 与工作区不一致（--update-baseline 会重写这些行）
echo "== baseline hash drift (--update-baseline would rewrite these lines)"
hash_drift=0
for f in "${SCOPE[@]}"; do
  k="${BASE_KIND[$f]:-}"
  [ -n "$k" ] || continue
  cur=$(sha_of "$f")
  if [ "$cur" != "${BASE_HASH[$f]}" ]; then
    echo "DRIFT $k $f"
    hash_drift=$((hash_drift+1))
  fi
done
echo "hash_drift=$hash_drift"
echo

# 2) ratchet 模式红文件（clean 全检 + 内容已变的 debt 全检 + 基线外新文件全检）
echo "== ratchet-mode violations"
ratchet_red=0
for f in "${SCOPE[@]}"; do
  k="${BASE_KIND[$f]:-}"
  check=0 reason=""
  if [ -z "$k" ]; then check=1; reason="new"; 
  elif [ "$k" = clean ]; then check=1; reason="clean";
  elif [ "$(sha_of "$f")" != "${BASE_HASH[$f]}" ]; then check=1; reason="changed-debt"; fi
  [ "$check" -eq 1 ] || continue
  if ! "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then
    echo "RED[$reason] $f"
    ratchet_red=$((ratchet_red+1))
  fi
done
echo "ratchet_red=$ratchet_red"
echo

# 3) --all 严格模式红文件数（仅计数 + 说明）
echo "== --all strict violations (count only)"
all_red=0
for f in "${SCOPE[@]}"; do
  if ! "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then
    all_red=$((all_red+1))
  fi
done
echo "all_red=$all_red"
