#!/usr/bin/env bash
#
# P2-5c 回滚脚本（把 P2-5c 改动的脚本/基线恢复为改前状态，并删除本批新增文件）。
#
# 用法（仓库根目录）：
#   bash artifacts/rollback/P2_5c_20261202/_meta/rollback.sh --dry-run   # 预演（只打印将做的动作）
#   bash artifacts/rollback/P2_5c_20261202/_meta/rollback.sh --yes       # 真正回滚
#
# 回滚面（与 setup_backup.sh 的备份面一一对应；不改 src/**）：
#   恢复 5 个既有文件：scripts/readability/code_shape_check.{py,sh}、
#     scripts/readability/code_shape_baseline.json、scripts/linux/ci.sh、
#     scripts/linux/format_baseline.txt；
#   删除 4 个新增文件：scripts/readability/c1_static_gate.{py,sh}、
#     scripts/readability/naming_check.{py,sh}、scripts/readability/naming_baseline.json
#     （共 5 个新增文件；同时清掉 __pycache__）。
set -uo pipefail

B="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "$B/../../.." && pwd)"
cd "$ROOT" || exit 1

MODE=""
case "${1:-}" in
  --yes) MODE=apply ;;
  --dry-run | "") MODE=dry ;;
  -h | --help) sed -n '2,20p' "$0"; exit 0 ;;
  *) echo "unknown argument: $1（用 --dry-run 或 --yes）" >&2; exit 2 ;;
esac

RESTORE=(
  scripts/readability/code_shape_check.py
  scripts/readability/code_shape_check.sh
  scripts/readability/code_shape_baseline.json
  scripts/linux/ci.sh
  scripts/linux/format_baseline.txt
)
DELETE=(
  scripts/readability/c1_static_gate.py
  scripts/readability/c1_static_gate.sh
  scripts/readability/naming_check.py
  scripts/readability/naming_check.sh
  scripts/readability/naming_baseline.json
)

echo "[rollback] 回滚点：$B（mode=$MODE）"

# 1) 备份完整性校验（防止拿坏备份回滚）
if ! ( cd "$B" && sha256sum -c SHA256SUMS --quiet ); then
  echo "[rollback] FAILED：回滚点 SHA256SUMS 校验失败" >&2
  exit 1
fi
echo "[rollback] 备份完整性：SHA256SUMS OK（$(wc -l <"$B/SHA256SUMS") 条）"

# 2) 恢复
for f in "${RESTORE[@]}"; do
  if [ ! -f "$B/files/$f" ]; then
    echo "[rollback] FAILED：缺少备份文件 $B/files/$f" >&2
    exit 1
  fi
  if [ "$MODE" = apply ]; then
    cp -p "$B/files/$f" "$f"
    echo "[rollback] 已恢复 $f"
  else
    echo "[rollback] 将恢复 $f"
  fi
done

# 3) 删除新增文件
for f in "${DELETE[@]}"; do
  if [ -e "$f" ]; then
    if [ "$MODE" = apply ]; then
      rm -f "$f"
      echo "[rollback] 已删除 $f"
    else
      echo "[rollback] 将删除 $f"
    fi
  else
    echo "[rollback] 不存在（跳过）$f"
  fi
done
if [ "$MODE" = apply ]; then
  rm -rf scripts/readability/__pycache__
  echo "[rollback] 已清理 scripts/readability/__pycache__"
fi

# 4) 核验：恢复后的文件哈希必须与备份一致
if [ "$MODE" = apply ]; then
  rc=0
  for f in "${RESTORE[@]}"; do
    want="$(sha256sum "$B/files/$f" | awk '{print $1}')"
    got="$(sha256sum "$f" | awk '{print $1}')"
    if [ "$want" = "$got" ]; then
      echo "[rollback] verify OK  $f  $got"
    else
      echo "[rollback] verify FAIL $f want=$want got=$got" >&2
      rc=1
    fi
  done
  for f in "${DELETE[@]}"; do
    [ -e "$f" ] && { echo "[rollback] verify FAIL：$f 仍存在" >&2; rc=1; }
  done
  if [ "$rc" -eq 0 ]; then
    echo "[rollback] PASS：P2-5c 改动已全部回滚（src/** 本批未改动）"
  else
    echo "[rollback] FAILED：回滚后核验不一致" >&2
  fi
  exit "$rc"
fi

echo "[rollback] 预演结束（未写仓库）；真正执行：bash $0 --yes"
