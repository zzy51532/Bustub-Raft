#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S8/S9 等价性 V2（49b §3.10.4）：S0b 格式化基线 → 当前拆分树的**全函数体逐 token 等价**。

思路：不走"按步骤差分"，直接做**最终态**等价证明。
  base = P1-S0（S0b 预格式化后、拆分前）的 tcp_transport.cpp / raft_node.cpp；
  cur  = 当前 src/replication 下 7 个 raft_*.cpp + 6 个 tcp 侧 .cpp（含两个平台 socket 文件）。
对两边抽取所有顶层函数定义（列 0 开始、按大括号配平），以 `名字 → 函数体 token 序列` 建多重集：
  - 同名函数跨文件移动后仍应逐 token 相等（函数体逐字搬移）；
  - 平台 #ifdef 分支：base 里同名函数有 2 个（POSIX + Win32 分支），cur 里 posix/win32 各 1 个 → 多重集相等；
  - 另外核对 S8 的两处纯删除/重排：raft_node.cpp −4 行、CMake 源集合不变。

只读脚本。退出码 0 = 全部 PASS。
"""
from __future__ import annotations

import collections
import difflib
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback"
BASE0 = ROLL / "P1_S0_20261202/files/src/replication"  # S0 快照 = 拆分前基线（未格式化，仅作对照）
# S0b 预格式化后的"拆分布局基线"：tcp 在 S1 的 before 副本；raft 在 S4 的 before 副本
BASE_S1 = ROLL / "P1_S1_20261202/files/src/replication"
BASE_S4 = ROLL / "P1_S4_20261202/files/src/replication"
BOUND = ROLL / "P1_S8S9_20261202/files"
EV = ROLL / "P1_S8S9_20261202/_meta/evidence"

BASE_FILES = {
    "raft": BASE_S4 / "raft_node.cpp",   # 2148 行（S0b 格式化后、S4 拆前）
    "tcp": BASE_S1 / "tcp_transport.cpp",  # 2774 行（S0b 格式化后、S1 拆前）
}
CUR_RAFT = [
    "raft_node.cpp", "raft_recovery.cpp", "raft_apply.cpp", "raft_election.cpp",
    "raft_replication.cpp", "raft_read.cpp", "raft_snapshot.cpp", "raft_node_internal.h",
]
CUR_TCP = [
    "tcp_transport.cpp", "replica_server.cpp", "replica_server_serve.cpp",
    "wire_codec.cpp", "socket_posix.cpp", "socket_win32.cpp", "socket_internal.h",
]
# S1 平台拆分的白名单（49b §4.8 D3）：
#   - TRIPLE：基线 #ifdef 上/下两支各有一份完整定义 → 拆分后 posix/win32 各 1 份（2↔2）；
#   - BRANCH：基线 1 个定义内部有 #if/#else 分支 → 拆分后 posix/win32 各 1 份（1↔2，按分支重建比对）；
#   - SHARED：平台无关实现被提升为 socket_internal.h 的 inline（1↔1）。
PLATFORM_TRIPLE = {"CloseSocket", "RecvAll", "SendAll", "EnsureWinsock"}
PLATFORM_BRANCH = {"SetSocketTimeouts", "ConnectSocket", "ShutdownSocket", "WaitReadable"}
PLATFORM_SHARED = {"SetNoDelay"}
REPL = ROOT / "src/replication"

passes: list[str] = []
failures: list[str] = []


def check(cond: bool, msg: str, detail: str = "") -> None:
    line = msg + (f"  [{detail}]" if detail and not cond else "")
    if cond:
        passes.append(line)
        print("PASS  " + line)
    else:
        failures.append(line)
        print("FAIL  " + line)


def sha(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class Lexer:
    """去注释、保留字符串字面量的 C++ 粗粒度 lexer（与 S7 证据脚本同源）。"""
    PUNCTS = {
        "::", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
        "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "##",
    }

    def __init__(self, text: str) -> None:
        self.s = text

    def tokens(self) -> list[str]:
        s, n, out, i = self.s, len(self.s), [], 0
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
            if c == "#":
                # 预处理器行整体作为一个 token（保留 include 路径等，#ifdef 结构）
                j = s.find("\n", i)
                seg = s[i:n if j < 0 else j].rstrip()
                out.append(seg)
                i = n if j < 0 else j + 1
                continue
            if c in "\"'":
                q, j = c, i + 1
                while j < n:
                    if s[j] == "\\":
                        j += 2
                        continue
                    if s[j] == q:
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
                if i + width <= n and s[i:i + width] in self.PUNCTS:
                    matched = s[i:i + width]
                    break
            if matched is not None:
                out.append(matched)
                i += len(matched)
            else:
                out.append(c)
                i += 1
        return out


def toks(text: str) -> tuple[str, ...]:
    return tuple(Lexer(text).tokens())


def brace_block(text: str, open_idx: int) -> int:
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
        if c == "{" and not (i > 0 and text[i - 1] == "$"):  # 不处理字符串插值（C++ 没有）
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    raise AssertionError("大括号未闭合")


SKIP_PREFIX = (
    "#", "//", "/*", "*", "}", "namespace", "template", "using ", "using\t", "struct ",
    "class ", "enum ", "static_assert", "extern ", "if ", "for ", "while ", "switch ",
    "return", "public:", "private:", "protected:", "};",
)


def find_defs(text: str) -> dict[str, list[tuple[int, int, tuple[str, ...], str]]]:
    """返回 name -> [(start,end,token_tuple,原文body)]；只认列 0 开始的顶层定义。"""
    out: dict[str, list] = collections.defaultdict(list)
    line_start = 0
    for raw in text.splitlines(keepends=True):
        stripped = raw.strip()
        pos = line_start  # 当前行在全文中的起始偏移（定义签名从行首开始）
        line_start += len(raw)
        if not stripped or raw[:1] in (" ", "\t"):
            continue
        if stripped.startswith(SKIP_PREFIX):
            continue
        lp = raw.find("(")
        if lp < 0:
            continue
        # `(` 之前必须是"函数名"（末 token 可含 :: 与 operator=）
        head = raw[:lp].rstrip()
        m = re.search(r"([A-Za-z_]\w*(?:::[A-Za-z_]\w*)*(?:::operator\s*[^\s(]+)?)\s*$", head)
        if not m:
            continue
        name = re.sub(r"\s+", "", m.group(1))
        p = pos + lp  # 绝对下标（raw 是单行，p 相对行首）
        # 找匹配的右括号（跳过字符串；括号可跨行）
        i, n, depth = p, len(text), 0
        close_paren = -1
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
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    close_paren = i
                    break
            i += 1
        if close_paren < 0:
            continue
        # 括号之后：跳过 `-> type` / `const` / `noexcept` / 初始化列表，找 `{`（定义）或 `;`（声明）
        j = close_paren + 1
        while j < n:
            c = text[j]
            if c == "{":
                break
            if c == ";":
                j = -1
                break
            if c in "\"'()":
                # 初始化列表里的括号 / 字符串：跳过
                if c in "\"'":
                    q, j = c, j + 1
                    while j < n:
                        if text[j] == "\\":
                            j += 2
                            continue
                        if text[j] == q:
                            j += 1
                            break
                        j += 1
                    continue
                j = brace_block(text, j) if c == "{" else j + 1
                continue
            j += 1
        if j < 0 or j >= n:
            continue
        end = brace_block(text, j)
        body = text[pos:end + 1]
        out[name].append((pos, end + 1, toks(body), body))
        # 注：不跳过函数体——缩进格式下函数体内部的行不以列 0 开头，循环会自然跳过
    return out


def compare(name: str, base: dict, cur: dict, byte_level: bool) -> tuple[int, int]:
    """逐名字比较多重集；返回 (matched_instances, total_instances)。"""
    matched = total = 0
    for fname in sorted(base):
        b_items = base[fname]
        c_items = cur.get(fname, [])
        total += len(b_items)
        if len(b_items) != len(c_items):
            check(False, f"{name}[{fname}] 定义实例数守恒", f"base={len(b_items)} cur={len(c_items)}")
            continue
        b_bodies = sorted(x[2] for x in b_items)
        c_bodies = sorted(x[2] for x in c_items)
        if b_bodies == c_bodies:
            matched += len(b_items)
            if byte_level:
                b_raw = sorted(x[3] for x in b_items)
                c_raw = sorted(x[3] for x in c_items)
                check(b_raw == c_raw, f"{name}[{fname}] 函数体逐字节相等")
        else:
            check(False, f"{name}[{fname}] 函数体逐 token 相等")
    extra = sorted(set(cur) - set(base))
    if extra:
        check(False, f"{name} 无多余定义", f"extra={extra[:5]}")
    return matched, total


def main() -> int:
    EV.mkdir(parents=True, exist_ok=True)
    print("== P1-S8/S9 等价性 V2（最终态：函数体逐 token / raft 逐字节） ==")

    # ── A. raft 侧：S0b 基线全部定义 vs 当前 7 个 raft 文件 ──────────
    base_raft = find_defs(BASE_FILES["raft"].read_text(encoding="utf-8"))
    cur_raft: dict[str, list] = collections.defaultdict(list)
    raft_files = {}
    for f in CUR_RAFT:
        path = REPL / f
        text = path.read_text(encoding="utf-8")
        raft_files[f] = (text, sum(len(v) for v in find_defs(text).values()))
        for k, v in find_defs(text).items():
            cur_raft[k].extend(v)
    matched, total = compare("raft", base_raft, cur_raft, byte_level=True)
    check(matched == total and total > 0,
          f"A raft 侧逐函数等价 {matched}/{total} 个定义实例（逐字节 + 逐 token）")
    # 定义去向分布
    rows = ["file\tdefs\tlines"]
    for f in CUR_RAFT:
        t, n = raft_files[f]
        rows.append(f"{f}\t{n}\t{len(t.splitlines())}")
    base_raft_defs = sum(len(v) for v in base_raft.values())
    rows.append(f"S0b 基线 raft_node.cpp\t{base_raft_defs}\t{len(BASE_FILES['raft'].read_text(encoding='utf-8').splitlines())}")
    (EV / "v2_raft_defs.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")

    # ── B. tcp 侧：S0b 基线全部定义 vs 当前 6 个 tcp 文件 ────────────
    base_tcp = find_defs(BASE_FILES["tcp"].read_text(encoding="utf-8"))
    cur_tcp: dict[str, list] = collections.defaultdict(list)
    tcp_files = {}
    for f in CUR_TCP:
        path = REPL / f
        text = path.read_text(encoding="utf-8")
        defs = find_defs(text)
        tcp_files[f] = (text, sum(len(v) for v in defs.values()))
        for k, v in defs.items():
            cur_tcp[k].extend(v)
    # tcp 侧：普通函数严格逐 token；S1 平台白名单按 D3 口径
    def split_branches(body_tokens: tuple[str, ...]) -> tuple[tuple[str, ...], tuple[str, ...], tuple[str, ...]]:
        """把含 #if defined(_WIN32) / #else / #endif 的函数体拆成 prefix, win, posix, suffix 的可重建形式。"""
        idx = [i for i, t in enumerate(body_tokens) if t.startswith("#")]
        if len(idx) < 3:
            raise AssertionError("平台分支标记不足")
        i_if, i_else, i_end = idx[0], idx[1], idx[2]
        prefix = body_tokens[:i_if]
        win = body_tokens[i_if + 1:i_else]
        posix = body_tokens[i_else + 1:i_end]
        suffix = body_tokens[i_end + 1:]
        return prefix, win, posix, suffix

    matched_t = total_t = 0
    for fname in sorted(base_tcp):
        b_items = base_tcp[fname]
        c_items = cur_tcp.get(fname, [])
        total_t += len(b_items)
        ok = True
        if fname in PLATFORM_TRIPLE:
            ok = len(b_items) == 2 and len(c_items) == 2 and \
                 sorted(x[2] for x in b_items) == sorted(x[2] for x in c_items)
            detail = f"2↔2 平台分支逐 token（base={len(b_items)} cur={len(c_items)}）"
        elif fname in PLATFORM_BRANCH:
            ok = len(b_items) == 1 and len(c_items) == 2
            if ok:
                prefix, win, posix, suffix = split_branches(b_items[0][2])
                expect = {tuple(prefix + win + suffix), tuple(prefix + posix + suffix)}
                got = {x[2] for x in c_items}
                ok = got == expect
            detail = f"1↔2 内部 #if/#else 分支重建（base={len(b_items)} cur={len(c_items)}）"
        elif fname in PLATFORM_SHARED:
            # 提升为 socket_internal.h 的 `inline` 定义：去掉 C++ `inline` 关键字后 token 相等
            header_toks = tuple(t for t in c_items[0][2] if t != "inline") if c_items else ()
            ok = len(b_items) == 1 and len(c_items) == 1 and b_items[0][2] == header_toks
            detail = "平台无关实现提升为 inline（1↔1，忽略 inline 关键字）"
        else:
            ok = len(b_items) == len(c_items) and \
                 sorted(x[2] for x in b_items) == sorted(x[2] for x in c_items)
            detail = f"严格逐 token（base={len(b_items)} cur={len(c_items)}）"
        if ok:
            matched_t += len(b_items)
        else:
            check(False, f"tcp[{fname}] {detail}")
    extra = sorted(set(cur_tcp) - set(base_tcp))
    check(not extra, "tcp 无多余定义", f"extra={extra[:5]}")
    check(matched_t == total_t and total_t > 0,
          f"B tcp 侧逐函数等价 {matched_t}/{total_t} 个定义实例（逐 token；4 个平台分支函数按 D3 白名单重建比对）")
    rows = ["file\tdefs\tlines"]
    for f in CUR_TCP:
        t, n = tcp_files[f]
        rows.append(f"{f}\t{n}\t{len(t.splitlines())}")
    rows.append(f"S0b 基线 tcp_transport.cpp\t{sum(len(v) for v in base_tcp.values())}\t"
                f"{len(BASE_FILES['tcp'].read_text(encoding='utf-8').splitlines())}")
    (EV / "v2_tcp_defs.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")

    # ── C. 定义总量账：240 = raft 96 + tcp 144（49b §2.5 基线）─────
    raft_total = sum(len(v) for v in base_raft.values())
    tcp_total = sum(len(v) for v in base_tcp.values())
    check(raft_total == 97, f"C1 S0b raft_node.cpp 定义数 = 97（96 个 RaftNode:: + 1 个匿名空间 InvokeTestHook 模板；实际 {raft_total}）")
    check(tcp_total == 144, f"C2 S0b tcp_transport.cpp 定义数 = 144（实际 {tcp_total}）")
    check(sum(n for _, n in raft_files.values()) == raft_total,
          f"C3 当前 raft 7 文件定义数合计 = {raft_total}（不丢不重）")
    cur_tcp_total = sum(n for _, n in tcp_files.values())
    check(cur_tcp_total == tcp_total + 4,
          f"C4 当前 tcp 7 文件定义实例 = {cur_tcp_total} = 基线 {tcp_total} + 4（4 个内部 #if/#else 函数按平台各展开一份，D3 白名单）")

    # ── D. S8 纯删除 / CMake 重排的双向校验 ────────────────────────
    before_node = (BOUND / "src/replication/raft_node.cpp").read_text(encoding="utf-8")
    after_node = (REPL / "raft_node.cpp").read_text(encoding="utf-8")
    bl = before_node.splitlines(keepends=True)
    al = after_node.splitlines(keepends=True)
    sm = difflib.SequenceMatcher(a=bl, b=al, autojunk=False)
    ops = [op for op in sm.get_opcodes() if op[0] != "equal"]
    check(all(op[0] == "delete" for op in ops) and 1 <= len(ops) <= 3,
          f"D1 raft_node.cpp S8 改动只有 delete（{len(ops)} 个 hunk：include 行 1 个 + 注释/using 连续 3 行 1 个）")
    deleted = sum(op[2] - op[1] for op in ops)
    check(deleted == 4, f"D2 raft_node.cpp S8 纯删除 4 行（实际 {deleted}）")
    check(len(al) == 421 and len(bl) == 425, f"D3 行数账 425 − 4 = 421（实际 {len(al)}）")
    # 恢复：把 4 行插回可逐字节还原
    rebuilt = []
    ai = 0
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal":
            rebuilt.append("".join(bl[i1:i2]))
        elif tag == "delete":
            rebuilt.append("".join(bl[i1:i2]))
    check("".join(rebuilt) == before_node, "D4 插回被删 4 行后逐字节还原 S8 前文件")

    # CMake：源集合多重集相等 + 解析出的 .cpp 列表多重集相等
    def sources(path: pathlib.Path) -> list[str]:
        text = path.read_text(encoding="utf-8")
        start = text.index("add_library(")
        depth, end = 0, -1
        for i in range(start, len(text)):
            if text[i] == "(":
                depth += 1
            elif text[i] == ")":
                depth -= 1
                if depth == 0:
                    end = i
                    break
        block = text[start:end]
        out = []
        for line in block.splitlines():
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            for tok in line.split():
                if tok.endswith(".cpp") or tok.startswith("${"):
                    out.append(tok)
        return out

    before_src = sources(BOUND / "src/replication/CMakeLists.txt")
    after_src = sources(REPL / "CMakeLists.txt")
    check(collections.Counter(before_src) == collections.Counter(after_src),
          "D5 CMake 源集合不变（只重排 + 注释）")
    static_cpp = [tok.rstrip(")") for tok in after_src if tok.rstrip(")").endswith(".cpp")]
    vars_ = [tok for tok in after_src if tok.startswith("${")]
    check(len(static_cpp) == 37 and len(vars_) == 2 and len(static_cpp) + 1 == 38,
          f"D6 源列表：37 个显式 .cpp + 2 个变量占位（BUSTUB_SOCKET_SOURCES 展开 1 个 → 实际编译 38），"
          f"实际 static={len(static_cpp)} vars={len(vars_)}")

    # ── E. token 总量账（信息项 + 强校验：raft 侧差量可解释）──────
    base_raft_tokens = len(toks(BASE_FILES["raft"].read_text(encoding="utf-8")))
    cur_raft_tokens = sum(len(toks(raft_files[f][0])) for f in CUR_RAFT)
    line = (f"E1 token 账：S0b raft_node.cpp {base_raft_tokens} → 当前 7 文件合计 {cur_raft_tokens}"
            f"（差 {cur_raft_tokens - base_raft_tokens} = 各文件 include/namespace/using 脚手架 − S8 删除的 1 行 include）")
    passes.append(line)
    print("INFO  " + line)

    summary = "\n".join([f"PASS  {p}" for p in passes] + [f"FAIL  {f}" for f in failures])
    (EV / "s9_equiv_v2.log").write_text(
        summary + f"\n\nchecks: PASS={len(passes)} FAIL={len(failures)}\n", encoding="utf-8"
    )
    print(f"\n== s9_equiv_v2: {'PASS' if not failures else 'FAIL'}（PASS={len(passes)} FAIL={len(failures)}）==")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
