#!/usr/bin/env python3
"""方向一 C8：63 个 target 的 POSIX-only 用例静态盘点（Windows 平台差异表）。

扫描 ci.sh TARGETS 中每个 target 对应的 test/**/<target>.cpp，跟踪预处理嵌套，
输出：
  - `#if !defined(_WIN32)` 分支内的 gtest 用例 → posix_only（Windows 上编译掉）；
  - `#if defined(_WIN32)` 分支内的 gtest 用例 → win_only_stub（Windows 专属替身）。
只读源文件，不修改任何源码。

用法：python3 artifacts/ci/dir1_c8/scan_posix_only_c8.py
输出：artifacts/ci/dir1_c8/posix_only_inventory.tsv + stdout 汇总
"""
from __future__ import annotations

import os
import re
import sys

ART = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(ART, "..", "..", ".."))
TARGETS_FILE = os.path.join(ART, "targets63.txt")
OUT = os.path.join(ART, "posix_only_inventory.tsv")

TEST_RE = re.compile(r"^\s*(TEST|TEST_F|TEST_P)\s*\(\s*([A-Za-z0-9_]+)\s*,\s*([A-Za-z0-9_]+)\s*\)")
COND_RE = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$")


def classify(expr: str):
    e = expr.replace(" ", "")
    if "!defined(_WIN32)" in e or "!defined(__WIN32__)" in e:
        return "posix"
    if "defined(_WIN32)" in e or "defined(__WIN32__)" in e:
        return "win"
    return None


def find_source(target: str):
    for base in ("test/recovery", "test/replica", "test"):
        p = os.path.join(ROOT, base, target + ".cpp")
        if os.path.isfile(p):
            return p
    return None


def main() -> int:
    with open(TARGETS_FILE, encoding="utf-8") as fh:
        targets = [line.strip() for line in fh if line.strip()]
    rows = []
    scanned = []
    missing = []
    for target in targets:
        path = find_source(target)
        if path is None:
            missing.append(target)
            continue
        scanned.append(target)
        stack = []
        with open(path, encoding="utf-8", errors="replace") as fh:
            for lineno, line in enumerate(fh, 1):
                m = COND_RE.match(line)
                if m:
                    kind, rest = m.group(1), m.group(2)
                    if kind == "if":
                        stack.append(classify(rest))
                    elif kind in ("ifdef", "ifndef"):
                        stack.append(None)
                    elif kind == "elif":
                        if stack:
                            stack[-1] = classify(rest)
                    elif kind == "else":
                        if stack:
                            prev = stack[-1]
                            stack[-1] = None if prev is None else ("win" if prev == "posix" else "posix")
                    elif kind == "endif":
                        if stack:
                            stack.pop()
                    continue
                mt = TEST_RE.match(line)
                if mt:
                    if any(k == "posix" for k in stack):
                        rows.append((target, f"{mt.group(2)}.{mt.group(3)}", lineno, "posix_only"))
                    elif any(k == "win" for k in stack):
                        rows.append((target, f"{mt.group(2)}.{mt.group(3)}", lineno, "win_only_stub"))

    with open(OUT, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("target\tcase\tguard_line\tkind\n")
        for r in rows:
            fh.write("\t".join(map(str, r)) + "\n")

    posix = [r for r in rows if r[3] == "posix_only"]
    win = [r for r in rows if r[3] == "win_only_stub"]
    per = {}
    for r in posix:
        per[r[0]] = per.get(r[0], 0) + 1
    print(f"scanned targets: {len(scanned)} / {len(targets)} (missing source: {missing or 'none'})")
    print(f"posix_only cases: {len(posix)} across {len(per)} targets")
    for k in sorted(per):
        print(f"  {k}\t{per[k]}")
    print(f"win_only_stub cases: {len(win)}")
    for r in win:
        print(f"  {r[0]}\t{r[1]}\tline {r[2]}")
    print(f"wrote {OUT}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
