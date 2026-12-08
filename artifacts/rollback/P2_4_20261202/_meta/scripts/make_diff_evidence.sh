#!/usr/bin/env bash
# P2-4：生成"改动前基线 vs 当前工作区"的逐文件 unified diff 证据 + 变更统计表。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../../.." && pwd)"
BASE="$ROOT/artifacts/rollback/P2_4_20261202"
cd "$ROOT" || exit 1
DIFFDIR="$BASE/_meta/evidence/diffs"
mkdir -p "$DIFFDIR"
rm -f "$DIFFDIR"/*.diff
OUT="$BASE/_meta/evidence/changed_vs_baseline.tsv"
echo -e "path\tadd\tremove\thunks\tstatus" >"$OUT"

added=0
removed=0
changed=0
while IFS=$'\t' read -r path _bytes _mtime _sha; do
  [[ "$path" == "path" || -z "$path" ]] && continue
  before="$BASE/files/$path"
  now="$ROOT/$path"
  if [ ! -f "$now" ]; then
    echo -e "$path\t0\t0\t0\tmissing-in-worktree" >>"$OUT"
    continue
  fi
  if cmp -s "$before" "$now"; then
    echo -e "$path\t0\t0\t0\tunchanged" >>"$OUT"
    continue
  fi
  name=$(echo "$path" | tr '/' '_')
  diff -u "$before" "$now" >"$DIFFDIR/${name}.diff" || true
  a=$(grep -c '^+' "$DIFFDIR/${name}.diff" || true)
  r=$(grep -c '^-' "$DIFFDIR/${name}.diff" || true)
  h=$(grep -c '^@@' "$DIFFDIR/${name}.diff" || true)
  # 去掉 diff/+++ 头两行
  a=$((a > 0 ? a - 1 : 0))
  r=$((r > 0 ? r - 1 : 0))
  echo -e "$path\t$a\t$r\t$h\tchanged" >>"$OUT"
  changed=$((changed + 1))
done <"$BASE/FILELIST.tsv"

# P2-4 新增文件
for path in \
  "src/legacy/replication/replicated_wal.cpp" \
  "src/include/legacy/replication/replicated_wal.h" \
  "scripts/linux/build_nolegacy_check.sh" \
  "scripts/linux/ci_legacy.sh"; do
  if [ -f "$ROOT/$path" ]; then
    lines=$(wc -l <"$ROOT/$path")
    echo -e "$path\t$lines\t0\t0\tnew" >>"$OUT"
    added=$((added + 1))
  fi
done

echo "[diff] changed=$changed new=$added；统计表 $OUT"
