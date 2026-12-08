#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S6 只读分析：定位 raft_node.cpp 中 S6 六个目标的函数体 / doc 注释 / 段注释 / 空行边界。

输出（stdout）：
  - 全部 RaftNode 定义的行号表
  - 六个目标函数 ±8 行上下文（带行号）
  - 建议删除块（section banner + doc comment + def + 尾随空行）
"""
from __future__ import annotations

import pathlib
import re
import sys

ROLL = pathlib.Path(__file__).resolve().parents[1]
ROOT = ROLL.parents[2]
RAFT = ROOT / "src/replication/raft_node.cpp"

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
    raise AssertionError("unbalanced braces")


def line_of(text: str, index: int) -> int:
    return text.count("\n", 0, index) + 1


def main() -> int:
    text = RAFT.read_text(encoding="utf-8")
    lines = text.splitlines(keepends=True)
    defs = {}
    for m in DEF_RE.finditer(text):
        open_idx = text.find("{", m.start())
        _, close = brace_block(text, open_idx)
        defs[m.group(1)] = (line_of(text, m.start()), line_of(text, close))

    print(f"# {RAFT}  {len(lines)} lines")
    print("== all RaftNode definitions ==")
    for name, (s, e) in defs.items():
        print(f"  {s:>5}-{e:<5} {name}")

    targets = ["MajorityIndexLocked", "AdvanceCommitLocked", "AppendEntries", "ReplicateOnce", "Propose", "Query"]
    print("\n== target context (±10 lines) ==")
    for name in targets:
        s, e = defs[name]
        print(f"\n--- {name}  def {s}-{e} ({e - s + 1} lines) ---")
        lo, hi = max(1, s - 10), min(len(lines), e + 3)
        for ln in range(lo, hi + 1):
            print(f"{ln:>5}| {lines[ln - 1].rstrip()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
