#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S1 等价性证据脚本（只读）：平台 socket 层拆分前后 token / 函数体 / 调用点等价。

before  = 格式化后工作区（S0b 产物，P1-S1 备份副本）
          artifacts/rollback/P1_S1_20261202/files/src/replication/tcp_transport.cpp
after   = 拆分后 tcp_transport.cpp + socket_internal.h + socket_posix.cpp + socket_win32.cpp

证明链（逐条 PASS/FAIL）：
  E1  before/after 备份一致 + 冻结头 tcp_transport.h 零 diff；
  E2  tcp_transport.cpp 除“删除平台 include 块 + 删除 socket 区 + 加 1 行 include + 17 行
      显式 using”外，其余 token 序列逐 token 完全相等（= 调用点/锁/顺序不变）；
  E3  平台 include 块逐 token 搬进 socket_internal.h（两平台分支都在）；
  E4  8 个平台 socket 函数：每个平台的“有效 token 函数体”（去掉 #ifdef 指令、只留该平台分支）
      与 socket_posix.cpp / socket_win32.cpp 的同名函数体逐 token 相等；函数体文本（含注释）
      归一化后也相等；
  E5  常量 / Socket 别名 / kInvalidSocket / SocketTimeoutScope（RAII）/ SetNoDelay 逐 token 搬入头文件；
  E6  头文件声明与 before 签名逐 token 一致（SetNoDelay 允许 `inline` 前缀）；
  E7  新文件不含 `_WIN32` 条件、不含 socket 平台 #ifdef、不含任何锁 token（纯平台原语）；
  E8  tcp_transport.h 与备份逐字节一致；
  E9  src/replication/CMakeLists.txt 只有新增行（无删除/改写），且含 WIN32 条件 + BUSTUB_SOCKET_SOURCES；
  E10 调用点计数：after 中每个符号的“定义外”使用次数 == before 减去被搬走定义后的次数。
"""

from __future__ import annotations

import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]  # repo root
ROLL = ROOT / "artifacts/rollback/P1_S1_20261202"
BEFORE_TCP = ROLL / "files/src/replication/tcp_transport.cpp"
BEFORE_H = ROLL / "files/src/include/replication/tcp_transport.h"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
AFTER_TCP = ROOT / "src/replication/tcp_transport.cpp"
HEADER = ROOT / "src/replication/socket_internal.h"
POSIX = ROOT / "src/replication/socket_posix.cpp"
WIN32 = ROOT / "src/replication/socket_win32.cpp"
AFTER_H = ROOT / "src/include/replication/tcp_transport.h"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"

EXPECTED_BEFORE_SHA = "653dcf271140c1554602f472a338e5d6a87a9826dbf7d5c0eec02dfc1893ca0d"

failures: list[str] = []
passes: list[str] = []


def check(cond: bool, msg: str, detail: str = "") -> None:
    if cond:
        passes.append(msg)
        print(f"PASS  {msg}")
    else:
        failures.append(msg)
        print(f"FAIL  {msg}" + (f"  [{detail}]" if detail else ""))


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


# ───────────────────────────── token 词法（与 S0 token_equiv.py 同源） ─────────────────────────────

PUNCTS = {
    ">>=", "<<=", "->*", "...", "::", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", ".*", "##",
}


class Lexer:
    """C++ 简化词法：丢弃空白/注释，保留字符串/字符字面量与标识符/punct。"""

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


def sig_tokens(sig: str) -> list[str]:
    return toks(sig)


# ───────────────────────────── 文本工具 ─────────────────────────────


def read_text(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8")


def norm_ws(text: str) -> str:
    return re.sub(r"\s+", " ", text).strip()


def brace_body_text(text: str, sig_text_regex: str) -> str | None:
    """在 text 中找 `... { ... }` 定义，返回大括号内文本（含注释）。"""
    m = re.search(sig_text_regex, text, re.S)
    if not m:
        return None
    open_idx = text.find("{", m.start())
    if open_idx < 0:
        return None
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
                return text[open_idx + 1 : i]
        i += 1
    return None


def body_tokens(tokens: list[str], sig: list[str]) -> list[str] | None:
    """按签名 token 定位函数定义，返回大括号内 token 序列。签名匹配允许前面有 inline。"""
    for i in range(len(tokens) - len(sig) + 1):
        if tokens[i : i + len(sig)] != sig:
            continue
        j = i + len(sig)
        while j < len(tokens) and tokens[j] != "{":
            j += 1
        if j >= len(tokens):
            return None
        depth, k = 0, j
        while k < len(tokens):
            if tokens[k] == "{":
                depth += 1
            elif tokens[k] == "}":
                depth -= 1
                if depth == 0:
                    return tokens[j + 1 : k]
            k += 1
        return None
    return None


# ───────────────────────────── 平台分支过滤 ─────────────────────────────


def filter_block_for_platform(lines: list[str], win: bool) -> list[str]:
    """把 `#ifdef _WIN32/#else/#endif` 块过滤成单一平台的有效行（去掉指令行）。"""
    out: list[str] = []
    stack: list[bool] = []
    for ln in lines:
        s = ln.strip()
        if s.startswith("#"):
            d = s[1:].strip()
            if d.startswith("ifdef"):
                name = d.split()[1]
                assert name == "_WIN32", f"仅处理 _WIN32，遇到 {d}"
                stack.append(name == "_WIN32" and win)
                continue
            if d.startswith("if "):
                assert "_WIN32" in d, f"仅处理 _WIN32 条件，遇到 {d}"
                stack.append(win)
                continue
            if d.startswith("else"):
                stack[-1] = not stack[-1]
                continue
            if d.startswith("endif"):
                stack.pop()
                continue
            raise AssertionError(f"平台块里出现意外指令：{d}")
        if all(stack):
            out.append(ln)
    assert not stack, "平台块指令未配对"
    return out


def find_blocks(lines: list[str]) -> tuple[int, int, int, int]:
    """定位 before 的两块：返回 (include_start, include_end, sock_start, sock_end) 0-based 闭区间。"""
    inc_start = inc_end = None
    for i, ln in enumerate(lines):
        if ln.strip() == "#ifdef _WIN32" and lines[i + 1].strip() == "#include <winsock2.h>":
            inc_start = i
            break
    assert inc_start is not None, "找不到平台 include 块"
    for i in range(inc_start, len(lines)):
        if lines[i].strip() == "#endif":
            inc_end = i
            break
    assert inc_end is not None, "找不到 include 块 #endif"
    sock_start = None
    for i in range(inc_end + 1, len(lines) - 1):
        if lines[i].strip() == "#ifdef _WIN32" and lines[i + 1].strip() == "using Socket = SOCKET;":
            sock_start = i
            break
    assert sock_start is not None, "找不到 socket 区起点"
    sock_end = None
    for i in range(sock_start, len(lines) - 3):
        if (
            lines[i].strip() == "#endif"
            and lines[i + 1].strip() == "}"
            and lines[i + 2].strip() == ""
            and lines[i + 3].startswith("//===")
        ):
            sock_end = i + 2  # 含尾部空行
            break
    assert sock_end is not None, "找不到 socket 区终点"
    return inc_start, inc_end, sock_start, sock_end


# 8 个平台原语函数签名（与 before 一致；SetNoDelay 在头文件内 inline，单独处理）。
FUNC_SIGS = {
    "CloseSocket": "void CloseSocket(Socket s)",
    "RecvAll": "auto RecvAll(Socket s, char *buffer, size_t length) -> bool",
    "SendAll": "auto SendAll(Socket s, const char *buffer, size_t length) -> bool",
    "EnsureWinsock": "void EnsureWinsock()",
    "SetSocketTimeouts": "void SetSocketTimeouts(Socket s, int recv_ms, int send_ms)",
    "ConnectSocket": "auto ConnectSocket(const sockaddr_in &address, int timeout_ms) -> Socket",
    "ShutdownSocket": "void ShutdownSocket(Socket s)",
    "WaitReadable": "auto WaitReadable(Socket s, int timeout_ms) -> bool",
}

CONST_LINES = [
    "constexpr int kSocketTimeoutMs = 3000;",
    "constexpr int kConnectTimeoutMs = 500;",
    "constexpr int kVoteTimeoutMs = 200;",
    "constexpr int kAppendTimeoutMs = 500;",
    "constexpr int kAcceptPollMs = 20;",
]

LOCK_TOKENS = {"latch_", "apply_latch_", "log_append_latch_", "apply_mutex_", "scoped_lock", "unique_lock", "lock_guard"}


def main() -> int:
    print("== P1-S1 等价性校验 ==")
    before_text = read_text(BEFORE_TCP)
    after_text = read_text(AFTER_TCP)
    header_text = read_text(HEADER)
    posix_text = read_text(POSIX)
    win32_text = read_text(WIN32)
    before_lines = before_text.splitlines(keepends=True)

    # E1 基线一致性
    check(sha(before_text.encode()) == EXPECTED_BEFORE_SHA, "E1a before 副本 == S0b 格式化后工作区 (sha256)")
    check(
        sha(AFTER_H.read_bytes()) == sha(BEFORE_H.read_bytes()),
        "E1b tcp_transport.h 零 diff（sha256 相等）",
        sha(AFTER_H.read_bytes()) + " vs " + sha(BEFORE_H.read_bytes()),
    )

    # E2 删除/新增精确，其余 token 逐 token 相等
    inc_start, inc_end, sock_start, sock_end = find_blocks(before_lines)
    print(f"      include block  : 行 {inc_start + 1}-{inc_end + 1}（{inc_end - inc_start + 1} 行）")
    print(f"      socket   block : 行 {sock_start + 1}-{sock_end + 1}（{sock_end - sock_start + 1} 行，含尾空行）")
    expected_rem = "".join(
        before_lines[:inc_start] + before_lines[inc_end + 2 : sock_start] + before_lines[sock_end + 1 :]
    )
    exp_t = toks(expected_rem)

    after_lines = after_text.splitlines(keepends=True)
    added_include = [ln for ln in after_lines if ln.strip() == '#include "socket_internal.h"']
    added_using = [ln for ln in after_lines if ln.strip().startswith("using tcp_internal::")]
    check(len(added_include) == 1, "E2a after 恰有 1 行 `#include \"socket_internal.h\"`", str(len(added_include)))
    check(len(added_using) == 17, "E2b after 恰有 17 行显式 using（Socket/8 函数/常量/RAII/SetNoDelay…）", str(len(added_using)))
    actual_rem = "".join(
        ln
        for ln in after_lines
        if ln.strip() != '#include "socket_internal.h"' and not ln.strip().startswith("using tcp_internal::")
    )
    act_t = toks(actual_rem)
    check(exp_t == act_t, "E2c tcp_transport.cpp 除两块删除 + include/using 外 token 逐 token 相等（调用点/锁/顺序不变）",
          f"exp {len(exp_t)} tok vs act {len(act_t)} tok" if exp_t != act_t else "")

    # E3 平台 include 块搬入头文件
    inc_block = "".join(before_lines[inc_start : inc_end + 1])
    h_toks = toks(header_text)
    inc_toks = toks(inc_block)
    ok_inc = h_toks[: len(inc_toks)] != inc_toks  # 占位，稍后子序列匹配
    # 头文件 include 区：从第一个 #ifdef 到其后 #endif
    header_lines = header_text.splitlines(keepends=True)
    hs = next(i for i, ln in enumerate(header_lines) if ln.strip() == "#ifdef _WIN32")
    he = next(i for i in range(hs, len(header_lines)) if header_lines[i].strip() == "#endif")
    header_inc_block = "".join(header_lines[hs : he + 1])
    check(inc_toks == toks(header_inc_block), "E3 平台 include 块（两分支共 18 行）逐 token 搬入 socket_internal.h")

    # E4 8 个函数：每平台有效函数体 token + 文本（含注释）相等
    sock_lines = before_lines[sock_start : sock_end + 1]
    eff = {"posix": filter_block_for_platform(sock_lines, win=False), "win32": filter_block_for_platform(sock_lines, win=True)}
    files = {"posix": (posix_text, POSIX.name), "win32": (win32_text, WIN32.name)}
    coverage = 0
    for name, sig in FUNC_SIGS.items():
        sig_t = sig_tokens(sig)
        for plat, (file_text, fname) in files.items():
            exp_body = body_tokens(toks("".join(eff[plat])), sig_t)
            act_body = body_tokens(toks(file_text), sig_t)
            if exp_body is None or act_body is None:
                check(False, f"E4 {name} [{plat}] 函数体抽取失败", f"exp={exp_body is not None} act={act_body is not None}")
                continue
            check(exp_body == act_body, f"E4 {name} [{plat}] 函数体 token 逐 token 相等",
                  f"exp {len(exp_body)} vs act {len(act_body)}" if exp_body != act_body else "")
            # 函数体文本（含注释）归一化比较
            body_re = re.escape(sig).replace(r"\ ", r"\s+")
            exp_txt = brace_body_text("".join(eff[plat]), body_re)
            act_txt = brace_body_text(file_text, body_re)
            if exp_txt is None or act_txt is None:
                check(False, f"E4 {name} [{plat}] 函数体文本抽取失败")
            else:
                check(norm_ws(exp_txt) == norm_ws(act_txt), f"E4 {name} [{plat}] 函数体文本（含注释）归一化后相等")
                coverage += 1

    # E5 常量 / 别名 / RAII / SetNoDelay 搬入头文件
    before_eff_both = eff["posix"] + eff["win32"]
    for line in CONST_LINES:
        check(line in header_text, f"E5 常量 `{line}` 在 socket_internal.h")
    for alias in ["using Socket = SOCKET;", "using Socket = int;", "constexpr Socket kInvalidSocket = INVALID_SOCKET;",
                  "constexpr Socket kInvalidSocket = -1;"]:
        check(alias in header_text, f"E5 别名/无效值 `{alias}` 在 socket_internal.h")
    struct_before = "".join(before_lines[162:166])  # 163-166: struct SocketTimeoutScope
    check(norm_ws(struct_before) in norm_ws(header_text), "E5 SocketTimeoutScope（RAII）文本搬入 socket_internal.h")
    setnodelay_before = "".join(before_lines[168:172])  # 169-172: SetNoDelay
    check(norm_ws("inline " + setnodelay_before) in norm_ws(header_text),
          "E5 SetNoDelay（TCP_NODELAY）以 inline 形式搬入 socket_internal.h")
    # 常量/RAII token 序列（AND 头文件无 before 其它定义）
    for line in CONST_LINES:
        check(toks(line) in [h_toks[i : i + len(toks(line))] for i in range(len(h_toks) - len(toks(line)) + 1)],
              f"E5 常量 token 逐 token 等价：`{line}`")

    # E6 头文件声明与 before 签名逐 token 一致
    for name, sig in FUNC_SIGS.items():
        decl = sig_tokens(sig) + [";"]
        found = any(h_toks[i : i + len(decl)] == decl for i in range(len(h_toks) - len(decl) + 1))
        check(found, f"E6 {name} 声明 token 与 before 签名一致")

    # E7 平台文件不含条件/锁；头文件不含锁
    for plat, (file_text, fname) in files.items():
        ft = toks(file_text)
        check("_WIN32" not in ft, f"E7 {fname} 不含 _WIN32 条件 token")
        check("ifdef" not in ft and "endif" not in ft, f"E7 {fname} 不含 #ifdef/#endif 指令 token")
        check(not (LOCK_TOKENS & set(ft)), f"E7 {fname} 不含任何锁 token（纯平台原语）")
    check(not (LOCK_TOKENS & set(h_toks)), "E7 socket_internal.h 不含任何锁 token")
    after_t = toks(after_text)
    check("_WIN32" not in after_t, "E7 tcp_transport.cpp 已无 _WIN32 token（平台细节完全外移）")

    # E8/E9 头文件与 CMake
    check(sha(AFTER_H.read_bytes()) == sha(BEFORE_H.read_bytes()), "E8 E1b 复检：tcp_transport.h 零 diff")
    before_cmake = read_text(BEFORE_CMAKE).splitlines()
    after_cmake = read_text(AFTER_CMAKE).splitlines()
    removed = [ln for ln in before_cmake if ln not in after_cmake]
    added = [ln for ln in after_cmake if ln not in before_cmake]
    check(not removed, "E9a CMake 只有新增行（无删除/改写）", str(removed[:3]))
    joined_added = "\n".join(added)
    check("if (WIN32)" in joined_added and "set(BUSTUB_SOCKET_SOURCES socket_win32.cpp)" in joined_added
          and "set(BUSTUB_SOCKET_SOURCES socket_posix.cpp)" in joined_added,
          "E9b CMake 新增 WIN32 条件 + BUSTUB_SOCKET_SOURCES 二选一")
    check("${BUSTUB_SOCKET_SOURCES}" in joined_added, "E9c CMake 源列表引用 ${BUSTUB_SOCKET_SOURCES}")

    # E10 调用点计数（定义外使用）
    def count_calls(text: str, name: str) -> int:
        return toks(text).count(name)

    for name in list(FUNC_SIGS) + ["Socket", "kInvalidSocket", "kSocketTimeoutMs", "kConnectTimeoutMs",
                                   "kVoteTimeoutMs", "kAppendTimeoutMs", "kAcceptPollMs", "SocketTimeoutScope",
                                   "SetNoDelay", "EnsureWinsock"]:
        before_n = count_calls(before_text, name)
        expected_rem_n = exp_t.count(name)
        actual_rem_n = act_t.count(name)
        check(expected_rem_n == actual_rem_n, f"E10 {name} 调用点计数保持 ({expected_rem_n}=={actual_rem_n})")
        # 定义被搬走后，after 文件中该名字出现次数 = before 总数 - before 定义/声明次数（记录信息）
        print(f"      info {name:<20} before_all={before_n:>3}  after_tcp={actual_rem_n:>3}  "
              f"new_files={count_calls(header_text + posix_text + win32_text, name):>3}")

    print()
    print(f"line/token 指标：before tcp {len(before_lines)} 行 / {len(toks(before_text))} tokens；"
          f"after tcp {len(after_lines)} 行 / {len(after_t)} tokens")
    print(f"                 socket_internal.h {len(header_lines)} 行 / {len(h_toks)} tokens；"
          f"socket_posix.cpp {len(read_text(POSIX).splitlines())} 行 / {len(toks(posix_text))} tokens；"
          f"socket_win32.cpp {len(read_text(WIN32).splitlines())} 行 / {len(toks(win32_text))} tokens")
    print(f"                 3 新文件合计 {len(header_lines) + len(posix_text.splitlines()) + len(win32_text.splitlines())} 行")
    print()

    if failures:
        print(f"RESULT: FAIL ({len(failures)} 项失败 / {len(passes)} 项通过)")
        return 1
    print(f"RESULT: PASS（{len(passes)} 项全部通过；8 函数 × 2 平台函数体 token+文本等价，{coverage} 组文本比较）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
