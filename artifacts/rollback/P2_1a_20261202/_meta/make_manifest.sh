#!/usr/bin/env bash
#
# P2-1a（49c §2，方案 B1）回滚基线：生成 SHA256SUMS + FILELIST.tsv。
#
# 用法：bash artifacts/rollback/P2_1a_20261202/_meta/make_manifest.sh
#
# 注意：循环内不要用 `sha256sum ... | awk`（MSYS 下该管道会吞掉循环 stdin，
#       导致只处理第一条）；用参数展开取哈希。
#
set -uo pipefail
BASE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$BASE" || exit 1

printf 'path\tbytes\tmtime\tsha256\n' >FILELIST.tsv
: >SHA256SUMS
count=0
while IFS= read -r path; do
  rel="${path#files/}"
  bytes=$(stat -c '%s' "$path")
  mtime=$(date -r "$path" '+%Y-%m-%d %H:%M:%S')
  line=$(sha256sum "$path")
  sha="${line%% *}"
  printf '%s\t%s\t%s\t%s\n' "$rel" "$bytes" "$mtime" "$sha" >>FILELIST.tsv
  printf '%s  %s\n' "$sha" "$path" >>SHA256SUMS
  count=$((count + 1))
done < <(find files -type f | sort)

echo "[manifest] FILELIST.tsv: $count 条"
echo "[manifest] SHA256SUMS:  $(wc -l <SHA256SUMS) 条"
sha256sum -c SHA256SUMS >/dev/null && echo "[manifest] 自校验 OK"
