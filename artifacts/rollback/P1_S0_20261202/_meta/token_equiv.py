#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S0b 证据脚本：clang-format 前后 C++ token 序列等价性校验（只读）。

用法：
    python3 token_equiv.py <before.cpp> <after.cpp>

输出：
    - token 数、首个差异位置（若有）
    - 退出码 0 = token 序列完全相等；1 = 有差异；2 = 读取/词法错误

说明：clang-format 只改变空白/换行/注释排版，不改变 token；本脚本把两个版本
重新词法分析为 token 序列后逐 token 比较（注释与空白被丢弃）。同时附带
"去注释字符流"比较作为第二重证据。
"""

import sys


def fatal(msg):
    print("ERROR: " + msg)
    sys.exit(2)


class Lexer:
    def __init__(self, text, path):
        self.s = text
        self.i = 0
        self.n = len(text)
        self.path = path

    def tokens(self):
        s = self.s
        n = self.n
        out = []
        i = 0
        while i < n:
            c = s[i]
            # whitespace
            if c in " \t\r\n\f\v":
                i += 1
                continue
            # comments
            if c == "/" and i + 1 < n and s[i + 1] == "/":
                j = s.find("\n", i + 2)
                i = n if j < 0 else j + 1
                continue
            if c == "/" and i + 1 < n and s[i + 1] == "*":
                j = s.find("*/", i + 2)
                if j < 0:
                    fatal("%s: unterminated block comment at offset %d" % (self.path, i))
                i = j + 2
                continue
            # string literal (optionally with encoding prefix)
            if c == '"':
                i, tok = self._string(i, self.path)
                out.append(tok)
                continue
            # char literal
            if c == "'":
                i, tok = self._char(i, self.path)
                out.append(tok)
                continue
            # identifier / keyword
            if c.isalpha() or c == "_" or c == "$":
                j = i + 1
                while j < n and (s[j].isalnum() or s[j] in "_$"):
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            # number literal (pp-number, simplified)
            if c.isdigit() or (c == "." and i + 1 < n and s[i + 1].isdigit()):
                j = i + 1
                while j < n:
                    d = s[j]
                    if d.isalnum() or d in "._'":
                        if d in "eEpP" and j + 1 < n and s[j + 1] in "+-":
                            j += 2
                            continue
                        j += 1
                    else:
                        break
                out.append(s[i:j])
                i = j
                continue
            # punctuators: longest match first
            matched = None
            for width in (3, 2):
                if i + width <= n and s[i:i + width] in PUNCTS:
                    matched = s[i:i + width]
                    break
            if matched is not None:
                out.append(matched)
                i += len(matched)
            else:
                out.append(c)
                i += 1
        return out

    def _string(self, i, path):
        s = self.s
        n = self.n
        start = i
        i += 1  # opening quote
        while i < n:
            c = s[i]
            if c == "\\":
                i += 2
                continue
            if c == '"':
                return i + 1, s[start:i + 1]
            i += 1
        fatal("%s: unterminated string literal at offset %d" % (path, start))

    def _char(self, i, path):
        s = self.s
        n = self.n
        start = i
        i += 1
        while i < n:
            c = s[i]
            if c == "\\":
                i += 2
                continue
            if c == "'":
                return i + 1, s[start:i + 1]
            i += 1
        fatal("%s: unterminated char literal at offset %d" % (path, start))


PUNCTS = set([
    # 3-char
    ">>=", "<<=", "->*", "...",
    # 2-char
    "::", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", ".*", "##",
])


def char_stream(path):
    """去注释 + 去空白的字符流；字符串/字符字面量整体保留。"""
    with open(path, "r", encoding="utf-8", newline="") as f:
        s = f.read()
    out = []
    i = 0
    n = len(s)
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
            if j < 0:
                fatal("%s: unterminated block comment" % path)
            i = j + 2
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
        out.append(c)
        i += 1
    return "".join(out)


def main():
    if len(sys.argv) != 3:
        fatal("usage: token_equiv.py <before.cpp> <after.cpp>")
    before, after = sys.argv[1], sys.argv[2]
    try:
        with open(before, "r", encoding="utf-8", newline="") as f:
            tb = f.read()
        with open(after, "r", encoding="utf-8", newline="") as f:
            ta = f.read()
    except OSError as exc:
        fatal(str(exc))

    tok_b = Lexer(tb, before).tokens()
    tok_a = Lexer(ta, after).tokens()

    print("before: %s" % before)
    print("after : %s" % after)
    print("tokens before/after: %d / %d" % (len(tok_b), len(tok_a)))
    ok = True
    if len(tok_b) != len(tok_a):
        ok = False
        print("FAIL: token count differs")
    for idx in range(min(len(tok_b), len(tok_a))):
        if tok_b[idx] != tok_a[idx]:
            ok = False
            lo = max(0, idx - 8)
            hi = idx + 9
            print("FAIL: first token diff at index %d" % idx)
            print("  before[%d:%d] = %r" % (lo, hi, tok_b[lo:hi]))
            print("  after [%d:%d] = %r" % (lo, hi, tok_a[lo:hi]))
            break

    cs_b = char_stream(before)
    cs_a = char_stream(after)
    cs_equal = cs_b == cs_a
    print("char-stream (comments/whitespace stripped): %s (len %d / %d)" %
          ("EQUAL" if cs_equal else "DIFF", len(cs_b), len(cs_a)))
    if not cs_equal:
        ok = False
        for k in range(min(len(cs_b), len(cs_a))):
            if cs_b[k] != cs_a[k]:
                print("  first char-stream diff at %d: before=%r after=%r" % (k, cs_b[max(0, k - 40):k + 40],
                                                                              cs_a[max(0, k - 40):k + 40]))
                break
        else:
            print("  one stream is a prefix of the other")

    if ok:
        print("PASS: token stream identical (formatting-only change)")
        return 0
    print("FAIL")
    return 1


if __name__ == "__main__":
    sys.exit(main())
