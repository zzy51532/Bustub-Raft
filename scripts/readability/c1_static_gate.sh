#!/usr/bin/env bash
#
# P2-5c（docs/整合/_drafts/49c_readability_p2.md §6.6）：方向一 C1 静态门禁的薄包装。
#
# 真正的检查逻辑在 scripts/readability/c1_static_gate.py（纯标准库、只读仓库）：
#   src/** 任何生产代码不得 include test/support/crash_point.h；
#   src/** 任何生产代码不得引用 crash_point 测试符号（crash_point::* / CrashPointId /
#   ParseCrashPoint / kCrashExitCode / bustub::replica::test 等）。
#   注释里的规则说明不算违规（48/49 文档与头文件注释里大量出现 "不 include crash_point.h"）。
#
# 用法（参数透传给 .py）：
#   bash scripts/readability/c1_static_gate.sh                  # 检查仓库 src/**（CI 使用）
#   bash scripts/readability/c1_static_gate.sh --root DIR       # 检查 DIR/src/**（夹具/自测）
#   bash scripts/readability/c1_static_gate.sh --self-test      # 自测（临时目录夹具，不写仓库）
#
# 退出码：0 = 通过；1 = 有违规；2 = 参数、python 或扫描错误。
# 依赖：python3（优先）；Windows 本机回退 python / py -3。不写仓库。
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1
PY_SCRIPT="$ROOT/scripts/readability/c1_static_gate.py"

if [ ! -f "$PY_SCRIPT" ]; then
  echo "[c1] FAILED：缺少检查脚本 $PY_SCRIPT" >&2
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
  echo "[c1] FAILED：未找到 python3/python/py（本门禁需要 Python 3.8+）" >&2
  exit 2
fi

exec "${PY[@]}" "$PY_SCRIPT" "$@"
