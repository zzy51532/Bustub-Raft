#!/usr/bin/env python3
"""文档静态检查（T5）：链接、代码围栏、源码符号引用。

只做“确定会坏”的检查，不追求格式洁癖：
  1) Markdown 相对链接/图片目标存在（跳过 http/#/mailto）；
  2) fenced code block（```）成对；
  3) `Func@123` / `Class::Func@123` 形式的符号在 src/include/src/tools 源码里存在。

用法：
  python3 scripts/lint_docs.py            # 默认检查 docs/
  python3 scripts/lint_docs.py --docs docs --root .
退出码：0 = 通过；1 = 有错误。
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys

LINK_RE = re.compile(r"!?\[[^\]]*\]\(([^)\s]+)(?:\s+\"[^\"]*\")?\)")
SYMBOL_RE = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*(?:::[A-Za-z_][A-Za-z0-9_]*)?)@(\d{1,6})\b")
INLINE_CODE_RE = re.compile(r"`[^`]*`")


def strip_inline_code(line: str) -> str:
    return INLINE_CODE_RE.sub("", line)


def collect_symbols(source_root: pathlib.Path):
    """返回 (所有源码文本, 符号集合, 文件行数表)。符号集合用词边界匹配。"""
    texts: list[str] = []
    symbol_set: set[str] = set()
    word_re = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
    line_counts: dict[str, int] = {}
    for base in (source_root / "src", source_root / "tools", source_root / "test"):
        if not base.exists():
            continue
        for path in base.rglob("*"):
            if path.suffix not in (".h", ".hpp", ".cpp", ".cc"):
                continue
            try:
                text = path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            texts.append(text)
            symbol_set.update(word_re.findall(text))
            line_counts[str(path)] = text.count("\n") + 1
    return "\n".join(texts), symbol_set, line_counts


def check_file(path: pathlib.Path, docs_root: pathlib.Path, symbols: set[str] | None, errors: list[str]):
    text = path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    fence_count = 0
    in_fence = False
    rel = path.relative_to(docs_root.parent) if docs_root.parent in path.parents else path

    for lineno, raw in enumerate(lines, 1):
        stripped = raw.strip()
        if stripped.startswith("```"):
            fence_count += 1
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        line = strip_inline_code(raw)

        for target in LINK_RE.findall(line):
            if target.startswith(("http://", "https://", "mailto:", "#")):
                continue
            target = target.split("#", 1)[0]
            if not target:
                continue
            resolved = (path.parent / target).resolve()
            if not resolved.exists():
                errors.append(f"{rel}:{lineno}: 链接目标不存在: {target}")

        if symbols is not None:
            for name, line_no in SYMBOL_RE.findall(line):
                if name in {"http", "https"}:
                    continue
                short = name.split("::")[-1]
                if short not in symbols:
                    errors.append(f"{rel}:{lineno}: 符号不存在: {name}（{short}）")
                # 行号可能漂移，这里只提示明显越界的情况无法精确判断，先跳过。

    if fence_count % 2 != 0:
        errors.append(f"{rel}: 代码围栏不成对（``` 出现 {fence_count} 次）")


def main() -> int:
    parser = argparse.ArgumentParser(description="Lint Markdown docs for links, fences and symbol refs")
    parser.add_argument("--docs", default="docs", help="文档目录（默认 docs）")
    parser.add_argument("--root", default=".", help="仓库根目录（默认当前目录）")
    parser.add_argument("--no-symbols", action="store_true", help="只检查链接/围栏")
    args = parser.parse_args()

    root = pathlib.Path(args.root).resolve()
    docs_root = (root / args.docs).resolve()
    if not docs_root.exists():
        print(f"[docs-lint] 文档目录不存在: {docs_root}", file=sys.stderr)
        return 2

    symbols = None
    if not args.no_symbols:
        _, symbols, _ = collect_symbols(root)

    errors: list[str] = []
    files = sorted(docs_root.rglob("*.md"))
    for path in files:
        check_file(path, docs_root, symbols, errors)

    if errors:
        for item in errors:
            print(f"[docs-lint] {item}", file=sys.stderr)
        print(f"[docs-lint] 失败：{len(errors)} 个问题 / {len(files)} 个文件", file=sys.stderr)
        return 1
    print(f"[docs-lint] ok：{len(files)} 个文件，链接/围栏/符号引用通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
