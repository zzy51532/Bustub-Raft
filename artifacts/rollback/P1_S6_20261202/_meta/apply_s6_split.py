#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S6 机械搬移脚本（49b §3.8：raft 复制 / 写路径 + 读路径拆分）。

before = 备份副本 artifacts/rollback/P1_S6_20261202/files/src/replication/raft_node.cpp
         （P1-S5 after 工作区，1272 行，sha256 91bae30d…）
after  = 工作区：
  src/replication/raft_replication.cpp  新增：5 个 RaftNode 成员函数定义（从 before 逐字截取）
  src/replication/raft_read.cpp         新增：Query（从 before 逐字截取）
  src/replication/raft_node.cpp         只删 1 段（before 387-1048，662 行），零插入、零改写
  src/replication/CMakeLists.txt        bustub_replication 源列表 +2 源（含 2 行注释）
  src/include/replication/raft_node.h   零 diff（不写）

搬移清单（49b §2.3 / §3.8）：
  raft_replication.cpp：
    MajorityIndexLocked   (before 387-394) + AdvanceCommitLocked (396-405)
    AppendEntries         (before 412-612，含 407-410 段横幅 + 412 doc 注释)
    ReplicateOnce         (before 620-737) + Propose (739-893，含 614-618 段横幅)
  raft_read.cpp：
    Query                 (before 895-1047；ReadIndex + lease 快路径 + last_applied 等待)

纪律：函数体逐字节截取、不手工编辑；UTF-8 + LF；脚本先断言工作区 == before 基线。
"""
from __future__ import annotations

import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S6_20261202"
BEFORE = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
REPL_CPP = ROOT / "src/replication/raft_replication.cpp"
READ_CPP = ROOT / "src/replication/raft_read.cpp"

EXPECTED_RAFT_SHA = "91bae30d81a58eb5bf6dad23b337f6821f66df72e4c5e1586705cdfae7b9ee37"
EXPECTED_CMAKE_SHA = "49d1e5386d6f6b0fb412930afe46e7f423e0e1d2503d2267b9df231628cfe30e"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"

BAR = "//===----------------------------------------------------------------------===//\n"
COPYRIGHT = (
    "//\n"
    + "// Copyright (c) 2015-2025, Carnegie Mellon University Database Group\n"
    + "//\n"
    + BAR
)

# 49b §3.8 清单（顺序 = before 文件出现顺序）
REPLICATION = ["MajorityIndexLocked", "AdvanceCommitLocked", "AppendEntries", "ReplicateOnce", "Propose"]
READ = ["Query"]
MOVED = REPLICATION + READ

# before 行号（1-based 含端点）——机械截取的固定边界（先由脚本断言与实际定义一致）
CHUNKS = [
    ("replication", 387, 405),  # MajorityIndexLocked + 空行 + AdvanceCommitLocked
    ("replication", 407, 612),  # follower 入站横幅 + doc 注释 + AppendEntries
    ("replication", 614, 893),  # leader 循环横幅 + ReplicateOnce + 空行 + Propose
    ("read", 895, 1047),        # Query
]
DELETE_RANGE = (387, 1048)  # 387-1048（含每个 chunk 的尾随空行）；单段连续删除

DESC_REPL = (
    "// P1-S6（49b §3.8）：RaftNode 的复制 / 写路径（从 raft_node.cpp 拆出）。\n"
    "// 5 个成员函数定义逐字搬自拆分前 raft_node.cpp 第 387-405 / 412-612 / 620-893 行：\n"
    "//   MajorityIndexLocked / AdvanceCommitLocked / AppendEntries / ReplicateOnce / Propose。\n"
    "// 只改文件位置，不改函数体 / 锁序 / ACK 判定 / commit 推进 / apply 调用点 / 崩溃点钩子。\n"
)

DESC_READ = (
    "// P1-S6（49b §3.8）：RaftNode 的读路径（从 raft_node.cpp 拆出）。\n"
    "// Query 成员函数定义（153 行）逐字搬自拆分前 raft_node.cpp 第 895-1047 行：\n"
    "//   ReadIndex 心跳 / lease 快路径 / last_applied 等待 / read_index 回填。\n"
    "// 只改文件位置，不改函数体 / 锁序 / 租约判定 / 回填语义；lease 配置与校验方法留在\n"
    "// raft_node.cpp（49b §2.3：观测 / 配置 / lease 归 raft_node.cpp）。\n"
)

# 单 TU 最小 include 集（编译驱动：删到"再删就编译失败"为止；见 REPORT §2.3）
INCLUDES_REPL = (
    '#include "replication/raft_node.h"\n'
    "\n"
    "#include <algorithm>\n"
    "#include <cstddef>\n"
    "#include <mutex>  // NOLINT\n"
    "#include <string>\n"
    "#include <thread>  // NOLINT\n"
    "#include <utility>\n"
    "#include <vector>\n"
    "\n"
    '#include "raft_node_internal.h"\n'
    '#include "replication/client_messages.h"\n'
    '#include "replication/log.h"\n'
    '#include "replication/raft_messages.h"\n'
    '#include "replication/raft_transport.h"\n'
    '#include "replication/snapshot_service.h"\n'
    '#include "replication/wal_entry.h"\n'
    '#include "replication/wal_writer.h"\n'
)

INCLUDES_READ = (
    '#include "replication/raft_node.h"\n'
    "\n"
    "#include <atomic>  // NOLINT\n"
    "#include <chrono>\n"
    "#include <mutex>   // NOLINT\n"
    "#include <thread>  // NOLINT\n"
    "#include <vector>\n"
    "\n"
    '#include "replication/client_messages.h"\n'
    '#include "replication/raft_messages.h"\n'
    '#include "replication/raft_transport.h"\n'
    '#include "replication/state_machine_host.h"\n'
)

USING_BLOCK = "using raft_internal::InvokeTestHook;  // P1-S4 起模板在 raft_node_internal.h\n"

CMAK_DESC = (
    "  # P1-S6（49b §3.8）：RaftNode 的复制 / 写路径（follower AE + leader 复制/commit +\n"
    "  # Propose）与读路径（ReadIndex + lease 快路径）从 raft_node.cpp 拆出；函数体逐字搬移。\n"
    "  raft_replication.cpp\n"
    "  raft_read.cpp\n"
)

DEF_RE = re.compile(r"(?m)^(?:(?:auto|void) )?RaftNode::(~?\w+)\(")

EXPECTED_DEFS = {
    "MajorityIndexLocked": (387, 394),
    "AdvanceCommitLocked": (396, 405),
    "AppendEntries": (413, 612),
    "ReplicateOnce": (620, 737),
    "Propose": (739, 893),
    "Query": (895, 1047),
}

failures: list[str] = []


def check(cond: bool, msg: str) -> bool:
    print(("PASS  " if cond else "FAIL  ") + msg)
    if not cond:
        failures.append(msg)
    return cond


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read(path: pathlib.Path) -> str:
    return path.read_bytes().decode("utf-8")


def brace_block(text: str, open_idx: int) -> tuple[int, int]:
    """从 text[open_idx]=='{' 起做括号匹配（跳过字符串/注释），返回 (open, close) 下标。"""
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


def defs(text: str) -> dict[str, dict]:
    out: dict[str, dict] = {}
    for m in DEF_RE.finditer(text):
        name = m.group(1)
        open_idx = text.find("{", m.start())
        if open_idx < 0:
            raise AssertionError(f"定义无函数体：{text[m.start():m.start() + 80]!r}")
        _, close = brace_block(text, open_idx)
        out[name] = {
            "name": name,
            "start": m.start(),
            "line": line_of(text, m.start()),
            "end_line": line_of(text, close),
        }
    return out


def count_defs(text: str) -> int:
    return len(list(DEF_RE.finditer(text)))


def file_top(name: str, desc: str) -> str:
    return (
        BAR
        + "//\n"
        + "//                         BusTub\n"
        + "//\n"
        + f"// {name}\n"
        + "//\n"
        + f"// Identification: src/replication/{name}\n"
        + COPYRIGHT
        + "//\n"
        + desc
        + "//\n"
        + BAR
        + "\n"
    )


def main() -> int:
    print("== P1-S6 apply split（raft 复制/写路径 + 读路径拆分） ==")
    before_raw = BEFORE.read_bytes()
    before_text = before_raw.decode("utf-8")
    before_lines = before_text.splitlines(keepends=True)
    cmake_before = read(BEFORE_CMAKE)

    check(sha(before_raw) == EXPECTED_RAFT_SHA, "before 副本 sha256 == P1-S5 after 基线")
    check(sha(AFTER.read_bytes()) == EXPECTED_RAFT_SHA, "工作区 raft_node.cpp == before 基线（尚未改动）")
    check(sha(AFTER_CMAKE.read_bytes()) == EXPECTED_CMAKE_SHA, "工作区 CMakeLists.txt == before 基线（尚未改动）")
    check(sha(AFTER_H.read_bytes()) == EXPECTED_H_SHA, "raft_node.h == 冻结基线（S6 不写头）")
    check(not REPL_CPP.exists() and not READ_CPP.exists(), "raft_replication.cpp / raft_read.cpp 尚不存在（S5 后状态）")

    before_defs = defs(before_text)
    check(count_defs(before_text) == 76, f"before raft_node.cpp 含 76 个 RaftNode 定义（实际 {count_defs(before_text)}）")
    missing = [n for n in MOVED if n not in before_defs]
    check(not missing, f"6 个 S6 定义全部在 before 文件中（缺失 {missing}）")
    range_ok = all(before_defs[n]["line"] == s and before_defs[n]["end_line"] == e
                   for n, (s, e) in EXPECTED_DEFS.items())
    check(range_ok, "6 个定义行号与登记值一致（387-394 / 396-405 / 413-612 / 620-737 / 739-893 / 895-1047）")

    # ── 1) 固定边界结构断言（段横幅 / doc 注释 / 空行）────────────────
    def line(i: int) -> str:
        return before_lines[i - 1]

    check(line(386) == "\n" and line(387).startswith("auto RaftNode::MajorityIndexLocked("),
          "chunk1 起点 387 正确（386 空行）")
    check(line(406) == "\n" and line(407).startswith("//===") and "follower 入站" in line(408)
          and line(411) == "\n" and line(412).lstrip().startswith("/**"),
          "chunk2 = 407-612（follower 入站横幅 + doc 注释 + AppendEntries）")
    check(line(613) == "\n" and line(614).startswith("//===") and "leader 循环与客户端路径" in line(615)
          and line(619) == "\n" and line(620).startswith("void RaftNode::ReplicateOnce("),
          "chunk3 = 614-893（leader 循环横幅 + ReplicateOnce + Propose）")
    check(line(894) == "\n" and line(895).startswith("auto RaftNode::Query("),
          "chunk4 起点 895 正确（894 空行）")
    check(line(1048) == "\n" and line(1049).startswith("//===") and "S5e" in line(1050),
          "删除段尾部 1048 为空行，1049 起为下一段横幅（S5e）")
    check(line(385) == "}\n", "删除段前一行 385 为 InstallSnapshot 的右花括号（保留段不动）")

    chunk_texts: list[str] = []
    for group, a, b in CHUNKS:
        text = "".join(before_lines[a - 1:b])
        chunk_texts.append(text)
        print(f"      chunk {group:<11} before {a:>4}-{b:<4}（{b - a + 1:>3} 行）")
    repl_body = "\n".join(t for (g, _, _), t in zip(CHUNKS, chunk_texts) if g == "replication")
    read_body = "\n".join(t for (g, _, _), t in zip(CHUNKS, chunk_texts) if g == "read")

    check(repl_body.count("RaftNode::MajorityIndexLocked(") == 1 and "RaftNode::AdvanceCommitLocked(" in repl_body
          and "RaftNode::AppendEntries(" in repl_body and "RaftNode::ReplicateOnce(" in repl_body
          and "RaftNode::Propose(" in repl_body,
          "raft_replication.cpp 素材含 5 个定义；chunk1/2/3 拼接后逐字节来自 before")
    check("RaftNode::Query(" in read_body and count_defs("namespace x {\n" + read_body + "\n}") == 1,
          "raft_read.cpp 素材含 Query 恰好 1 个定义")

    # ── 2) 生成 raft_replication.cpp ─────────────────────────────────
    repl_cpp = (
        file_top("raft_replication.cpp", DESC_REPL)
        + INCLUDES_REPL
        + "\nnamespace bustub::replication {\n"
        + USING_BLOCK
        + "\n"
        + repl_body
        + "\n}  // namespace bustub::replication\n"
    )

    # ── 3) 生成 raft_read.cpp ────────────────────────────────────────
    read_cpp = (
        file_top("raft_read.cpp", DESC_READ)
        + INCLUDES_READ
        + "\nnamespace bustub::replication {\n"
        + "\n"
        + read_body
        + "\n}  // namespace bustub::replication\n"
    )

    # ── 4) 生成 raft_node.cpp（单段纯删除 387-1048）──────────────────
    a, b = DELETE_RANGE
    raft_cpp = "".join(before_lines[: a - 1]) + "".join(before_lines[b:])
    deleted_text = "".join(before_lines[a - 1:b])

    # ── 5) 生成 CMakeLists.txt ──────────────────────────────────────
    anchor = "  raft_election.cpp\n"
    check(cmake_before.count(anchor) == 1, "CMake 基线含恰好 1 处 '  raft_election.cpp'")
    cmake = cmake_before.replace(anchor, anchor + CMAK_DESC)

    # ── 6) 自检 ─────────────────────────────────────────────────────
    check("\r" not in repl_cpp and "\r" not in read_cpp and "\r" not in raft_cpp and "\r" not in cmake,
          "生成内容为 LF（无 CRLF）")
    check("".join(before_lines[: a - 1]) + deleted_text + "".join(before_lines[b:]) == before_text,
          "raft_node.cpp after + 被删段 == before（插回后逐字节还原，无改写/重排）")
    check(raft_cpp == "".join(before_lines[: a - 1]) + "".join(before_lines[b:]),
          "raft_node.cpp after == before − 1 段 387-1048（comment: 单段 delete）")
    check(len(raft_cpp.splitlines()) == len(before_lines) - (b - a + 1),
          f"行数账：{len(before_lines)} − {b - a + 1} = {len(raft_cpp.splitlines())}")
    check(count_defs(raft_cpp) == 70, f"raft_node.cpp after 含 70 个定义（实际 {count_defs(raft_cpp)}）")
    check(count_defs(repl_cpp) == 5, f"raft_replication.cpp 含 5 个定义（实际 {count_defs(repl_cpp)}）")
    check(count_defs(read_cpp) == 1, f"raft_read.cpp 含 1 个定义（实际 {count_defs(read_cpp)}）")
    check(count_defs(repl_cpp) + count_defs(read_cpp) + count_defs(raft_cpp) == count_defs(before_text),
          "定义守恒：before 76 == raft_node 70 + replication 5 + read 1")
    check(all(f"RaftNode::{n}(" in repl_cpp for n in REPLICATION), "5 个复制/写路径定义全部搬入 raft_replication.cpp")
    check(f"RaftNode::{READ[0]}(" in read_cpp, "Query 定义搬入 raft_read.cpp")
    check(all(f"RaftNode::{n}(" not in raft_cpp for n in MOVED), "6 个定义全部从 raft_node.cpp 删除")
    check("raft_internal::InvokeTestHook" not in read_cpp, "raft_read.cpp 不含测试钩子（Query 无 InvokeTestHook 调用点）")
    check(repl_cpp.count("InvokeTestHook(") == 9 and raft_cpp.count("InvokeTestHook(") == 3
          and before_text.count("InvokeTestHook(") == 12,
          "InvokeTestHook 调用点账：12 = raft_node.cpp 保留 3（InstallSnapshot 内）+ raft_replication 9（AE 5 + Propose 4）")
    check("std::mt19937" not in repl_cpp and "std::mt19937" not in read_cpp,
          "rng（static thread_local mt19937）留在 raft_node.cpp（ResetElectionDeadline 纯函数）")
    check("\n\n\n" not in raft_cpp, "raft_node.cpp after 无连续 3 个空行（删除后无空洞）")
    check(cmake == cmake_before.replace(anchor, anchor + CMAK_DESC), "CMake 只插入 S6 两个源 + 注释 4 行")
    check(len(cmake.splitlines()) - len(cmake_before.splitlines()) == 4, "CMake 行数 +4")

    if failures:
        print(f"\n== apply_s6_split: FAIL（{len(failures)} 项）== 未写任何文件")
        return 1

    # ── 7) 落盘 ─────────────────────────────────────────────────────
    REPL_CPP.write_bytes(repl_cpp.encode("utf-8"))
    READ_CPP.write_bytes(read_cpp.encode("utf-8"))
    AFTER.write_bytes(raft_cpp.encode("utf-8"))
    AFTER_CMAKE.write_bytes(cmake.encode("utf-8"))

    print()
    for label, content in (
        ("src/replication/raft_replication.cpp（新）", repl_cpp),
        ("src/replication/raft_read.cpp（新）", read_cpp),
        ("src/replication/raft_node.cpp", raft_cpp),
        ("src/replication/CMakeLists.txt", cmake),
    ):
        print(f"      {label}\t{len(content.splitlines())} 行\t{len(content.encode('utf-8'))} B\t"
              f"{sha(content.encode('utf-8'))}")
    print()
    print("== apply_s6_split: OK ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
