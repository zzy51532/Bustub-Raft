#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S2 落盘脚本：把 tcp_transport.cpp 的 wire 编解码层拆到
wire_codec_internal.h + wire_codec.cpp（49b §3.4）。

本脚本**只做机械搬移**：

  before tcp_transport.cpp（P1-S1 after，2561 行）
    57  namespace {
    59-89   [Wire format v2 注释 + wire 常量]
    90-118  [MsgType]
    120-147 [ByteWriter]
    149-233 [ByteReader]
    235-957 [46 个 wire 函数：42 Encode/Decode + FillAppendEntries + 帧读写/常量时间比较]
    959-967 [tls_server_thread 注释，留在原文件]
    968     thread_local const ReplicaServer *tls_server_thread = nullptr;  （S3 才搬）
    970  }  // namespace

  after:
    wire_codec_internal.h   = MsgType + ByteWriter + 46 个函数声明（tcp_internal）
    wire_codec.cpp          = 常量块 + ByteReader + 46 个函数体（逐字，tcp_internal）
    tcp_transport.cpp       = 删除 59~958 行 + 加 1 行 include + 48 行显式 using
    src/replication/CMakeLists.txt = 加 wire_codec.cpp 源
    scripts/linux/verify_dir1.sh   = S5 transport 路径重指 wire_codec.cpp

不重排其余文本、不改任何调用点、不改任何函数体。拆分前文件取自
``artifacts/rollback/P1_S2_20261202/files/``（S1-after 逐字节副本），
先断言工作区文件与该副本一致（before 基线）。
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
TARGET_TCP = ROOT / "src/replication/tcp_transport.cpp"
TARGET_CMAKE = ROOT / "src/replication/CMakeLists.txt"
TARGET_VERIFY = ROOT / "scripts/linux/verify_dir1.sh"
WIRE_CPP = ROOT / "src/replication/wire_codec.cpp"
WIRE_H = ROOT / "src/replication/wire_codec_internal.h"

EXPECTED_BEFORE_TCP_SHA = "b20d5e1d5b1e4fde553897dc79c7c3a5d2611eef6adee5262764cb1430455df4"
EXPECTED_BEFORE_CMAKE_SHA = "a93a5e22d1fcd2ef587c8205ba079d48add7722bc4f37a53d21d0739873e0421"
EXPECTED_BEFORE_VERIFY_SHA = "ae94c60a21c819c75a44013b753776c7c15158f119b093d9f44c67663253dc7d"

WIRE_CPP_HEADER = """\
//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wire_codec.cpp
//
// Identification: src/replication/wire_codec.cpp
//
// P1-S2（49b §3.4）：wire 编解码实现（帧头 + 42 组 Encode/Decode + FillAppendEntries）。
//
// 本文件的常量块、ByteReader、以及全部函数体逐字来自拆分前的 tcp_transport.cpp；
// 声明（MsgType / ByteWriter / 46 个函数）在 wire_codec_internal.h，两者同属
// `bustub::replication::tcp_internal`。帧格式（magic/version/type/reserved/body_len/body）
// 与 wire 常量一个字节都没动。
//
//===----------------------------------------------------------------------===//

#include "wire_codec_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>  // NOLINT  // memcpy
#include <string>
#include <string_view>
#include <vector>

#include "replication/client_messages.h"
#include "replication/log_store.h"
#include "replication/raft_messages.h"
#include "socket_internal.h"

namespace bustub::replication::tcp_internal {

"""

WIRE_CPP_FOOTER = """\
}  // namespace bustub::replication::tcp_internal
"""

WIRE_H_HEADER = """\
//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wire_codec_internal.h
//
// Identification: src/replication/wire_codec_internal.h
//
// P1-S2（49b §3.4）：wire 编解码的内部声明层。
//
// 本文件只放跨 TU 共用的 wire 类型与声明：
//   - `MsgType`：帧类型编号（wire 字节级的唯一真源，编号只追加、既有 1..24 不动）；
//   - `ByteWriter`：小端写字节器（tcp_transport.cpp 组装 frame body 用）；
//   - 46 个 wire 函数声明：42 组 Encode/Decode + FillAppendEntries + 帧读写/常量时间比较。
// 实现（常量/帧格式/函数体）逐字放在 `wire_codec.cpp`；`ByteReader` 只被实现使用，
// 因此留在实现文件里，不进本头。
//
// 内部层：不属于 61 条兼容 API（`src/include/replication/tcp_transport.h` 零改动）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "replication/client_messages.h"
#include "replication/log_store.h"
#include "replication/raft_messages.h"
#include "socket_internal.h"

namespace bustub::replication::tcp_internal {

"""

WIRE_H_FOOTER = """\
}  // namespace bustub::replication::tcp_internal
"""

S2_USING_COMMENT = """\
// P1-S2（49b §3.4）：wire 编解码（帧 + 42 组 Encode/Decode + FillAppendEntries）搬到
// tcp_internal；显式 using 保持原调用点逐字不变。
"""

CMake_INSERT = """\
  # P1-S2（49b §3.4）：wire 编解码（帧头 + 42 组 Encode/Decode + FillAppendEntries）。
  # 声明在 wire_codec_internal.h；常量/帧格式/函数体逐字搬自拆分前的 tcp_transport.cpp。
  wire_codec.cpp
"""

VERIFY_INSERTS = [
    (
        '  local transport="src/replication/tcp_transport.cpp"\n',
        '  # P1-S2（49b §3.4）：wire 编解码已搬到 wire_codec.cpp；本组断言条件不变，只重指读取路径。\n'
        '  local transport="src/replication/wire_codec.cpp"\n',
    ),
]


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def fail(msg: str) -> None:
    print("FAIL: " + msg)
    sys.exit(1)


def find_line(lines: list[str], pred, what: str, start: int = 0) -> int:
    for i in range(start, len(lines)):
        if pred(lines[i]):
            return i
    fail(f"找不到 {what}")
    raise AssertionError


def main() -> int:
    dry = "--dry-run" in sys.argv[1:]

    before_tcp = BEFORE_TCP.read_bytes()
    target_tcp = TARGET_TCP.read_bytes()
    before_cmake = BEFORE_CMAKE.read_bytes()
    target_cmake = TARGET_CMAKE.read_bytes()
    before_verify = BEFORE_VERIFY.read_bytes()
    target_verify = TARGET_VERIFY.read_bytes()

    # ── 0) before 基线断言 ────────────────────────────────────────────────
    if sha(before_tcp) != EXPECTED_BEFORE_TCP_SHA:
        fail("P1-S2 before 副本 tcp_transport.cpp sha256 与登记不符")
    if target_tcp != before_tcp:
        fail("工作区 tcp_transport.cpp 与 P1-S2 before 副本不一致（先确认基线）")
    if sha(before_cmake) != EXPECTED_BEFORE_CMAKE_SHA or target_cmake != before_cmake:
        fail("工作区/副本 CMakeLists.txt 与 P1-S2 before 基线不一致")
    if sha(before_verify) != EXPECTED_BEFORE_VERIFY_SHA or target_verify != before_verify:
        fail("工作区/副本 verify_dir1.sh 与 P1-S2 before 基线不一致")
    for p in (WIRE_CPP, WIRE_H):
        if p.exists():
            fail(f"{p.relative_to(ROOT)} 已存在（本脚本只从干净 before 状态落盘）")

    text = before_tcp.decode("utf-8")
    lines = text.splitlines(keepends=True)

    # ── 1) 定位 wire 块（1-based 行号打印用 +1） ─────────────────────────
    ns_anon = find_line(lines, lambda ln: ln.rstrip("\n") == "namespace {", "匿名命名空间起点")
    block_start = -1
    for i in range(ns_anon, len(lines) - 1):
        if lines[i].startswith("//===") and "Wire format v2" in lines[i + 1]:
            block_start = i
            break
    if block_start < 0:
        fail("找不到 Wire format v2 注释起点")

    tls_line = find_line(lines, lambda ln: ln.startswith("thread_local const ReplicaServer *tls_server_thread"), "tls_server_thread")
    # tls 注释块开头（`/**`）向前跳过 B6/T05 注释，得到块后第一个空行
    tls_comment_start = tls_line
    while lines[tls_comment_start].strip() != "/**":
        tls_comment_start -= 1
    block_end = tls_comment_start - 2  # block_end+1 为块后空行
    if lines[block_end].strip() != "}":
        fail(f"wire 块末尾应为 `}}`，实际 {lines[block_end]!r}")
    if lines[block_end + 1].strip() != "":
        fail("wire 块与 tls_server_thread 注释之间应恰有一个空行")

    block = lines[block_start : block_end + 1]
    print(f"[apply] wire 块：tcp_transport.cpp 第 {block_start + 1}-{block_end + 1} 行（{len(block)} 行）")

    # ── 2) 块内切分：常量 / MsgType / ByteWriter / ByteReader / 函数 ──────
    enum_start = find_line(block, lambda ln: ln.startswith("enum class MsgType : uint8_t {"), "MsgType 定义")
    enum_end = find_line(block, lambda ln: ln.strip() == "};", "MsgType 结束", enum_start)
    writer_comment = find_line(block, lambda ln: "只负责按小端写字节" in ln, "ByteWriter 注释")
    writer_end = find_line(block, lambda ln: ln.strip() == "};", "ByteWriter 结束", writer_comment)
    reader_comment = find_line(block, lambda ln: "只负责按小端读字节" in ln, "ByteReader 注释")
    const_doc_start = 0  # 块首 = Wire format v2 注释
    const_end = find_line(block, lambda ln: "constexpr std::size_t kAppendFrameReserveBytes" in ln, "wire 常量结尾")
    if lines[block_start + const_end + 1].strip() != "":
        fail("wire 常量块后应有一个空行")

    for i in (enum_start, enum_end, writer_comment, writer_end, reader_comment, const_end):
        if i is None:
            fail("块内切分失败")
    if not (const_end < enum_start < enum_end < writer_comment < writer_end < reader_comment):
        fail("块内顺序不符合预期（常量 → MsgType → ByteWriter → ByteReader）")

    const_block = block[const_doc_start : const_end + 2]  # 注释+常量+尾空行
    enum_block = block[enum_start : enum_end + 1]
    writer_block = block[writer_comment : writer_end + 1]
    reader_and_funcs = block[reader_comment:]  # ByteReader + 46 函数（到块尾 `}`）

    # 43 个“纯 wire”函数 = 42 codec + FillAppendEntries；其余 3 = 帧读/写/常量时间比较。
    fn_starts: list[int] = []
    for i, ln in enumerate(block):
        if i < reader_comment:
            continue
        m = re.match(r"^(auto|void) (\w+)\(", ln)
        if m:
            fn_starts.append(i)
    fn_names = [re.match(r"^(auto|void) (\w+)\(", block[i]).group(2) for i in fn_starts]
    codec = [n for n in fn_names if n.startswith(("Encode", "Decode"))]
    special = [n for n in fn_names if n not in codec]
    pure_wire = [n for n in codec if n.startswith(("Encode", "Decode"))] + ["FillAppendEntries"]
    if (
        len(fn_names) != 46
        or len(codec) != 42
        or sorted(special) != ["ConstantTimeEquals", "FillAppendEntries", "ReadFrame", "WriteFrame"]
    ):
        fail(f"函数集合不符合预期：total={len(fn_names)} codec={len(codec)} special={special}")
    if len(pure_wire) != 43:
        fail(f"43 个纯 wire 函数计数不符：{len(pure_wire)}")

    # 函数体逐字块：从定义行到匹配的列 0 `}`（块内函数之间恰有一个空行）
    fn_blocks: dict[str, str] = {}
    for idx, start in enumerate(fn_starts):
        end = start
        while block[end].rstrip("\n") != "}":
            end += 1
            if end >= len(block):
                fail(f"函数 {fn_names[idx]} 找不到结尾 `}}`")
        fn_blocks[fn_names[idx]] = "".join(block[start : end + 1])
        if idx + 1 < len(fn_starts) and block[end + 1].strip() != "":
            fail(f"函数 {fn_names[idx]} 与下一个函数之间应恰有一个空行")

    # 每个函数一行签名（否则生成声明需要折行，脚本不支持）
    for name, blk in fn_blocks.items():
        first = blk.split("\n", 1)[0]
        if not first.rstrip().endswith("{") or first.count("(") != first.count(")"):
            fail(f"函数 {name} 的签名不是单行完整形式：{first!r}")

    # ── 3) 生成 wire_codec_internal.h ─────────────────────────────────────
    decls = []
    for name in fn_names:
        sig = fn_blocks[name].split("\n", 1)[0].rstrip()
        if not sig.endswith(" {"):
            fail(f"函数 {name} 签名行不以 ` {{` 结尾：{sig!r}")
        decls.append(sig[: -len(" {")] + ";\n")

    decl_comment = (
        "// ── wire 函数声明（42 组 Encode/Decode + FillAppendEntries + 帧读写/常量时间比较）──\n"
        "// 函数体逐字在 wire_codec.cpp；调用方 tcp_transport.cpp 通过显式 using 保持原调用点不变。\n"
    )
    header_text = (
        WIRE_H_HEADER
        + "".join(enum_block)
        + "\n"
        + "".join(writer_block)
        + "\n"
        + decl_comment
        + "".join(decls)
        + "\n"
        + WIRE_H_FOOTER
    )

    # ── 4) 生成 wire_codec.cpp ────────────────────────────────────────────
    cpp_text = WIRE_CPP_HEADER + "".join(const_block) + "".join(reader_and_funcs) + "\n" + WIRE_CPP_FOOTER

    # ── 5) 改 tcp_transport.cpp：删块 + include + 显式 using ──────────────
    out_lines = lines[:block_start] + lines[tls_comment_start:]
    # include：接在 "socket_internal.h" 之后（IncludeBlocks: Preserve，块内按字典序）
    inc_idx = find_line(out_lines, lambda ln: ln.strip() == '#include "socket_internal.h"', "socket_internal.h include")
    out_lines = out_lines[: inc_idx + 1] + ['#include "wire_codec_internal.h"\n'] + out_lines[inc_idx + 1 :]

    # 剩下的 tcp_transport.cpp 里仍然使用的 wire 符号 = 需要的显式 using（逐符号机械核对，
    # 不写死名单；s2_equiv.py 会再独立核对一次“using 集合 == 使用集合”）。
    moved_names = fn_names + ["MsgType", "ByteWriter", "ByteReader"] + [
        "kMagic",
        "kProtocolVersion",
        "kFrameHeaderBytes",
        "kMaxBodyBytes",
        "kMaxEntriesPerRequest",
        "kMaxPayloadBytes",
        "kMaxSnapshotChunkBytes",
        "kAppendEntryOverheadBytes",
        "kAppendFrameReserveBytes",
    ]
    remaining_text = "".join(out_lines)
    used_names = sorted(n for n in moved_names if re.search(r"\b" + re.escape(n) + r"\b", remaining_text))
    if not {"MsgType", "ByteWriter", "WriteFrame", "ReadFrame"}.issubset(set(used_names)):
        fail(f"tcp_transport.cpp 仍在使用的基础 wire 符号缺失：{used_names}")
    using_lines = "".join(f"using tcp_internal::{n};\n" for n in used_names)
    using_block = S2_USING_COMMENT + using_lines
    # using：接在 P1-S1 的最后一行 using 之后
    last_using = max(i for i, ln in enumerate(out_lines) if ln.startswith("using tcp_internal::"))
    out_lines = out_lines[: last_using + 1] + [using_block] + out_lines[last_using + 1 :]
    tcp_text = "".join(out_lines)

    # ── 6) 改 CMakeLists.txt：加 wire_codec.cpp ──────────────────────────
    cmake_lines = before_cmake.decode("utf-8").splitlines(keepends=True)
    sock_src = find_line(cmake_lines, lambda ln: ln.strip() == "${BUSTUB_SOCKET_SOURCES}", "BUSTUB_SOCKET_SOURCES")
    cmake_out = cmake_lines[: sock_src + 1] + [CMake_INSERT] + cmake_lines[sock_src + 1 :]
    cmake_text = "".join(cmake_out)

    # ── 7) 改 verify_dir1.sh：S5 路径重指（断言条件不动） ────────────────
    verify_text = before_verify.decode("utf-8")
    for old, new in VERIFY_INSERTS:
        if verify_text.count(old) != 1:
            fail(f"verify_dir1.sh 中待替换行不唯一：{old!r}")
        verify_text = verify_text.replace(old, new, 1)
    # S5b/S5c 的失败提示文字里的旧文件名同步（不是断言条件）
    for old_msg, new_msg in [
        ('fail "S5b tcp_transport.cpp 的 kMagic', 'fail "S5b wire_codec.cpp 的 kMagic'),
        ('fail "S5c tcp_transport.cpp 的 wire kProtocolVersion', 'fail "S5c wire_codec.cpp 的 wire kProtocolVersion'),
    ]:
        if verify_text.count(old_msg) != 1:
            fail(f"verify_dir1.sh 中提示文字不唯一：{old_msg!r}")
        verify_text = verify_text.replace(old_msg, new_msg, 1)

    # ── 8) 落盘 ──────────────────────────────────────────────────────────
    report = {
        "block_lines": f"{block_start + 1}-{block_end + 1}",
        "block_count": len(block),
        "functions_total": len(fn_names),
        "codec_pairs": len(codec) // 2,
        "pure_wire_43": len(pure_wire),
        "using_count": len(used_names),
        "wire_h_lines": header_text.count("\n"),
        "wire_cpp_lines": cpp_text.count("\n"),
        "tcp_before_lines": len(lines),
        "tcp_after_lines": tcp_text.count("\n"),
    }
    print("[apply] " + ", ".join(f"{k}={v}" for k, v in report.items()))

    if dry:
        print("[apply] DRY-RUN：未写任何文件")
        return 0

    # 全部以 UTF-8 + LF 落盘（仓库源文件是 LF；Windows 上 write_text 会把 \n 折成 CRLF，
    # 那样会造成"全文件行尾改动"的假 diff，所以统一走 write_bytes）。
    def write_lf(path: pathlib.Path, text: str) -> None:
        path.write_bytes(text.encode("utf-8"))

    write_lf(WIRE_H, header_text)
    write_lf(WIRE_CPP, cpp_text)
    write_lf(TARGET_TCP, tcp_text)
    write_lf(TARGET_CMAKE, cmake_text)
    write_lf(TARGET_VERIFY, verify_text)

    # 证据：被搬走的原始区段 + 函数清单
    meta = ROLL / "_meta"
    write_lf(meta / "moved_wire_block.txt", "".join(block))
    write_lf(
        meta / "moved_functions.tsv",
        "name\tkind\tbefore_line\tbody_lines\tbody_bytes\tsha256\n"
        + "".join(
            f"{name}\t{'pure-wire-43' if name in pure_wire else 'frame-io'}\t{block_start + fn_starts[i] + 1}\t"
            f"{fn_blocks[name].count(chr(10))}\t{len(fn_blocks[name].encode('utf-8'))}\t"
            f"{sha(fn_blocks[name].encode('utf-8'))}\n"
            for i, name in enumerate(fn_names)
        ),
    )
    write_lf(meta / "after_tcp_transport.sha256", sha(TARGET_TCP.read_bytes()) + "\n")
    write_lf(meta / "after_cmake.sha256", sha(TARGET_CMAKE.read_bytes()) + "\n")
    write_lf(meta / "after_verify_dir1.sha256", sha(TARGET_VERIFY.read_bytes()) + "\n")
    print(f"[apply] wire_codec_internal.h sha256 = {sha(WIRE_H.read_bytes())}")
    print(f"[apply] wire_codec.cpp        sha256 = {sha(WIRE_CPP.read_bytes())}")
    print(f"[apply] tcp_transport.cpp     sha256 = {sha(TARGET_TCP.read_bytes())}")
    print(f"[apply] CMakeLists.txt        sha256 = {sha(TARGET_CMAKE.read_bytes())}")
    print(f"[apply] verify_dir1.sh        sha256 = {sha(TARGET_VERIFY.read_bytes())}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
