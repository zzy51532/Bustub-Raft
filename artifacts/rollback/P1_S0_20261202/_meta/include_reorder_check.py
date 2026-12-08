#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S0b 证据脚本：分析 clang-format 前后差异是否仅为"纯排版 + include 排序"。

背景：仓库 .clang-format 基于 Google 风格（SortIncludes 默认开启、IncludeBlocks: Preserve），
clang-format 19.1.5 会把 include 块内**已经乱序**的标准库头排序。raft_node.cpp 的
`<thread>` / `<string>` 两行因此被交换；其余为换行/对齐变化（不改 token）。

本脚本输出：
  1. include 行数 / 顺序差异；
  2. 去掉 include 行后，剩余代码 token 串是否完全相等（证明 include 重排是唯一"顺序"差异）；
  3. 把 after 的 include 顺序还原成 before 后，整文件 token 串是否与 before 相等。
退出码 0 = 上述证明全部成立；1 = 出现无法归因的语义差异。
"""

import sys

sys.path.insert(0, "artifacts/rollback/P1_S0_20261202/_meta")
from token_equiv import Lexer  # noqa: E402

BASE = "artifacts/rollback/P1_S0_20261202/files/src/replication/"
CUR = "src/replication/"
FILES = ["tcp_transport.cpp", "raft_node.cpp"]


def read(path):
    with open(path, "r", encoding="utf-8", newline="") as f:
        return f.read()


def tokens(text):
    return Lexer(text, "<memory>").tokens()


def include_lines(text):
    out = []
    for line in text.splitlines():
        s = line.lstrip()
        if s.startswith("#include"):
            out.append(line.strip())
    return out


def strip_includes(text):
    return "\n".join(l for l in text.splitlines() if not l.lstrip().startswith("#include"))


def swap_to_before_order(after_text, before_incs, after_incs):
    """把 after 的 include 行重排回 before 的顺序（逐个按内容定位替换）。"""
    if before_incs == after_incs:
        return after_text
    lines = after_text.splitlines()
    # 定位所有 include 行（保留原始缩进/内容）
    idx = [i for i, l in enumerate(lines) if l.lstrip().startswith("#include")]
    if len(idx) != len(after_incs):
        raise RuntimeError("include 行数不一致")
    # 按 before 顺序逐行覆写 include 内容（保留位置）
    for pos, content in zip(idx, before_incs):
        stripped = lines[pos].strip()
        # 保留原行尾（无行尾换行由 splitlines 处理）
        lines[pos] = lines[pos].replace(stripped, content, 1)
    return "\n".join(lines) + ("\n" if after_text.endswith("\n") else "")


def main():
    ok = True
    for name in FILES:
        b = read(BASE + name)
        a = read(CUR + name)
        inc_b = include_lines(b)
        inc_a = include_lines(a)
        print("==" + "=" * 70)
        print("==" + " " + name)
        print("== includes: before=%d after=%d; multiset_equal=%s; order_equal=%s"
              % (len(inc_b), len(inc_a), sorted(inc_b) == sorted(inc_a), inc_b == inc_a))
        if inc_b != inc_a and sorted(inc_b) == sorted(inc_a):
            for x, y in zip(inc_b, inc_a):
                if x != y:
                    print("   order: before=%r after=%r" % (x, y))

        tb = tokens(strip_includes(b))
        ta = tokens(strip_includes(a))
        non_inc_equal = tb == ta
        print("== non-include token stream: %s (%d / %d tokens)"
              % ("EQUAL" if non_inc_equal else "DIFF", len(tb), len(ta)))
        ok = ok and non_inc_equal

        if inc_b == inc_a:
            whole = tokens(b) == tokens(a)
            print("== whole-file token stream (include order unchanged): %s" % ("EQUAL" if whole else "DIFF"))
            ok = ok and whole
        else:
            recon = swap_to_before_order(a, inc_b, inc_a)
            rec_equal = tokens(b) == tokens(recon)
            print("== whole-file token stream after restoring before include order: %s"
                  % ("EQUAL" if rec_equal else "DIFF"))
            ok = ok and rec_equal and sorted(inc_b) == sorted(inc_a)
        print()

    print("PASS: 差异仅为空白/换行/对齐 + include 块内标准库头排序，代码 token 与 include 集合不变"
          if ok else "FAIL: 存在无法归因的 token/顺序差异")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
