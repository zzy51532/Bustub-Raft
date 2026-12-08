#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S7 只读结构分析：列出 raft_node.cpp 的 RaftNode 定义、段横幅与空行边界。

用于确定机械搬移的固定行范围（脚本不改任何文件）。
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
TARGET = ROOT / "src/replication/raft_node.cpp"

DEF_RE = re.compile(r"(?m)^(?:(?:auto|void) )?RaftNode::(~?\w+)\(")


def brace_block(text: str, open_idx: int) -> tuple[int, int]:
    depth, i, n = 0, open_idx, len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            q, i = c, i + 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == q:
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] in "/*":
            if text[i + 1] == "/":
                j = text.find("\n", i + 2)
                i = n if j < 0 else j + 1
            else:
                j = text.find("*/", i + 2)
                i = n if j < 0 else j + 2
            continue
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return open_idx, i
        i += 1
    raise AssertionError("大括号未闭合")


def line_of(text: str, index: int) -> int:
    return text.count("\n", 0, index) + 1


def main() -> int:
    text = TARGET.read_bytes().decode("utf-8")
    lines = text.splitlines(keepends=True)
    print(f"file = {TARGET}")
    print(f"lines = {len(lines)}  bytes = {len(text.encode('utf-8'))}")
    print()
    print("== 定义（1-based 行号，右花括号所在行） ==")
    defs = []
    for m in DEF_RE.finditer(text):
        open_idx = text.find("{", m.start())
        _, close = brace_block(text, open_idx)
        name = m.group(1)
        s, e = line_of(text, m.start()), line_of(text, close)
        body = text[m.start():close + 1]
        defs.append((name, s, e))
        print(f"{name:28s} {s:4d}-{e:4d}  lines={e - s + 1:3d}  tokens={len(body.split())}")
    print()
    print(f"定义总数 = {len(defs)}")
    print()
    print("== 段横幅 / 空行边界（含定义前后 2 行） ==")
    marks = sorted({d[1] for d in defs} | {d[2] + 1 for d in defs})
    for i, ln in enumerate(lines, 1):
        if ln.startswith("//===") or ln.startswith("// P1-") or ln.startswith("// S5e") or ln.startswith("// （") \
           or ln.startswith("//   ") or ln.startswith("// 快照") or ln.startswith("// 纯函数"):
            print(f"{i:4d} | {ln.rstrip()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
