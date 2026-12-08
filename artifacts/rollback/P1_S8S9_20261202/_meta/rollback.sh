#!/usr/bin/env bash
# P1-S8/S9 回滚：还原 12 个文件 + 删除 S9 新增的 50 报告；打印 reconfigure 提示。
# 用法：bash artifacts/rollback/P1_S8S9_20261202/_meta/rollback.sh [--yes]
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROLL="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$ROLL/../../.." && pwd)"
cd "$ROOT" || exit 1

if [ "${1:-}" != "--yes" ]; then
  echo "回滚会把下列文件恢复为 P1-S7 after 基线（S8/S9 前）："
  sed 's/^/  /' "$ROLL/FILELIST.tsv"
  echo "并删除（S9 新增）：docs/整合/50_P1代码拆分完成报告.md"
  echo "确认执行：bash $0 --yes"
  exit 0
fi

echo "== 还原文件 =="
rc=0
while IFS= read -r rel; do
  [ -z "$rel" ] && continue
  src="$ROLL/files/$rel"
  if [ ! -f "$src" ]; then
    echo "  MISSING 基线副本：$rel"; rc=1; continue
  fi
  mkdir -p "$(dirname "$rel")"
  cp -p "$src" "$rel" && echo "  restored $rel"
done <"$ROLL/FILELIST.tsv"

echo "== 删除 S9 新增报告 =="
rm -f "docs/整合/50_P1代码拆分完成报告.md" && echo "  removed docs/整合/50_P1代码拆分完成报告.md"

echo "== 校验 SHA256SUMS =="
if (cd "$ROLL/files" && sha256sum -c <(sed 's| \./| |' "$ROLL/SHA256SUMS") >/tmp/p1_s8s9_rollback_check.log 2>&1); then
  echo "  sha256sum -c OK（$(grep -c ': OK$' /tmp/p1_s8s9_rollback_check.log)/$(wc -l <"$ROLL/FILELIST.tsv")）"
  tail -2 /tmp/p1_s8s9_rollback_check.log | sed 's/^/  /'
else
  echo "  sha256sum -c FAILED（见 /tmp/p1_s8s9_rollback_check.log）"
  tail -5 /tmp/p1_s8s9_rollback_check.log | sed 's/^/  /'
  rc=1
fi

echo
echo "== 下一步（必须）：CMake 源列表/注释已回退，reconfigure 后再构建 =="
echo "  cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo"
echo "  cmake --build build-linux -j\"\$(nproc)\" --target replicationd raftctl bustub-replica"
echo "  bash scripts/linux/ci.sh --quick"
exit "$rc"
