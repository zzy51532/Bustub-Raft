#!/usr/bin/env bash
# T5 文档检查：链接 / 代码围栏 / 符号引用。
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"
python3 scripts/lint_docs.py "$@"
