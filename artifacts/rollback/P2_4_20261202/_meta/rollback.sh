#!/usr/bin/env bash
#
# P2-4（49c §5）回滚脚本：把 32 个基线文件逐字节还原到仓库根。
#
# 用法：
#   bash artifacts/rollback/P2_4_20261202/_meta/rollback.sh --yes
#
# 行为：
#   1) 校验本目录 files/ 副本与 SHA256SUMS（32/32）；
#   2) 按 FILELIST.tsv 的仓库相对路径 cp -p 还原（保留 mtime）；
#   3) 校验仓库内 31 文件 sha256 == SHA256SUMS；
#   4) 额外清理 P2-4 新增的目录/文件（仅当为空时才删目录）：
#        - src/legacy/replication/、src/include/legacy/replication/
#        - scripts/linux/build_nolegacy_check.sh、scripts/linux/ci_legacy.sh
#   5) 提示：还原后默认 `BUSTUB_ENABLE_LEGACY_REPLICATION` 开关消失（根 CMakeLists 复原），
#      需要重新 configure 才能回到旧构建面。
#
# 退出码：0 = 还原成功；1 = 校验失败/参数错误；2 = 用法错误。
set -uo pipefail

BASE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "$BASE/../../.." && pwd)"

if [[ "${1:-}" != "--yes" ]]; then
  echo "用法：bash $0 --yes" >&2
  exit 2
fi
if [[ "$(basename "$BASE")" != "P2_4_20261202" ]]; then
  echo "[rollback] 目录名异常：$BASE" >&2
  exit 1
fi

cd "$BASE" || exit 1
if ! sha256sum -c SHA256SUMS >/tmp/p2_4_rollback_verify_before.log 2>&1; then
  echo "[rollback] 基线副本校验失败：见 /tmp/p2_4_rollback_verify_before.log" >&2
  exit 1
fi
echo "[rollback] 基线副本校验 OK（$(grep -c ': OK' /tmp/p2_4_rollback_verify_before.log) 个文件）"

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

# P2-4 新增文件/目录：先删新增文件，再删（可能已空的）迁移目录
for extra in \
  "src/legacy/replication/replicated_wal.cpp" \
  "src/legacy/replication/replicated_wal.h" \
  "src/include/legacy/replication/replicated_wal.h" \
  "scripts/linux/build_nolegacy_check.sh" \
  "scripts/linux/ci_legacy.sh"; do
  if [[ -f "$ROOT/$extra" ]]; then
    rm -f "$ROOT/$extra"
    echo "[rollback] 已删除 P2-4 新增文件：$extra"
  fi
done
for dir in "src/legacy/replication" "src/include/legacy/replication" "src/legacy" "src/include/legacy"; do
  if [[ -d "$ROOT/$dir" ]] && [[ -z "$(ls -A "$ROOT/$dir" 2>/dev/null)" ]]; then
    rmdir "$ROOT/$dir"
    echo "[rollback] 已删除空目录：$dir"
  fi
done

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
echo "[rollback] 还原后 32/32 sha256 校验 OK（P2-4 基线已恢复）"
echo "[rollback] 建议：files/ 里顶层的旧路径 src/replication/replicated_wal.* 已在 FILELIST 中，"
echo "[rollback]       还原后需重新 cmake configure（例如 rm -rf build-nolegacy 后重配 build-linux）。"
exit 0
