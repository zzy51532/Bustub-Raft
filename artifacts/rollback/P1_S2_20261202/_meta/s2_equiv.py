#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S2 等价性证据脚本（只读）：wire 编解码拆分前后 token / 函数体 / 调用点等价。

before  = P1-S1 after 工作区（P1-S2 备份副本，2561 行）
          artifacts/rollback/P1_S2_20261202/files/src/replication/tcp_transport.cpp
after   = 拆分后：
          src/replication/wire_codec.cpp            （常量 + ByteReader + 46 个函数体）
          src/replication/wire_codec_internal.h     （MsgType + ByteWriter + 46 个声明）
          src/replication/tcp_transport.cpp         （删 wire 块 + 1 include + 48 显式 using）

证明链（逐条 PASS/FAIL）：
  E1  before 副本 sha256 = 登记基线；冻结头 tcp_transport.h 零 diff；新文件存在；
  E2  tcp_transport.cpp 除「删除 wire 块（第 59-958 行）+ 加 1 行 include + 2 行注释 +
      48 行显式 using」外逐字节相等（调用点/顺序/锁全部不变）；
  E3  43 个纯 wire 函数（42 组 Encode/Decode + FillAppendEntries）函数体**逐字节/逐 token**
      相等 43/43；含 WriteFrame/ReadFrame/ConstantTimeEquals 为 46/46；
  E4  wire 常量块 / MsgType / ByteWriter / ByteReader 逐 token 相等；MsgType 编号表一致；
  E5  帧格式不变量：kMagic/kProtocolVersion 定义文本、magic→version 写入顺序、
      全仓 `frame.PutU32(kMagic);` 仍恰好 1 处；
  E6  tcp_transport.cpp 不再残留任何 wire 定义；48 个 wire 符号全部有且仅有 1 行显式 using，
      using 集合 == 实际使用集合；`&FillAppendEntries` 调用点不变；
  E7  CMakeLists.txt = before + 恰 3 行（2 注释 + wire_codec.cpp），逐字节可重建；
  E8  verify_dir1.sh S5：transport 路径已重指 wire_codec.cpp，S5 断言条件逐 token 未改；
  E9  行数 / token 账（before→after→新文件）。
"""

from __future__ import annotations

import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]  # repo root
ROLL = ROOT / "artifacts/rollback/P1_S2_20261202"
BEFORE_TCP = ROLL / "files/src/replication/tcp_transport.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_VERIFY = ROLL / "files/scripts/linux/verify_dir1.sh"
BEFORE_H = ROLL / "files/src/include/replication/tcp_transport.h"
AFTER_TCP = ROOT / "src/replication/tcp_transport.cpp"
AFTER_H = ROOT / "src/include/replication/tcp_transport.h"
WIRE_CPP = ROOT / "src/replication/wire_codec.cpp"
WIRE_H = ROOT / "src/replication/wire_codec_internal.h"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_VERIFY = ROOT / "scripts/linux/verify_dir1.sh"

EXPECTED_BEFORE_SHA = "b20d5e1d5b1e4fde553897dc79c7c3a5d2611eef6adee5262764cb1430455df4"
EXPECTED_H_SHA = "83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb"

failures: list[str] = []
passes: list[str] = []
evidence: list[str] = []


def check(cond: bool, msg: str, detail: str = "") -> bool:
    if cond:
        passes.append(msg)
        print(f"PASS  {msg}")
    else:
        failures.append(msg)
        print(f"FAIL  {msg}" + (f"  [{detail}]" if detail else ""))
    return cond


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read(path: pathlib.Path) -> str:
    return path.read_bytes().decode("utf-8")


# ───────────────────────────── token 词法（与 P1-S0/S1 同源） ─────────────────────────────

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


# ───────────────────────────── 文本/结构工具 ─────────────────────────────


def find_line(lines: list[str], pred, what: str, start: int = 0) -> int:
    for i in range(start, len(lines)):
        if pred(lines[i]):
            return i
    raise AssertionError(f"找不到 {what}")


def brace_block(text: str, open_idx: int) -> tuple[int, int]:
    """从 text[open_idx]=='{' 起做括号匹配（跳过字符串/注释），返回 (open, close) 下标。"""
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


def extract_after_line(text: str, marker: str) -> tuple[int, int]:
    """从含 marker 的行首（列 0）起，找到签名所在行的 `{` 并返回整个定义文本 (start, end) 下标。"""
    idx = text.find("\n" + marker)
    if idx < 0 and text.startswith(marker):
        idx = 0
    else:
        idx += 1
    open_idx = text.find("{", idx)
    _, close = brace_block(text, open_idx)
    return idx, close + 1


def split_functions(text: str) -> list[tuple[str, str]]:
    """提取所有列 0 的 `auto Name(` / `void Name(` 函数定义：返回 [(name, 定义原文含注释前导)]。"""
    out: list[tuple[str, str]] = []
    for m in re.finditer(r"(?m)^(auto|void) (\w+)\(", text):
        name = m.group(2)
        open_idx = text.find("{", m.start())
        if open_idx < 0:
            continue
        _, close = brace_block(text, open_idx)
        out.append((name, text[m.start() : close + 1]))
    return out


def sig_of(definition: str) -> str:
    first_line = definition.split("\n", 1)[0]
    if not first_line.rstrip().endswith("{") or first_line.count("(") != first_line.count(")"):
        raise AssertionError(f"函数签名不是单行：{first_line!r}")
    return first_line.rstrip()[: -len(" {")]


def find_class_or_enum(text: str, marker: str) -> str:
    start = text.find(marker)
    if start < 0:
        raise AssertionError(f"找不到 {marker}")
    open_idx = text.find("{", start)
    _, close = brace_block(text, open_idx)
    return text[start : close + 2]  # 含结尾 `};` 的 `;`


# ───────────────────────────── E1 基线 ─────────────────────────────


def main() -> int:
    print("== P1-S2 等价性校验（wire codec 拆分） ==")
    before_text = read(BEFORE_TCP)
    after_text = read(AFTER_TCP)
    wire_cpp = read(WIRE_CPP)
    wire_h = read(WIRE_H)
    before_lines = before_text.splitlines(keepends=True)
    before_cmake = read(BEFORE_CMAKE)
    before_verify = read(BEFORE_VERIFY)

    check(sha(before_text.encode()) == EXPECTED_BEFORE_SHA, "E1a before 副本 == P1-S1 after 基线（sha256）")
    check(sha(AFTER_H.read_bytes()) == EXPECTED_H_SHA and AFTER_H.read_bytes() == BEFORE_H.read_bytes(),
          "E1b 冻结头 src/include/replication/tcp_transport.h 零 diff（sha256 相等）")
    check(WIRE_CPP.is_file() and WIRE_H.is_file(), "E1c 新增文件存在（wire_codec.cpp / wire_codec_internal.h）")
    check(wire_h.split("\n").count("#pragma once") == 1, "E1d wire_codec_internal.h 恰有 1 个 #pragma once")

    # 定位 before 的 wire 块：第 59 行（`//===` + `// Wire format v2`）到 DecodeRequestVoteReply 的 `}`，
    # 外加其后与 tls_server_thread 注释之间的 1 个空行（= 第 958 行，随块删除）。
    block_start = -1
    for i in range(len(before_lines) - 1):
        if before_lines[i].startswith("//===") and "Wire format v2" in before_lines[i + 1]:
            block_start = i
            break
    tls_line = find_line(before_lines, lambda ln: ln.startswith("thread_local const ReplicaServer *tls_server_thread"), "tls_server_thread")
    tls_comment = tls_line
    while before_lines[tls_comment].strip() != "/**":
        tls_comment -= 1
    block_end = tls_comment - 2
    for cls, (s, e) in {
        "块起点": (block_start, block_start),
        "块终点": (block_end, block_end),
    }.items():
        pass
    removed = "".join(before_lines[block_start : tls_comment])  # 59..958（含块后空行）
    moved_block = "".join(before_lines[block_start : block_end + 1])  # 59..957（不含尾空行）
    expected_rem = "".join(before_lines[:block_start] + before_lines[tls_comment:])
    evidence.append(f"removed_range = 第 {block_start + 1}-{tls_comment} 行（含块后 1 个空行，共 {tls_comment - block_start} 行）")
    print(f"      wire 块：before 第 {block_start + 1}-{block_end + 1} 行（{block_end - block_start + 1} 行）+ 尾空行")

    # ── E2 tcp_transport.cpp：删除块 + 1 include + 2 注释 + N using，其余逐字节相等 ──
    using_lines = [ln for ln in after_text.splitlines(keepends=True) if ln.startswith("using tcp_internal::")]
    new_using = [ln for ln in using_lines if ln.split("::", 1)[1].rstrip(";\n") not in {
        "CloseSocket", "ConnectSocket", "EnsureWinsock", "kAcceptPollMs", "kAppendTimeoutMs",
        "kConnectTimeoutMs", "kInvalidSocket", "kSocketTimeoutMs", "kVoteTimeoutMs", "RecvAll",
        "SendAll", "SetNoDelay", "SetSocketTimeouts", "ShutdownSocket", "Socket", "SocketTimeoutScope",
        "WaitReadable",
    }]
    s2_comment = [ln for ln in after_text.splitlines() if ln.startswith("// P1-S2（49b §3.4）：wire 编解码（帧")]
    check(len(s2_comment) == 1, "E2a tcp_transport.cpp 有 1 行 P1-S2 using 段注释", str(len(s2_comment)))
    check(len(new_using) == 48, "E2b tcp_transport.cpp 新增 48 行显式 using（wire 符号）", str(len(new_using)))
    inc = [ln for ln in after_text.splitlines() if ln.strip() == '#include "wire_codec_internal.h"']
    check(len(inc) == 1, "E2c tcp_transport.cpp 有 1 行 wire_codec_internal.h include", str(len(inc)))

    # 用「删除块 + 插入固定行」逐字节重建 after，证明没有别的改动。
    rebuilt = expected_rem
    rebuilt = rebuilt.replace('#include "socket_internal.h"\n', '#include "socket_internal.h"\n#include "wire_codec_internal.h"\n', 1)
    anchor = "using tcp_internal::WaitReadable;\n"
    insert = (
        "// P1-S2（49b §3.4）：wire 编解码（帧 + 42 组 Encode/Decode + FillAppendEntries）搬到\n"
        "// tcp_internal；显式 using 保持原调用点逐字不变。\n"
        + "".join(sorted(new_using, key=lambda s: s.split("::", 1)[1]))
    )
    inserted = rebuilt.replace(anchor, anchor + insert, 1)
    check(inserted == after_text, "E2d after == before 删除 wire 块 + 1 include + 2 注释 + 48 using（逐字节重建）",
          f"len {len(inserted)} vs {len(after_text)}" if inserted != after_text else "")

    # ── E3 43/43（+3）函数体逐字节 / 逐 token 相等 ─────────────────────────
    before_fns = {}
    for name, definition in split_functions(moved_block):
        before_fns[name] = definition
    after_fns = {}
    for name, definition in split_functions(wire_cpp):
        after_fns[name] = definition
    codec = [n for n in before_fns if n.startswith(("Encode", "Decode"))]
    pure = sorted(set(codec) | {"FillAppendEntries"})
    all_names = sorted(before_fns)
    print(f"      before 函数 {len(before_fns)} 个：42 Encode/Decode + {len(before_fns) - len(codec)} 其他")
    tsv_rows = ["name\tkind\tverbatim\tbody_tokens\tbefore_bytes\tsha256"]
    same_bytes = 0
    same_tokens = 0
    for name in all_names:
        b = before_fns.get(name)
        a = after_fns.get(name)
        kind = "pure-wire-43" if name in pure else "frame-io"
        if b is None or a is None:
            check(False, f"E3 {name} 函数未同时出现在 before/after")
            continue
        same_b = b == a
        same_t = toks(b) == toks(a)
        if same_b:
            same_bytes += 1
        if same_t:
            same_tokens += 1
        tsv_rows.append(
            f"{name}\t{kind}\t{'byte+token' if same_b and same_t else ('token' if same_t else 'DIFF')}\t"
            f"{len(toks(b))}\t{len(b.encode('utf-8'))}\t{sha(b.encode('utf-8'))}"
        )
    check(len(pure) == 43, "E3a 纯 wire 函数恰好 43 个（42 组 Encode/Decode + FillAppendEntries）", str(len(pure)))
    check(all(n in after_fns for n in pure), "E3b 43 个纯 wire 函数全部出现在 wire_codec.cpp")
    check(same_bytes == 46 and same_tokens == 46, f"E3c 46/46 函数定义逐字节相等（43 纯 wire + 3 帧函数）",
          f"byte={same_bytes}, token={same_tokens}")
    pure_bytes = sum(1 for n in pure if before_fns.get(n) == after_fns.get(n))
    pure_tokens_ok = sum(1 for n in pure if toks(before_fns[n]) == toks(after_fns[n]))
    check(pure_bytes == 43 and pure_tokens_ok == 43, "E3d 43/43 纯 wire 函数体逐字节 + 逐 token 相等",
          f"byte={pure_bytes}, token={pure_tokens_ok}")
    pure_tokens = sum(len(toks(before_fns[n])) for n in pure)
    evidence.append(f"43 纯 wire 函数 tokens = {pure_tokens}；46 函数总 tokens = {sum(len(toks(before_fns[n])) for n in all_names)}")
    (ROLL / "_meta/evidence/function_equivalence.tsv").write_bytes(
        ("\n".join(tsv_rows) + "\n").encode("utf-8")
    )

    # 声明：header 里 46 个声明 token == before 定义签名 token + `;`
    h_tokens = toks(wire_h)
    decl_ok = 0
    for name in all_names:
        sig = sig_of(before_fns[name])
        decl = sig + ";"
        dt = toks(decl)
        if any(h_tokens[i : i + len(dt)] == dt for i in range(len(h_tokens) - len(dt) + 1)):
            decl_ok += 1
    check(decl_ok == 46, "E3e wire_codec_internal.h 46/46 声明 token 与 before 定义签名一致", f"{decl_ok}/46")
    decl_count = len(re.findall(r"(?m)^auto \w+\(", wire_h))
    check(decl_count == 46, "E3f wire_codec_internal.h 恰好 46 个函数声明", str(decl_count))

    # ── E4 常量 / MsgType / ByteWriter / ByteReader token 等价 ─────────────
    const_marker = block_start
    const_end = find_line(before_lines, lambda ln: "constexpr std::size_t kAppendFrameReserveBytes" in ln, "wire 常量结束", const_marker)
    constants_before = "".join(before_lines[const_marker : const_end + 1])
    cpp_comment = wire_cpp.find("// Wire format v2")
    cpp_start = wire_cpp.rfind("//===", 0, cpp_comment) if cpp_comment > 0 else -1
    cpp_const_end_marker = "constexpr std::size_t kAppendFrameReserveBytes = 256U * 1024U;"
    cpp_const_end = wire_cpp.find(cpp_const_end_marker)
    constants_after = wire_cpp[cpp_start : cpp_const_end + len(cpp_const_end_marker)]
    check(toks(constants_before) == toks(constants_after), "E4a wire 常量块逐 token 相等（kMagic/kProtocolVersion/帧/上限常量）")
    for line in [
        "constexpr uint32_t kMagic = 0x314C5242;",
        "constexpr uint8_t kProtocolVersion = 3;",
        "constexpr size_t kFrameHeaderBytes = 12;",
        "constexpr uint32_t kMaxBodyBytes = 8U * 1024U * 1024U;",
        "constexpr uint32_t kMaxEntriesPerRequest = 4096;",
        "constexpr uint32_t kMaxPayloadBytes = 1U * 1024U * 1024U;",
        "constexpr uint32_t kMaxSnapshotChunkBytes = 64U * 1024U;",
        "constexpr std::size_t kAppendEntryOverheadBytes = 16;",
        "constexpr std::size_t kAppendFrameReserveBytes = 256U * 1024U;",
    ]:
        check(line in wire_cpp, f"E4b 常量行逐字出现在 wire_codec.cpp：`{line}`")
    enum_before = find_class_or_enum(moved_block, "enum class MsgType : uint8_t {")
    enum_after = find_class_or_enum(wire_h, "enum class MsgType : uint8_t {")
    check(toks(enum_before) == toks(enum_after), "E4c MsgType 枚举（含 C6 版本协商 23/24）逐 token 相等")
    enum_pairs = re.findall(r"(k\w+) = (\d+),", enum_before)
    enum_pairs_after = re.findall(r"(k\w+) = (\d+),", enum_after)
    check(len(enum_pairs) == 24 and enum_pairs == enum_pairs_after,
          "E4d MsgType 24 项编号表与 before 完全一致", f"before={len(enum_pairs)} after={len(enum_pairs_after)}")
    writer_before = find_class_or_enum(moved_block, "/** 只负责按小端写字节")
    writer_after = find_class_or_enum(wire_h, "/** 只负责按小端写字节")
    check(writer_before == writer_after, "E4e ByteWriter（逐字）在 wire_codec_internal.h")
    reader_before = find_class_or_enum(moved_block, "/** 只负责按小端读字节")
    reader_after = find_class_or_enum(wire_cpp, "/** 只负责按小端读字节")
    check(reader_before == reader_after, "E4f ByteReader（逐字）在 wire_codec.cpp")

    # ── E5 帧格式不变量（S5 语义，直接在 Python 里算） ─────────────────────
    cpp_files = sorted((ROOT / "src/replication").glob("*.cpp"))
    magic_writes = sum(p.read_text(encoding="utf-8").count("frame.PutU32(kMagic);") for p in cpp_files)
    check(magic_writes == 1, "E5a 全仓 src/replication/*.cpp 中 `frame.PutU32(kMagic);` 恰好 1 处", str(magic_writes))
    wf_start = wire_cpp.find("auto WriteFrame(")
    wf_open = wire_cpp.find("{", wf_start)
    _, wf_close = brace_block(wire_cpp, wf_open)
    wf_body = wire_cpp[wf_open : wf_close + 1]
    order = [
        wf_body.find(f"frame.PutU32(kMagic);"),
        wf_body.find(f"frame.PutU8(kProtocolVersion);"),
        wf_body.find(f"frame.PutU8(static_cast<uint8_t>(type));"),
        wf_body.find(f"frame.PutU16(0);"),
        wf_body.find(f"frame.PutU32(static_cast<uint32_t>(body.Size()));"),
        wf_body.find(f"frame.PutBytes(body.Data().data(), body.Size());"),
    ]
    check(all(x >= 0 for x in order) and order == sorted(order),
          "E5b 帧头写入顺序 magic→version→type→reserved→body_len→body 不变", str(order))
    rf_start = wire_cpp.find("auto ReadFrame(")
    rf_open = wire_cpp.find("{", rf_start)
    _, rf_close = brace_block(wire_cpp, rf_open)
    rf_body = wire_cpp[rf_open : rf_close + 1]
    check("if (magic != kMagic || version != kProtocolVersion) {" in rf_body, "E5c 帧头 magic/version 校验逻辑不变")

    # ── E6 tcp_transport.cpp 残留检查 + using 集合 == 使用集合 ─────────────
    after_no_using = "\n".join(
        ln for ln in after_text.splitlines()
        if not ln.startswith("using tcp_internal::") and not ln.startswith("// P1-S2（49b §3.4）：wire 编解码（帧")
        and not ln.startswith("// tcp_internal；显式 using 保持原调用点逐字不变。")
    )
    leftovers = [n for n in all_names if re.search(r"(?m)^(auto|void) " + re.escape(n) + r"\(", after_no_using)]
    check(not leftovers, "E6a tcp_transport.cpp 不再残留任何 wire 函数定义", str(leftovers[:3]))
    for stale in ["enum class MsgType", "class ByteWriter", "class ByteReader", "constexpr uint32_t kMagic"]:
        check(stale not in after_no_using, f"E6b tcp_transport.cpp 不再残留 `{stale}`")
    check(after_no_using.count("thread_local const ReplicaServer *tls_server_thread = nullptr;") == 1,
          "E6c tls_server_thread 仍留在 tcp_transport.cpp（S3 才搬，S2 不动）")
    # 剩余代码实际使用的 moved 符号（去注释）
    moved_symbols = set(all_names) | {"MsgType", "ByteWriter", "ByteReader"}
    code_tokens = set(toks(after_no_using))
    used = sorted(n for n in moved_symbols if n in code_tokens)
    using_names = sorted({ln.split("::", 1)[1].rstrip(";\n") for ln in new_using})
    check(set(using_names) == set(used), "E6d 48 行 using 集合 == after 剩余代码实际使用的 wire 符号集合",
          f"using={len(using_names)} used={len(used)} extra={sorted(set(using_names) - set(used))} missing={sorted(set(used) - set(using_names))}")
    check(len(using_names) == 48, "E6e using 符号数 = 48（MsgType/ByteWriter/WriteFrame/ReadFrame/ConstantTimeEquals/FillAppendEntries + 42 codec）",
          str(len(using_names)))
    check("raft_node_.Deps().fill_append_entries = &FillAppendEntries;" in after_no_using,
          "E6f FillAppendEntries 在 ctor 里仍以 `&FillAppendEntries` 引用（调用点不变）")

    # ── E7 CMakeLists.txt = before + 3 行 ────────────────────────────────
    after_cmake = read(AFTER_CMAKE)
    cmake_insert = (
        "  # P1-S2（49b §3.4）：wire 编解码（帧头 + 42 组 Encode/Decode + FillAppendEntries）。\n"
        "  # 声明在 wire_codec_internal.h；常量/帧格式/函数体逐字搬自拆分前的 tcp_transport.cpp。\n"
        "  wire_codec.cpp\n"
    )
    anchor_cmake = "  ${BUSTUB_SOCKET_SOURCES}\n"
    rebuilt_cmake = before_cmake.replace(anchor_cmake, anchor_cmake + cmake_insert, 1)
    check(after_cmake == rebuilt_cmake, "E7a CMakeLists.txt == before + 3 行（2 注释 + wire_codec.cpp）逐字节")
    check(after_cmake.count("wire_codec.cpp") == 1, "E7b CMakeLists.txt 中 wire_codec.cpp 恰好 1 处")
    check(after_cmake.count("target_sources") == 0 and "tcp_transport.cpp" in after_cmake,
          "E7c CMake 仍保留 tcp_transport.cpp（拆分不改旧源）")

    # ── E8 verify_dir1.sh S5 重指（断言不变） ────────────────────────────
    after_verify = read(AFTER_VERIFY)
    check('local transport="src/replication/wire_codec.cpp"' in after_verify,
          "E8a verify_dir1.sh S5 的 transport 路径已重指 wire_codec.cpp")
    s5_before = before_verify[before_verify.find("static_gate_wire()") : before_verify.find("# ───────────────────────────── S6")]
    s5_after = after_verify[after_verify.find("static_gate_wire()") : after_verify.find("# ───────────────────────────── S6")]
    after_norm = s5_after.replace("wire_codec.cpp", "tcp_transport.cpp")
    after_norm = "\n".join(ln for ln in after_norm.splitlines() if "本组断言条件不变" not in ln)
    check(toks(s5_before) == toks(after_norm),
          "E8b S5 断言条件逐 token 未改（仅 transport 路径/提示文字 + 1 行注释）",
          f"before {len(toks(s5_before))} vs after {len(toks(after_norm))} tokens" if toks(s5_before) != toks(after_norm) else "")
    # 逐行 diff 统计
    import difflib
    diff = [
        ln
        for ln in difflib.unified_diff(before_verify.splitlines(), after_verify.splitlines(), lineterm="")
        if ln.startswith(("+", "-")) and not ln.startswith(("+++", "---"))
    ]
    check(len(diff) == 7, "E8c verify_dir1.sh 仅 7 行差异（路径 1-/1+、2 条提示文字 2-/2+、1 行说明注释）", f"diff={len(diff)}")
    evidence.append("verify_dir1.sh diff: " + "; ".join(diff))

    # ── E9 行数 / token 账 ───────────────────────────────────────────────
    def stats(label: str, text: str) -> None:
        evidence.append(
            f"{label}: 行={text.count(chr(10))} 字节={len(text.encode('utf-8'))} tokens={len(toks(text))}"
        )

    stats("tcp_transport.cpp before", before_text)
    stats("tcp_transport.cpp after ", after_text)
    stats("wire 块 removed        ", moved_block)
    stats("wire_codec.cpp         ", wire_cpp)
    stats("wire_codec_internal.h  ", wire_h)
    added_tokens = toks('#include "wire_codec_internal.h"\n' + "".join(new_using))
    before_t = toks(before_text)
    after_t = toks(after_text)
    moved_t = toks(moved_block)
    check(len(before_t) == len(after_t) + len(moved_t) - len(added_tokens),
          "E9a token 守恒：before = after + 被搬块 − 新增 include/using",
          f"{len(before_t)} vs {len(after_t)}+{len(moved_t)}-{len(added_tokens)}")
    evidence.append(
        f"新文件 token 合计 = {len(toks(wire_cpp)) + len(toks(wire_h))}"
        f"（wire_codec.cpp={len(toks(wire_cpp))} + wire_codec_internal.h={len(toks(wire_h))}）"
    )

    # ── E10 未做 S3：ReplicaServer / TcpTransport / tls_server_thread 原封不动 ──
    def member_defs(text: str) -> list[str]:
        return sorted(
            re.findall(r"(?m)^(?:auto|void)? ?(?:ReplicaServer|TcpTransport|SocketHandle)::[A-Za-z_]+", text)
        )

    check(member_defs(before_text) == member_defs(after_text),
          "E10a ReplicaServer/TcpTransport/SocketHandle 成员函数定义集合与 before 完全一致（S3 未动）",
          f"before={len(member_defs(before_text))} after={len(member_defs(after_text))}")
    check(after_text.count("tls_server_thread") == before_text.count("tls_server_thread"),
          "E10b tls_server_thread 出现次数不变（S3 才搬）", f"{after_text.count('tls_server_thread')}")
    for s3_file in ["src/replication/replica_server.cpp", "src/replication/replica_server_internal.h",
                    "src/replication/replica_server_serve.cpp"]:
        check(not (ROOT / s3_file).exists(), f"E10c S3 新文件未创建：{s3_file}")

    # 汇总
    print()
    for line in evidence:
        print("  [info] " + line)
    (ROLL / "_meta/evidence/token_accounting.txt").write_bytes(
        ("\n".join(evidence) + "\n").encode("utf-8")
    )
    print(f"\n[equiv] checks: PASS={len(passes)} FAIL={len(failures)}")
    if failures:
        print("[equiv] RESULT: FAIL")
        for f in failures:
            print("  - " + f)
        return 1
    print("[equiv] RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
