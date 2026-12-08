#!/usr/bin/env bash
#
# P2-0（49c §1.6）回滚脚本：把 14 个基线文件逐字节还原到仓库根。
#
# 用法：
#   bash artifacts/rollback/P2_B0_20261202/_meta/rollback.sh --yes
#
# 行为：
#   1) 校验本目录 files/ 副本与 SHA256SUMS（14/14）；
#   2) 按 FILELIST.tsv 的仓库相对路径 cp -p 还原（保留 mtime）；
#   3) 校验仓库内 14 文件 sha256 == SHA256SUMS；
#   4) 提示：P2-0 只改空白/行尾，还原后无需改 CMake 逻辑；如果曾跑过
#      clang-format 造成的行尾差异，还原即恢复；建议再跑
#      bash scripts/linux/format_check.sh --files <8 文件> 确认债务状态回到基线。
#
# 退出码：0 = 还原成功；1 = 校验失败/参数错误；2 = 用法错误。
set -uo pipefail

BASE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "$BASE/../../.." && pwd)"

if [[ "${1:-}" != "--yes" ]]; then
  echo "用法：bash $0 --yes" >&2
  exit 2
fi
if [[ "$(basename "$BASE")" != "P2_B0_20261202" ]]; then
  echo "[rollback] 目录名异常：$BASE" >&2
  exit 1
fi

cd "$BASE" || exit 1
if ! sha256sum -c SHA256SUMS >/tmp/p2_b0_rollback_verify_before.log 2>&1; then
  echo "[rollback] 基线副本校验失败：见 /tmp/p2_b0_rollback_verify_before.log" >&2
  exit 1
fi
echo "[rollback] 基线副本校验 OK（$(grep -c ': OK' /tmp/p2_b0_rollback_verify_before.log) 个文件）"

restored=0
while IFS=$'\t' read -r path _bytes _mtime _sha; do
  [[ "$path" == "path" || -z "$path" ]] && continue
  src="$BASE/files/$path"
  dst="$ROOT/$path"
  if [[ ! -f "$src" ]]; then
    echo "[rollback] 缺少副本：$src" >&2
    exit 1
  fi
  mkdir -p "$(dirname "$dst")"
  cp -p "$src" "$dst" || exit 1
  restored=$((restored + 1))
done <FILELIST.tsv
echo "[rollback] 已还原 $restored 个文件到 $ROOT"

# 还原后校验仓库内文件与基线副本 sha256 一致
rc=0
while IFS=$'\t' read -r path _bytes _mtime sha; do
  [[ "$path" == "path" || -z "$path" ]] && continue
  actual=$(sha256sum "$ROOT/$path" | awk '{print $1}')
  if [[ "$actual" != "$sha" ]]; then
    echo "[rollback] 还原后哈希不符：$path" >&2
    rc=1
  fi
done <FILELIST.tsv
if [[ "$rc" -ne 0 ]]; then
  echo "[rollback] FAILED" >&2
  exit 1
fi
echo "[rollback] 还原后 14/14 sha256 校验 OK（P2-0 基线已恢复）"
echo "[rollback] 建议：bash scripts/linux/format_check.sh --files <8 个文件> 应退出 1（debt 回归），且 git 不在本仓、无需 commit。"
exit 0
