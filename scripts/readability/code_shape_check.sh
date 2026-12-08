#!/usr/bin/env bash
#
# P2-5a（docs/整合/49 §6）：复制/副本层代码形状门禁的薄包装。
#
# 真正的检查逻辑在 scripts/readability/code_shape_check.py（纯标准库、只读仓库）：
#   函数 <= 120 行 / 嵌套 <= 3 / 文件 <= 1000 行（新/改动文件硬失败）；
#   std::string *error 与 TODO 只提示不阻断；
#   存量债务按 scripts/readability/code_shape_baseline.json ratchet（只卡新增/变差）。
#
# 用法（参数透传给 .py）：
#   bash scripts/readability/code_shape_check.sh --check           # CI/提交前（默认模式）
#   bash scripts/readability/code_shape_check.sh --report          # 只读报告，不失败
#   bash scripts/readability/code_shape_check.sh --files FILE...   # 只查指定文件
#   bash scripts/readability/code_shape_check.sh --update-baseline # 维护者重建基线（只减不增）
#   bash scripts/readability/code_shape_check.sh --self-test       # 自测（不写仓库）
#
# 退出码：0 = 通过/报告完成；1 = 有阻断违规；2 = 参数、基线、python 或扫描错误。
# 依赖：python3（优先）；Windows 本机回退 python / py -3。与 format_check.sh 一样不写仓库。
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1
PY_SCRIPT="$ROOT/scripts/readability/code_shape_check.py"

if [ ! -f "$PY_SCRIPT" ]; then
  echo "[shape] FAILED：缺少检查脚本 $PY_SCRIPT" >&2
  exit 2
fi

PY=()
if command -v python3 >/dev/null 2>&1; then
  PY=(python3)
elif command -v python >/dev/null 2>&1; then
  PY=(python)
elif command -v py >/dev/null 2>&1; then
  PY=(py -3)
else
  echo "[shape] FAILED：未找到 python3/python/py（本门禁需要 Python 3.8+）" >&2
  exit 2
fi

exec "${PY[@]}" "$PY_SCRIPT" "$@"
