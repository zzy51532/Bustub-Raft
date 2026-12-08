#!/usr/bin/env bash
# P0-4 after 基线独立校验（WSL/Linux，GNU diff + coreutils sha256sum）。
#
# 做两件事并把实测输出写进 `_meta/`：
#   A) `sha256sum -c SHA256SUMS`（66/108 行逐文件校验）
#   B) 恢复 dry-run：`files/` 按相对路径复制到临时目录（模拟仓库根），再
#      - `diff -r -q files <tmp>` 目录级比较；
#      - 在临时树内用去掉 `files/` 前缀的 SHA256SUMS 再 `sha256sum -c`。
#
# 只读仓库源码；只写本基线目录 `_meta/` 与 /tmp。
# 用法（仓库根）：
#   wsl -d Ubuntu -- bash -lc 'cd /mnt/c/.../bustub-master && bash artifacts/rollback/p0_after_20261129/_meta/verify_after_baseline.sh'
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
R="$(cd "$HERE/.." && pwd)"
cd "$R" || exit 2

{
  echo "== A) sha256sum -c SHA256SUMS（基线目录内） =="
  echo "\$ cd artifacts/rollback/p0_after_20261129 && sha256sum -c SHA256SUMS"
  sha256sum -c SHA256SUMS > /tmp/p0_after_sha256sum_c.log 2>&1
  rc=$?
  echo "sha256sum_c_rc=$rc OK=$(grep -c ': OK$' /tmp/p0_after_sha256sum_c.log) FAILED=$(grep -c ': FAILED' /tmp/p0_after_sha256sum_c.log)"
  grep -v ': OK$' /tmp/p0_after_sha256sum_c.log | head -20
} > "$HERE/sha256sum_c.log" 2>&1

{
  echo "== B) 恢复 dry-run（files/ -> 临时目录，GNU cp/diff/sha256sum） =="
  W=$(mktemp -d /tmp/p0_after_restore.XXXXXX)
  echo "\$ cp -a files/. \$TMP/repo/   # 恢复 = files/ 按相对路径覆盖仓库根"
  mkdir -p "$W/repo"
  cp -a files/. "$W/repo/"
  echo "\$ diff -r -q files \$TMP/repo"
  diff -r -q files "$W/repo"
  echo "diff_rc=$?"
  echo "\$ (cd \$TMP/repo && sha256sum -c <SHA256SUMS with files/ prefix stripped>)"
  sed 's#  files/#  #' SHA256SUMS > "$W/rel.sums"
  ( cd "$W/repo" && sha256sum -c "$W/rel.sums" > "$W/restore.log" 2>&1 )
  echo "restore_sha256sum_c_rc=$? OK=$(grep -c ': OK$' "$W/restore.log") FAILED=$(grep -c ': FAILED' "$W/restore.log")"
  echo "restore_tree_files=$(find "$W/repo" -type f | wc -l)"
  echo "restore_tree_bytes=$(du -sb "$W/repo" | awk '{print $1}')"
  rm -rf "$W"
} > "$HERE/restore_dryrun_shell.log" 2>&1

{
  echo "== C) GNU diff -r -q（files/ vs 临时恢复树；权威目录级复核） =="
  W2=$(mktemp -d /tmp/p0_after_tree_diff.XXXXXX)
  mkdir -p "$W2/repo"
  cp -a files/. "$W2/repo/"
  echo "\$ diff -r -q files \$TMP/repo"
  diff -r -q files "$W2/repo"
  echo "diff_rc=$?"
  echo "restore_tree_files=$(find "$W2/repo" -type f | wc -l)"
  rm -rf "$W2"
} > "$HERE/dryrun_tree_diff_gnu.log" 2>&1

cat "$HERE/sha256sum_c.log"
echo
cat "$HERE/restore_dryrun_shell.log"
echo
cat "$HERE/dryrun_tree_diff_gnu.log"
