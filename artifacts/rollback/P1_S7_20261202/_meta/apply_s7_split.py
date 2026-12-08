#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S7 机械搬移脚本（49b §3.9：raft 快照拆分）。

before = 备份副本 artifacts/rollback/P1_S7_20261202/files/src/replication/raft_node.cpp
         （P1-S6 after 工作区，610 行，sha256 350ba246…）
after  = 工作区：
  src/replication/raft_snapshot.cpp     新增：11 个 RaftNode 成员函数定义（从 before 逐字截取）
  src/replication/raft_node.cpp         只删 3 段（before 308-386 / 399-414 / 420-509），零插入、零改写
  src/replication/CMakeLists.txt        bustub_replication 源列表 +1 源（含 2 行注释）
  src/include/replication/raft_node.h   零 diff（不写）
  src/replication/raft_node_internal.h  零 diff（InvokeTestHook 模板 S4 已在；S7 无需新增共享声明）

搬移清单（49b §3.9，顺序 = before 文件出现顺序；11 个定义 = 5 个快照上下文/回调 + v1 InstallSnapshot + FENCE 组）：
  InstallSnapshot    (before 308-385)
  SnapshotTermAt     (before 399-403)
  SnapshotBaseIndex  (before 405-408)
  CompactRaftLog     (before 410-413)
  OnHigherTerm       (before 420-429)
  OnSnapshotSent     (before 431-438)
  AdoptLeader        (before 440-456)
  InstallBase        (before 458-486)
  FenceInstall       (before 488-501)
  InstallFenced      (before 503-503)
  InstallFenceReason (before 505-508)
留在 raft_node.cpp（49b §2.3：S5e 访问器 / 观测 / 配置 / 纯函数）：Latch / ApplyLatch /
ApplyMutex / ClusterSize / PersistErrors / ApplyErrors / WalBaseIndex / LeaseReads /
LeaseFallbacks / MetricRefs / ClusterPorts / FollowerLagEntries / Transport / SetTransportLocked
等。

纪律：函数体逐字节截取、不手工编辑；UTF-8 + LF；脚本先断言工作区 == before 基线。
"""
from __future__ import annotations

import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S7_20261202"
BEFORE = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
SNAP_CPP = ROOT / "src/replication/raft_snapshot.cpp"

EXPECTED_RAFT_SHA = "350ba24694eda833d8af42b6305f4d8c7cddb86cbbcf928478d18e37f185a834"
EXPECTED_CMAKE_SHA = "ebc67e510dd7dca80bc71b97e98c4557ce736165b7d1d3d25a0fa61e2142414d"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"

BAR = "//===----------------------------------------------------------------------===//\n"
COPYRIGHT = (
    "//\n"
    + "// Copyright (c) 2015-2025, Carnegie Mellon University Database Group\n"
    + "//\n"
    + BAR
)

# 49b §3.9 清单（顺序 = before 文件出现顺序）
MOVED = [
    "InstallSnapshot",
    "SnapshotTermAt",
    "SnapshotBaseIndex",
    "CompactRaftLog",
    "OnHigherTerm",
    "OnSnapshotSent",
    "AdoptLeader",
    "InstallBase",
    "FenceInstall",
    "InstallFenced",
    "InstallFenceReason",
]

# before 行号（1-based 含端点）——机械截取的固定边界（先由脚本断言与实际定义一致）
CHUNKS = [
    (308, 385),  # InstallSnapshot（78 行）
    (399, 413),  # SnapshotTermAt + SnapshotBaseIndex + CompactRaftLog
    (420, 508),  # OnHigherTerm + OnSnapshotSent + AdoptLeader + InstallBase + FENCE 组
]
# 删除段（1-based 含端点；每段 = chunk + 紧随其后的 1 个分隔空行，保持保留段之间仍有空行）
DELETE_RANGES = [(308, 386), (399, 414), (420, 509)]


def line_count(ranges: list[tuple[int, int]]) -> int:
    return sum(b - a + 1 for a, b in ranges)


DELETED_LINE_COUNT = line_count(DELETE_RANGES)  # 79 + 16 + 90 = 185

DESC = (
    "// P1-S7（49b §3.9）：RaftNode 的快照安装 / SnapshotContext 回调 / FENCE 路径（从 raft_node.cpp 拆出）。\n"
    "// 11 个成员函数定义逐字搬自拆分前 raft_node.cpp 第 308-385 / 399-413 / 420-508 行：\n"
    "//   InstallSnapshot（v1 安装：内存 base → SnapshotFile → WAL reset，doc34 I-7 三阶段）；\n"
    "//   SnapshotTermAt / SnapshotBaseIndex / CompactRaftLog（快照上下文查询 + 日志 GC）；\n"
    "//   OnHigherTerm / OnSnapshotSent / AdoptLeader（安装期 term / match / leader 回调）；\n"
    "//   InstallBase / FenceInstall / InstallFenced / InstallFenceReason（v2 安装 base + FENCE）。\n"
    "// 只改文件位置：不改函数体 / 锁序（latch_ / apply_latch_）/ SnapshotService 交互 / 崩溃点钩子；\n"
    "// InstallBase 的 WAL reset 失败 → FenceInstall 路径（R-SNAP-03/04）仍集中在本文件可见。\n"
)

# 单 TU 最小 include 集（编译驱动：删到"再删就编译失败"为止；见 REPORT §2.3）
INCLUDES = (
    '#include "replication/raft_node.h"\n'
    "\n"
    "#include <algorithm>\n"
    "#include <cstddef>\n"
    "#include <mutex>  // NOLINT\n"
    "#include <string>\n"
    "\n"
    '#include "raft_node_internal.h"\n'
    '#include "replication/log.h"\n'
    '#include "replication/raft_messages.h"\n'
    '#include "replication/snapshot_file.h"\n'
    '#include "replication/snapshot_service.h"\n'
    '#include "replication/state_machine_host.h"\n'
    '#include "replication/wal_writer.h"\n'
)

USING_BLOCK = "using raft_internal::InvokeTestHook;  // P1-S4 起模板在 raft_node_internal.h\n"

CMAK_DESC = (
    "  # P1-S7（49b §3.9）：RaftNode 的快照安装 / SnapshotContext 回调 / FENCE 路径从\n"
    "  # raft_node.cpp 拆出；函数体逐字搬移，锁序 / 调用点 / 崩溃点钩子不变。\n"
    "  raft_snapshot.cpp\n"
)

DEF_RE = re.compile(r"(?m)^(?:(?:auto|void) )?RaftNode::(~?\w+)\(")

EXPECTED_DEFS = {
    "InstallSnapshot": (308, 385),
    "SnapshotTermAt": (399, 403),
    "SnapshotBaseIndex": (405, 408),
    "CompactRaftLog": (410, 413),
    "OnHigherTerm": (420, 429),
    "OnSnapshotSent": (431, 438),
    "AdoptLeader": (440, 456),
    "InstallBase": (458, 486),
    "FenceInstall": (488, 501),
    "InstallFenced": (503, 503),
    "InstallFenceReason": (505, 508),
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


def apply_deletes(text: str, ranges: list[tuple[int, int]]) -> tuple[str, list[str]]:
    """按 1-based 闭区间删除若干互不重叠的行；返回 (after, 被删文本列表，按 ranges 顺序)。"""
    lines = text.splitlines(keepends=True)
    pieces, deleted, cursor = [], [], 0
    for a, b in sorted(ranges):
        assert a > cursor, "删除段必须递增且不重叠"
        pieces.append("".join(lines[cursor:a - 1]))
        deleted.append("".join(lines[a - 1:b]))
        cursor = b
    pieces.append("".join(lines[cursor:]))
    return "".join(pieces), deleted


def rebuild(text: str, ranges: list[tuple[int, int]], deleted: list[str]) -> str:
    """把被删段按原位置插回（校验 after + deleted == before）。"""
    lines = text.splitlines(keepends=True)
    # 还原后的行序列 = after 的行，按删除起点插回 deleted 段
    out, cursor, ai = [], 0, 0
    for (a, b), seg in zip(sorted(ranges), deleted):
        take = (a - 1) - cursor  # 删除段之前保留的行数
        out.append("".join(lines[ai:ai + take]))
        ai += take
        out.append(seg)
        cursor = b
    out.append("".join(lines[ai:]))
    return "".join(out)


def main() -> int:
    print("== P1-S7 apply split（raft 快照拆分） ==")
    before_raw = BEFORE.read_bytes()
    before_text = before_raw.decode("utf-8")
    before_lines = before_text.splitlines(keepends=True)
    cmake_before = read(BEFORE_CMAKE)

    check(sha(before_raw) == EXPECTED_RAFT_SHA, "before 副本 sha256 == P1-S6 after 基线")
    check(sha(BEFORE_CMAKE.read_bytes()) == EXPECTED_CMAKE_SHA, "before CMakeLists.txt == P1-S6 after 基线")
    check(sha(AFTER.read_bytes()) == EXPECTED_RAFT_SHA, "工作区 raft_node.cpp == before 基线（尚未改动）")
    check(sha(AFTER_CMAKE.read_bytes()) == EXPECTED_CMAKE_SHA, "工作区 CMakeLists.txt == before 基线（尚未改动）")
    check(sha(AFTER_H.read_bytes()) == EXPECTED_H_SHA, "raft_node.h == 冻结基线（S7 不写头）")
    check(not SNAP_CPP.exists(), "raft_snapshot.cpp 尚不存在（S6 after 状态）")

    before_defs = defs(before_text)
    check(count_defs(before_text) == 70, f"before raft_node.cpp 含 70 个 RaftNode 定义（实际 {count_defs(before_text)}）")
    missing = [n for n in MOVED if n not in before_defs]
    check(not missing, f"11 个 S7 定义全部在 before 文件中（缺失 {missing}）")
    range_ok = all(before_defs[n]["line"] == s and before_defs[n]["end_line"] == e
                   for n, (s, e) in EXPECTED_DEFS.items())
    check(range_ok, "11 个定义行号与登记值一致（308-385 / 399-403 / 405-408 / 410-413 / 420-429 / "
                    "431-438 / 440-456 / 458-486 / 488-501 / 503 / 505-508）")

    # ── 0) 被搬函数 = 11 个（不重复、无遗漏）────────────────────────
    check(len(MOVED) == 11 == len(set(MOVED)) == len(EXPECTED_DEFS), "搬移清单 = 11 个定义（无重复、无遗漏）")

    # ── 1) 固定边界结构断言 ─────────────────────────────────────────
    def line(i: int) -> str:
        return before_lines[i - 1]

    check(line(306) == "}\n" and line(307) == "\n" and line(308).startswith("auto RaftNode::InstallSnapshot("),
          "chunk1 起点 308 正确（306 MonotonicNow 右花括号 + 307 空行保留）")
    check(line(385) == "}\n" and line(386) == "\n" and line(387).startswith("//===")
          and "S5e" in line(388),
          "chunk1 终点 385 为 InstallSnapshot 右花括号；386 空行随删；387 起为 S5e 段横幅（保留）")
    check(line(397).startswith("auto RaftNode::ApplyMutex(") and line(398) == "\n"
          and line(399).startswith("auto RaftNode::SnapshotTermAt("),
          "chunk2 起点 399 正确（397 ApplyMutex + 398 空行保留）")
    check(line(413) == "}\n" and line(414) == "\n" and line(415).startswith("auto RaftNode::ClusterSize("),
          "chunk2 终点 413 为 CompactRaftLog 右花括号；414 空行随删；415 是 ClusterSize（保留段）")
    check(line(418) == "}\n" and line(419) == "\n" and line(420).startswith("auto RaftNode::OnHigherTerm("),
          "chunk3 起点 420 正确（418 ClusterSize 右花括号 + 419 空行保留）")
    check(line(508) == "}\n" and line(509) == "\n" and line(510).startswith("auto RaftNode::PersistErrors("),
          "chunk3 终点 508 为 InstallFenceReason 右花括号；509 空行随删；510 是 PersistErrors（保留段）")

    chunk_texts: list[str] = []
    for a, b in CHUNKS:
        text = "".join(before_lines[a - 1:b])
        chunk_texts.append(text)
        print(f"      chunk before {a:>3}-{b:<3}（{b - a + 1:>3} 行）")
    snap_body = "\n".join(chunk_texts)

    check(sum(count_defs(t) for t in chunk_texts) == 11, "3 个 chunk 合计含 11 个 RaftNode 定义")
    layout = {
        0: ["InstallSnapshot"],
        1: ["SnapshotTermAt", "SnapshotBaseIndex", "CompactRaftLog"],
        2: ["OnHigherTerm", "OnSnapshotSent", "AdoptLeader", "InstallBase", "FenceInstall",
            "InstallFenced", "InstallFenceReason"],
    }
    check(all("RaftNode::" + n + "(" in chunk_texts[i] for i, names in layout.items() for n in names),
          "11 个定义按清单顺序分布到 3 个 chunk（1 + 3 + 7）")

    # ── 2) 生成 raft_snapshot.cpp ───────────────────────────────────
    snap_cpp = (
        file_top("raft_snapshot.cpp", DESC)
        + INCLUDES
        + "\nnamespace bustub::replication {\n"
        + USING_BLOCK
        + "\n"
        + snap_body
        + "\n}  // namespace bustub::replication\n"
    )

    # ── 3) 生成 raft_node.cpp（3 段纯删除）──────────────────────────
    raft_cpp, deleted = apply_deletes(before_text, DELETE_RANGES)

    # ── 4) 生成 CMakeLists.txt ──────────────────────────────────────
    anchor = "  raft_read.cpp\n"
    check(cmake_before.count(anchor) == 1, "CMake 基线含恰好 1 处 '  raft_read.cpp'")
    cmake = cmake_before.replace(anchor, anchor + CMAK_DESC)

    # ── 5) 自检 ─────────────────────────────────────────────────────
    check("\r" not in snap_cpp and "\r" not in raft_cpp and "\r" not in cmake, "生成内容为 LF（无 CRLF）")
    check(rebuild(raft_cpp, DELETE_RANGES, deleted) == before_text,
          "raft_node.cpp after + 3 个被删段按原位插回 == before（逐字节还原，无改写/重排）")
    expected_raft = "".join(before_lines[:307] + before_lines[386:398]
                            + before_lines[414:419] + before_lines[509:])
    check(raft_cpp == expected_raft,
          "raft_node.cpp after == before − 3 段（308-386 / 399-414 / 420-509）")
    check(len(raft_cpp.splitlines()) == len(before_lines) - DELETED_LINE_COUNT,
          f"行数账：{len(before_lines)} − {DELETED_LINE_COUNT} = {len(raft_cpp.splitlines())}")
    check(len(deleted) == 3 and sum(len(d.splitlines()) for d in deleted) == DELETED_LINE_COUNT,
          f"3 个删除段行数合计 = {DELETED_LINE_COUNT}")
    check(count_defs(raft_cpp) == 59, f"raft_node.cpp after 含 59 个定义（实际 {count_defs(raft_cpp)}）")
    check(count_defs(snap_cpp) == 11, f"raft_snapshot.cpp 含 11 个定义（实际 {count_defs(snap_cpp)}）")
    check(count_defs(snap_cpp) + count_defs(raft_cpp) == count_defs(before_text),
          "定义守恒：before 70 == raft_node 59 + raft_snapshot 11")
    check(all(f"RaftNode::{n}(" in snap_cpp for n in MOVED), "11 个快照定义全部搬入 raft_snapshot.cpp")
    check(all(f"RaftNode::{n}(" not in raft_cpp for n in MOVED), "11 个定义全部从 raft_node.cpp 删除")
    stay_in_node = ["Latch", "ApplyLatch", "ApplyMutex", "ClusterSize", "PersistErrors", "ApplyErrors",
                    "WalBaseIndex", "LeaseReads", "LeaseFallbacks", "MetricRefs", "ClusterPorts",
                    "FollowerLagEntries", "Transport", "SetTransportLocked"]
    check(all(f"RaftNode::{n}(" in raft_cpp and f"RaftNode::{n}(" not in snap_cpp for n in stay_in_node),
          "S5e 访问器 / 观测 / 配置 14 个定义仍留在 raft_node.cpp")
    check(before_text.count("InvokeTestHook(") == 3 and snap_cpp.count("InvokeTestHook(") == 3
          and raft_cpp.count("InvokeTestHook(") == 0,
          "InvokeTestHook 调用点账：raft_node.cpp 3 → raft_snapshot.cpp 3（InstallSnapshot 的 I-7 三阶段）")
    check("\n\n\n" not in raft_cpp, "raft_node.cpp after 无连续 3 个空行（删除后无空洞）")
    check("\n\n\n" not in snap_cpp, "raft_snapshot.cpp 无连续 3 个空行")
    check(cmake == cmake_before.replace(anchor, anchor + CMAK_DESC), "CMake 只插入 S7 一个源 + 注释 2 行")
    check(len(cmake.splitlines()) - len(cmake_before.splitlines()) == 3, "CMake 行数 +3")

    if failures:
        print(f"\n== apply_s7_split: FAIL（{len(failures)} 项）== 未写任何文件")
        return 1

    # ── 6) 落盘 ─────────────────────────────────────────────────────
    SNAP_CPP.write_bytes(snap_cpp.encode("utf-8"))
    AFTER.write_bytes(raft_cpp.encode("utf-8"))
    AFTER_CMAKE.write_bytes(cmake.encode("utf-8"))

    print()
    for label, content in (
        ("src/replication/raft_snapshot.cpp（新）", snap_cpp),
        ("src/replication/raft_node.cpp", raft_cpp),
        ("src/replication/CMakeLists.txt", cmake),
    ):
        print(f"      {label}\t{len(content.splitlines())} 行\t{len(content.encode('utf-8'))} B\t"
              f"{sha(content.encode('utf-8'))}")
    print()
    print("== apply_s7_split: OK ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
