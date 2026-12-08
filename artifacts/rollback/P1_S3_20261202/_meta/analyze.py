#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S3 只读分析：ReplicaServer 定义清单 / 块边界 / 依赖的 tcp_internal 符号。

before = artifacts/rollback/P1_S3_20261202/files/src/replication/tcp_transport.cpp
（P1-S2 after 工作区，1712 行，sha 84d3ae29...）
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
BEFORE = ROOT / "artifacts/rollback/P1_S3_20261202/files/src/replication/tcp_transport.cpp"
SOCK = ROOT / "src/replication/socket_internal.h"
WIRE = ROOT / "src/replication/wire_codec_internal.h"

PUNCTS = {
    ">>=", "<<=", "->*", "...", "::", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", ".*", "##",
}


class Lexer:
    def __init__(self, text: str):
        self.s = text
        self.n = len(text)

    def tokens(self) -> list[str]:
        s, n, out, i = self.s, self.n, [], 0
        while i < n:
            c = s[i]
            if c in " \t\r\n\f\v":
                i += 1
                continue
            if c == "/" and i + 1 < n and s[i + 1] == "/":
                j = s.find("\n", i + 2)
                i = n if j < 0 else j + 1
                continue
            if c == "/" and i + 1 < n and s[i + 1] == "*":
                j = s.find("*/", i + 2)
                i = n if j < 0 else j + 2
                continue
            if c == '"':
                j = i + 1
                while j < n:
                    if s[j] == "\\":
                        j += 2
                        continue
                    if s[j] == '"':
                        j += 1
                        break
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            if c == "'":
                j = i + 1
                while j < n:
                    if s[j] == "\\":
                        j += 2
                        continue
                    if s[j] == "'":
                        j += 1
                        break
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            if c.isalpha() or c == "_":
                j = i + 1
                while j < n and (s[j].isalnum() or s[j] == "_"):
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            if c.isdigit():
                j = i + 1
                while j < n and (s[j].isalnum() or s[j] in "._'"):
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            matched = None
            for width in (3, 2):
                if i + width <= n and s[i : i + width] in PUNCTS:
                    matched = s[i : i + width]
                    break
            if matched is not None:
                out.append(matched)
                i += len(matched)
            else:
                out.append(c)
                i += 1
        return out


def toks(text: str) -> list[str]:
    return Lexer(text).tokens()


def brace_block(text: str, open_idx: int) -> tuple[int, int]:
    depth, i, n = 0, open_idx, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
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


SIMPLER = re.compile(r"(?m)^(?:(?:auto|void) )?ReplicaServer::")


def defined_symbols(header: str) -> set[str]:
    out: set[str] = set()
    for m in re.finditer(r"(?m)^(?:auto|void|constexpr [\w: ]+?) (\w+)\(", header):
        out.add(m.group(1))
    for m in re.finditer(r"(?m)^constexpr (?:int|Socket) (\w+) =", header):
        out.add(m.group(1))
    for m in re.finditer(r"(?m)^using Socket = ", header):
        out.add("Socket")
    for m in re.finditer(r"(?m)^struct (\w+)", header):
        out.add(m.group(1))
    for m in re.finditer(r"(?m)^class (\w+)", header):
        out.add(m.group(1))
    for m in re.finditer(r"(?m)^enum class (\w+)", header):
        out.add(m.group(1))
    for m in re.finditer(r"(?m)^inline void (\w+)", header):
        out.add(m.group(1))
    return out


def main() -> int:
    text = BEFORE.read_bytes().decode("utf-8")
    lines = text.splitlines(keepends=True)

    # 1) 定义清单（列 0 起始的 ReplicaServer:: 定义）
    defs = []
    for i, ln in enumerate(lines):
        if SIMPLER.match(ln) and "ReplicaServer::" in ln:
            start = sum(len(x) for x in lines[:i])
            open_idx = text.find("{", start)
            # 单行签名 + 可能初始化列表跨行：从签名的 `{` 匹配
            _, close = brace_block(text, open_idx)
            defs.append((i + 1, text[start : close + 1], close))
    print(f"ReplicaServer 定义数 = {len(defs)}")
    for ln, body, _ in defs:
        first = body.split("\n", 1)[0]
        print(f"  行{ln:4d}  tokens={len(toks(body)):5d}  bytes={len(body.encode()):5d}  {first[:100]}")

    # 2) 边界
    print("\n关键行：")
    for i, ln in enumerate(lines, 1):
        if 105 <= i <= 160 or 730 <= i <= 745 or 1050 <= i <= 1060:
            print(f"  {i:4d}: {ln.rstrip()[:110]}")

    # 3) 两个块的 tcp_internal 依赖符号
    sock_syms = defined_symbols(SOCK.read_bytes().decode("utf-8"))
    wire_syms = defined_symbols(WIRE.read_bytes().decode("utf-8"))
    print(f"\nsocket_internal 导出符号 {len(sock_syms)}: {sorted(sock_syms)}")
    print(f"wire_codec_internal 导出符号 {len(wire_syms)}: {sorted(wire_syms)}")

    def used_in(start_line: int, end_line: int) -> None:
        chunk = "".join(lines[start_line - 1 : end_line])
        ids = set(t for t in toks(chunk) if t.isidentifier())
        print(f"\n块 行{start_line}-{end_line}（{end_line - start_line + 1} 行）使用：")
        print(f"  socket: {sorted(ids & sock_syms)}")
        print(f"  wire  : {sorted(ids & wire_syms)}")

    used_in(151, 734)
    used_in(735, 1054)
    return 0


if __name__ == "__main__":
    sys.exit(main())
