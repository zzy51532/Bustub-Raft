#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S5 机械搬移脚本（49b §3.7：raft 选举拆分）。

before = 备份副本 artifacts/rollback/P1_S5_20261202/files/src/replication/raft_node.cpp
         （P1-S4 after 工作区，1742 行，sha256 ebf29ffc…）
after  = 工作区：
  src/replication/raft_election.cpp   新增：10 个 RaftNode 成员函数定义（原文件 3 段逐字截取）
  src/replication/raft_node.cpp       只删 3 段（ResetElectionDeadlineLocked 5 行；
                                      BecomeFollowerLocked…Vote 167 行；StartRaft…StartElection 296 行），
                                      不插入任何行（纯删除，零改写）
  src/replication/CMakeLists.txt      bustub_replication 源列表 +1 源（含 2 行注释）
  src/include/replication/raft_node.h 零 diff（不写）

搬移清单（49b §3.7）：
  1. ResetElectionDeadlineLocked        (before 387-391)
  2. BecomeFollowerLocked               (before 418-438，含 418-431 doc 注释)
  3. StepDownLocked                     (before 440-469，含 440-443 doc 注释)
  4. BecomeCandidateLocked              (before 471-503，含 471-480 doc 注释)
  5. Vote                               (before 505-583)
  6. StartRaft                          (before 793-817)
  7. RaftStarted                        (before 819)
  8. StopRaft                           (before 821-839)
  9. RaftLoop                           (before 841-890)
 10. StartElection                      (before 892-1088)
CheckQuorum 退位在 RaftLoop 内、PreVote 两阶段在 Vote / StartElection 内，随宿主函数整体搬迁；
纯函数 ResetElectionDeadline（static thread_local rng）不动，留在 raft_node.cpp。

纪律：函数体逐字节截取、不手工编辑；UTF-8 + LF；脚本先断言工作区 == before 基线。
"""
from __future__ import annotations

import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S5_20261202"
BEFORE = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
ELECTION_CPP = ROOT / "src/replication/raft_election.cpp"

EXPECTED_RAFT_SHA = "ebf29ffceec7eaba51f2422ee4a3451c3fe0115528156ef7635d90ef0893e726"
EXPECTED_CMAKE_SHA = "eed35c5b40eccf7b8b19c0eb06c7b969d02e18d11e95929733fb9d65d22fe7fc"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"

BAR = "//===----------------------------------------------------------------------===//\n"
COPYRIGHT = (
    "//\n"
    + "// Copyright (c) 2015-2025, Carnegie Mellon University Database Group\n"
    + "//\n"
    + BAR
)

# 49b §3.7 清单（顺序 = before 文件出现顺序）
MOVED = [
    "ResetElectionDeadlineLocked",
    "BecomeFollowerLocked",
    "StepDownLocked",
    "BecomeCandidateLocked",
    "Vote",
    "StartRaft",
    "RaftStarted",
    "StopRaft",
    "RaftLoop",
    "StartElection",
]

CMAK_DESC = (
    "  # P1-S5（49b §3.7）：RaftNode 的选举路径（两阶段选举 / 投票 / CheckQuorum 退位 /\n"
    "  # Raft 线程循环）从 raft_node.cpp 拆出；函数体逐字搬移，锁序/时序常量/调用点不变。\n"
    "  raft_election.cpp\n"
)

DESC = (
    "// P1-S5（49b §3.7）：RaftNode 的选举路径（从 raft_node.cpp 拆出）。\n"
    "// 10 个成员函数定义逐字搬自拆分前 raft_node.cpp 第 387-391 / 418-583 / 793-1088 行：\n"
    "//   ResetElectionDeadlineLocked / BecomeFollowerLocked / StepDownLocked / BecomeCandidateLocked /\n"
    "//   Vote / StartRaft / RaftStarted / StopRaft / RaftLoop / StartElection。\n"
    "// 只改文件位置，不改函数体 / 锁序 / timer 常量 / 调用点；CheckQuorum 退位在 RaftLoop 内、\n"
    "// PreVote 两阶段在 Vote / StartElection 内，随宿主函数整体搬迁。纯函数 ResetElectionDeadline\n"
    "// （static thread_local rng）按 §3.7 留在 raft_node.cpp，本文件只放调用方。\n"
)

INCLUDES = (
    '#include "replication/raft_node.h"\n'
    "\n"
    "#include <algorithm>\n"
    "#include <atomic>  // NOLINT\n"
    "#include <cassert>\n"
    "#include <chrono>\n"
    "#include <mutex>  // NOLINT\n"
    "#include <string>\n"
    "#include <thread>  // NOLINT\n"
    "\n"
    '#include "replication/log.h"\n'
    '#include "replication/raft_messages.h"\n'
    '#include "replication/raft_transport.h"\n'
    '#include "replication/wal_entry.h"\n'
    '#include "replication/wal_writer.h"\n'
)

DEF_RE = re.compile(r"(?m)^(?:(?:auto|void) )?RaftNode::(~?\w+)\(")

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
    print("== P1-S5 apply split（raft 选举拆分） ==")
    before_raw = BEFORE.read_bytes()
    before_text = before_raw.decode("utf-8")
    before_lines = before_text.splitlines(keepends=True)
    cmake_before = read(BEFORE_CMAKE)

    check(sha(before_raw) == EXPECTED_RAFT_SHA, "before 副本 sha256 == P1-S4 after 基线")
    check(sha(AFTER.read_bytes()) == EXPECTED_RAFT_SHA, "工作区 raft_node.cpp == before 基线（尚未改动）")
    check(sha(AFTER_CMAKE.read_bytes()) == EXPECTED_CMAKE_SHA, "工作区 CMakeLists.txt == before 基线（尚未改动）")
    check(sha(AFTER_H.read_bytes()) == EXPECTED_H_SHA, "raft_node.h == 冻结基线（S5 不写头）")
    check(not ELECTION_CPP.exists(), "raft_election.cpp 尚不存在（S4 后状态）")

    before_defs = defs(before_text)
    check(count_defs(before_text) == 86, f"before raft_node.cpp 含 86 个 RaftNode 定义（实际 {count_defs(before_text)}）")
    missing = [n for n in MOVED if n not in before_defs]
    check(not missing, f"10 个选举定义全部在 before 文件中（缺失 {missing}）")

    # ── 1) 确定每段（doc 注释 + 定义）行范围 ─────────────────────────
    blocks: list[tuple[str, int, int]] = []  # (name, block_start, def_end) —— 1-based 含端点
    for name in MOVED:
        d = before_defs[name]
        def_start, def_end = d["line"], d["end_line"]
        start = def_start
        if def_start >= 2:
            prev = before_lines[def_start - 2].rstrip()
            if prev.endswith("*/"):
                j = def_start - 2
                while j >= 1 and not before_lines[j - 1].lstrip().startswith("/**"):
                    j -= 1
                if j >= 1:
                    start = j  # j 是 0-based 下标；恰好 j-1 是 "/**"，故 1-based 行号 = j
        blocks.append((name, start, def_end))
    for name, s, e in blocks:
        print(f"      {name:<28} before {s:>4}-{e:<4}（{e - s + 1:>3} 行）")

    # 相邻块（中间恰好 1 个空行）合并为 chunk（保持原文逐字节）
    chunks: list[list[tuple[str, int, int]]] = []
    for b in blocks:
        if chunks and chunks[-1][-1][2] + 2 == b[1]:
            chunks[-1].append(b)
        else:
            chunks.append([b])
    for ci, ch in enumerate(chunks):
        print(f"      chunk{ci}: {ch[0][0]} … {ch[-1][0]}  => before {ch[0][1]}-{ch[-1][2]}")

    check(len(chunks) == 3, f"chunk 数 == 3（实际 {len(chunks)}）")
    check([c[0][1] for c in chunks] == [387, 418, 793], "chunk 起点行 == 387 / 418 / 793")
    check([c[-1][2] for c in chunks] == [391, 583, 1088], "chunk 终点行 == 391 / 583 / 1088")
    # 每个 chunk 内部：除首尾外每块之间恰好一个空行
    for ch in chunks:
        for prev, nxt in zip(ch, ch[1:]):
            gap = before_lines[prev[2]]  # prev.def_end+1 行（0-based 下标 = 行号）
            check(gap.strip() == "", f"{prev[0]} 与 {nxt[0]} 之间为空行")
    # 每个 chunk 后紧跟空行（删除时一并删掉，保留前一空行）
    for ch in chunks:
        nxt_line = before_lines[ch[-1][2]]  # 0-based == chunk_end 行号（1-based 下一行）
        check(nxt_line.strip() == "", f"chunk（…{ch[-1][0]}）后面紧跟空行")

    # ── 2) 生成 raft_election.cpp ────────────────────────────────────
    chunk_texts = ["".join(before_lines[ch[0][1] - 1 : ch[-1][2]]) for ch in chunks]
    election_body = "\n".join(chunk_texts)
    election_cpp = (
        file_top("raft_election.cpp", DESC)
        + INCLUDES
        + "\nnamespace bustub::replication {\n"
        + "\n"
        + election_body
        + "\n}  // namespace bustub::replication\n"
    )

    # ── 3) 生成 raft_node.cpp（纯删除 3 段）─────────────────────────
    delete_ranges = [(ch[0][1], ch[-1][2] + 1) for ch in chunks]  # 含尾部空行
    kept: list[str] = []
    i = 1
    while i <= len(before_lines):
        hit = next((r for r in delete_ranges if r[0] <= i <= r[1]), None)
        if hit is None:
            kept.append(before_lines[i - 1])
            i += 1
        else:
            i = hit[1] + 1
    raft_cpp = "".join(kept)

    # ── 4) 生成 CMakeLists.txt ──────────────────────────────────────
    anchor = "  raft_apply.cpp\n"
    check(cmake_before.count(anchor) == 1, "CMake 基线含恰好 1 处 '  raft_apply.cpp'")
    cmake = cmake_before.replace(anchor, anchor + CMAK_DESC)

    # ── 5) 自检 ─────────────────────────────────────────────────────
    check("\r" not in election_cpp and "\r" not in raft_cpp and "\r" not in cmake, "生成内容为 LF（无 CRLF）")
    for ch, text in zip(chunks, chunk_texts):
        check(text in election_cpp, f"raft_election.cpp 逐字节包含 chunk（{ch[0][0]} … {ch[-1][0]}）")
    raft_lines = raft_cpp.splitlines(keepends=True)
    rebuilt: list[str] = []
    pos = 0
    prev_end = 0
    for a, b in delete_ranges:
        take = (a - 1) - prev_end
        rebuilt.extend(raft_lines[pos : pos + take])
        pos += take
        rebuilt.extend(before_lines[a - 1 : b])
        prev_end = b
    rebuilt.extend(raft_lines[pos:])
    check("".join(rebuilt) == before_text,
          "raft_node.cpp after == before − 3 段（在此 3 处插回被删段后逐字节还原，无改写/重排）")
    check(count_defs(election_cpp) == 10, f"raft_election.cpp 含 10 个定义（实际 {count_defs(election_cpp)}）")
    check(count_defs(raft_cpp) == 76, f"raft_node.cpp after 含 76 个定义（实际 {count_defs(raft_cpp)}）")
    check(count_defs(before_text) == count_defs(raft_cpp) + count_defs(election_cpp),
          "定义守恒：before 86 == raft_node.cpp 76 + raft_election.cpp 10")
    check(all(f"RaftNode::{n}(" in election_cpp for n in MOVED), "10 个选举定义全部搬入 raft_election.cpp")
    check(all(f"RaftNode::{n}(" not in raft_cpp for n in MOVED), "10 个选举定义全部从 raft_node.cpp 删除")
    pure_def = re.compile(r"(?m)^(?:auto|void) RaftNode::ResetElectionDeadline\(")
    check(len(pure_def.findall(raft_cpp)) == 1 and len(pure_def.findall(election_cpp)) == 0,
          "纯函数 ResetElectionDeadline 定义留在 raft_node.cpp（§3.7 显式约束）")
    check("\n\n\n" not in raft_cpp, "raft_node.cpp after 无连续 3 个空行（删除后无空洞）")
    check(raft_cpp.count("\n\n\n") == before_text.count("\n\n\n"), "空行结构不变（3 连空行计数与 before 相同 = 0）")
    check(cmake == cmake_before.replace(anchor, anchor + CMAK_DESC), "CMake 只插入 S5 源 + 注释 3 行")

    if failures:
        print(f"\n== apply_s5_split: FAIL（{len(failures)} 项）== 未写任何文件")
        return 1

    # ── 6) 落盘 ─────────────────────────────────────────────────────
    ELECTION_CPP.write_bytes(election_cpp.encode("utf-8"))
    AFTER.write_bytes(raft_cpp.encode("utf-8"))
    AFTER_CMAKE.write_bytes(cmake.encode("utf-8"))

    print()
    for label, content in (
        ("src/replication/raft_election.cpp（新）", election_cpp),
        ("src/replication/raft_node.cpp", raft_cpp),
        ("src/replication/CMakeLists.txt", cmake),
    ):
        print(f"      {label}\t{len(content.splitlines())} 行\t{len(content.encode('utf-8'))} B\t"
              f"{sha(content.encode('utf-8'))}")
    print()
    print("== apply_s5_split: OK ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
