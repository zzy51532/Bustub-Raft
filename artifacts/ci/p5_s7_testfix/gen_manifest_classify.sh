#!/usr/bin/env bash
# 相对 S7 源码清单的变化分类（changed / added / removed），修正路径列解析。
set -uo pipefail
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/p5_s7_testfix"
S7="$ROOT/artifacts/ci/p5_s7/source_manifest_final.sha256"
NOW="$ART/source_manifest_postfix.sha256"
cd "$ROOT" || exit 1

paths_of() { sed -E 's/^[0-9a-f]{64}  //' "$1" | LC_ALL=C sort -u; }
hash_of() { grep -F "  $2" "$1" | head -1 | cut -d' ' -f1; }

paths_of "$S7" >/tmp/p5_s7_paths.txt
paths_of "$NOW" >/tmp/p5_now_paths.txt
comm -12 /tmp/p5_s7_paths.txt /tmp/p5_now_paths.txt >/tmp/p5_common_paths.txt
comm -23 /tmp/p5_s7_paths.txt /tmp/p5_now_paths.txt >/tmp/p5_removed_paths.txt
comm -13 /tmp/p5_s7_paths.txt /tmp/p5_now_paths.txt >/tmp/p5_added_paths.txt

{
  echo "# 相对 S7 source_manifest_final.sha256 的变化分类"
  echo "# S7 final manifest: $(sha256sum "$S7" | cut -d' ' -f1)  files=$(wc -l <"$S7")"
  echo "# postfix manifest:  $(sha256sum "$NOW" | cut -d' ' -f1)  files=$(wc -l <"$NOW")"
  echo
  echo "## changed（同路径、内容变化）"
  while read -r p; do
    old=$(hash_of "$S7" "$p")
    new=$(hash_of "$NOW" "$p")
    if [ "$old" != "$new" ]; then
      echo "- $p"
      echo "    S7:  $old"
      echo "    now: $new"
    fi
  done </tmp/p5_common_paths.txt
  echo
  echo "## added（相对 S7 新增）"
  sed 's/^/- /' /tmp/p5_added_paths.txt
  echo
  echo "## removed（相对 S7 缺失）"
  sed 's/^/- /' /tmp/p5_removed_paths.txt
} >"$ART/manifest_change_classification.md"
cat "$ART/manifest_change_classification.md"
