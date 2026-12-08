#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S4 机械搬移脚本（49b §3.6：raft 内部头 + 持久化/恢复/apply 拆分）。

before = 备份副本 artifacts/rollback/P1_S4_20261202/files/src/replication/raft_node.cpp
after  = 工作区：
  src/replication/raft_node.cpp        只删 2 块（匿名空间 15 行、持久化/恢复/apply 块 395 行），
                                       并加 1 行内部头 include + 1 行 using（保持其余 12 处钩子调用逐字）
  src/replication/raft_recovery.cpp    新增：9 个定义（PersistTermVoteLocked…FinishRecovery），319-629 逐字
  src/replication/raft_apply.cpp       新增：1 个定义（ApplyCommitted），630-712 逐字
  src/replication/raft_node_internal.h 新增：InvokeTestHook 模板（原 44-55 逐字）+ namespace raft_internal
  src/replication/CMakeLists.txt       bustub_replication 源列表 +2 源（含 2 行注释）
  src/include/replication/raft_node.h  零 diff（不写）

纪律：函数体逐字节截取、不手工编辑；UTF-8 + LF；脚本先断言工作区 == before 基线。
"""
from __future__ import annotations

import hashlib
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S4_20261202"
BEFORE = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
RECOVERY_CPP = ROOT / "src/replication/raft_recovery.cpp"
APPLY_CPP = ROOT / "src/replication/raft_apply.cpp"
INTERNAL_H = ROOT / "src/replication/raft_node_internal.h"

EXPECTED_RAFT_SHA = "48f83422ca3593e20f7ea7ae816a689eb1fdf0c5bf88ef736b03af2bbb020303"
EXPECTED_CMAKE_SHA = "f555952fc3ece4b14c2c1d52dc615e9fd82337cdd29220ee2ca3d3459927727f"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"

# before 行号（1-based，含端点）
NS_DELETE = (43, 57)        # 匿名空间 InvokeTestHook（含尾部空行 57）
TEMPLATE = (44, 55)         # 模板 + 注释（搬入内部头）
MOVE_DELETE = (319, 713)    # 持久化/恢复/apply 块（含尾部空行 713）
RECOVERY_BLOCK = (319, 629)  # PersistTermVoteLocked … FinishRecovery
APPLY_BLOCK = (630, 712)     # ApplyCommitted
INCLUDE_AFTER_LINE = 32      # "replication/raft_messages.h"
NAMESPACE_OPEN_LINE = 41     # "namespace bustub::replication {"
CMAKE_AFTER_LINE = 44        # "  raft_node.cpp"

BAR = "//===----------------------------------------------------------------------===//\n"
BUSTUB_TOP = (
    BAR
    + "//\n"
    + "//                         BusTub\n"
    + "//\n"
)
COPYRIGHT = (
    "//\n"
    + "// Copyright (c) 2015-2025, Carnegie Mellon University Database Group\n"
    + "//\n"
    + BAR
)


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read(path: pathlib.Path) -> str:
    return path.read_bytes().decode("utf-8")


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


RECOVERY_DESC = (
    "// P1-S4（49b §3.6）：RaftNode 的持久化 / 启动恢复 / WAL GC（从 raft_node.cpp 拆出）。\n"
    "// 9 个成员函数定义（PersistTermVoteLocked / PersistHardStateLocked / LoadHardState /\n"
    "// CompactWal / WalFsyncCount / RecoverFromWal / RecoveryDiag / FailRecovery / FinishRecovery）\n"
    "// 逐字搬自拆分前 raft_node.cpp 第 319-629 行；只改文件位置，不改函数体 / 锁序 / 调用点。\n"
    "// 启动期单线程恢复序列（RecoverFromWal）与落盘原语（latch_ 内 fsync 的 Persist*）同文件可见。\n"
)

APPLY_DESC = (
    "// P1-S4（49b §3.6）：RaftNode::ApplyCommitted（apply 串行区）从 raft_node.cpp 拆出。\n"
    "// 1 个成员函数定义逐字搬自拆分前 raft_node.cpp 第 630-712 行；只改文件位置，\n"
    "// 不改函数体 / 锁序 / 调用点；apply_mutex_ 串行区 + 锁外 ApplyBatch 的语义同文件可见。\n"
)

INTERNAL_H_DESC = (
    "// P1-S4（49b §3.6）：RaftNode 拆分的内部共享声明层。\n"
    "//\n"
    "// 只放跨 TU 共用的测试崩溃点钩子转发模板 InvokeTestHook（原 raft_node.cpp 匿名命名\n"
    "// 空间里的 TU 级模板）。S4 后 raft_node.cpp（12 处调用）与 raft_apply.cpp（2 处调用）\n"
    "// 共用；后续 S6/S7 把 replication/snapshot 定义搬出后仍由本头提供。模板在头里必须\n"
    "// inline（否则每个 TU 复制一份），且不 include test/support/crash_point.h（doc33 §1.3\n"
    "// 硬边界）；钩子指针仍来自 RaftDeps::test_hooks，默认全 nullptr，生产零行为变化。\n"
    "//\n"
    "// 内部层：不属于 61 条兼容 API（src/include/replication/raft_node.h 零改动）。\n"
)


def build_internal_h(template_text: str) -> str:
    return (
        file_top("raft_node_internal.h", INTERNAL_H_DESC)
        + "#pragma once\n"
        + "\n"
        + "namespace bustub::replication {\n"
        + "namespace raft_internal {\n"
        + "\n"
        + template_text
        + "\n"
        + "}  // namespace raft_internal\n"
        + "}  // namespace bustub::replication\n"
    )


def build_recovery_cpp(block: str) -> str:
    return (
        file_top("raft_recovery.cpp", RECOVERY_DESC)
        + '#include "replication/raft_node.h"\n'
        + "\n"
        + "#include <cstddef>\n"
        + "#include <cstdint>\n"
        + "#include <filesystem>\n"
        + "#include <fstream>\n"
        + "#include <mutex>  // NOLINT\n"
        + "#include <string>\n"
        + "#include <system_error>\n"
        + "#include <vector>\n"
        + "\n"
        + '#include "replication/hard_state.h"\n'
        + '#include "replication/log.h"\n'
        + '#include "replication/snapshot_file.h"\n'
        + '#include "replication/snapshot_service.h"\n'
        + '#include "replication/snapshot_store.h"\n'
        + '#include "replication/state_machine_host.h"\n'
        + '#include "replication/wal_log.h"\n'
        + '#include "replication/wal_storage.h"\n'
        + '#include "replication/wal_writer.h"\n'
        + "\n"
        + "namespace bustub::replication {\n"
        + "\n"
        + block
        + "}  // namespace bustub::replication\n"
    )


def build_apply_cpp(block: str) -> str:
    return (
        file_top("raft_apply.cpp", APPLY_DESC)
        + '#include "replication/raft_node.h"\n'
        + "\n"
        + "#include <algorithm>\n"
        + "#include <cstddef>\n"
        + "#include <exception>\n"
        + "#include <mutex>  // NOLINT\n"
        + "#include <string>\n"
        + "#include <vector>\n"
        + "\n"
        + '#include "raft_node_internal.h"\n'
        + '#include "replication/log.h"\n'
        + '#include "replication/state_machine_host.h"\n'
        + "\n"
        + "namespace bustub::replication {\n"
        + "// P1-S4（49b §3.6）：InvokeTestHook 模板移入 raft_node_internal.h；\n"
        + "// 显式 using 保持原 2 处调用点（ApplyCommitted 内）逐字不变。\n"
        + "using raft_internal::InvokeTestHook;\n"
        + "\n"
        + block
        + "}  // namespace bustub::replication\n"
    )


def build_raft_cpp(before_text: str) -> str:
    lines = before_text.splitlines(keepends=True)
    out: list[str] = []
    for idx, line in enumerate(lines):
        lineno = idx + 1
        if lineno == INCLUDE_AFTER_LINE + 1:
            out.append('#include "replication/raft_node_internal.h"\n')
        if NS_DELETE[0] <= lineno <= NS_DELETE[1]:
            continue
        if MOVE_DELETE[0] <= lineno <= MOVE_DELETE[1]:
            continue
        out.append(line)
        if lineno == NAMESPACE_OPEN_LINE:
            out.append("// P1-S4（49b §3.6）：InvokeTestHook 模板移入 raft_node_internal.h；\n")
            out.append("// 显式 using 保持其余 12 处调用点逐字不变。\n")
            out.append("using raft_internal::InvokeTestHook;\n")
    return "".join(out)


def build_cmake(before_text: str) -> str:
    lines = before_text.splitlines(keepends=True)
    insert = (
        "  # P1-S4（49b §3.6）：RaftNode 的持久化 / 启动恢复 / apply 从 raft_node.cpp 拆出两个 TU；\n"
        "  # InvokeTestHook 模板移入 raft_node_internal.h（namespace raft_internal），raft_node.h 零改动。\n"
        "  raft_recovery.cpp\n"
        "  raft_apply.cpp\n"
    )
    return "".join(lines[:CMAKE_AFTER_LINE]) + insert + "".join(lines[CMAKE_AFTER_LINE:])


def check(cond: bool, msg: str, detail: str = "") -> None:
    if not cond:
        print(f"FAIL  {msg}" + (f"  [{detail}]" if detail else ""))
        raise SystemExit(1)
    print(f"OK    {msg}")


def main() -> int:
    # ── 0) 基线断言 ────────────────────────────────────────────────
    before_raw = BEFORE.read_bytes()
    check(sha(before_raw) == EXPECTED_RAFT_SHA, "before 副本 == P1-S3 after 基线（raft_node.cpp sha256）")
    check(sha(AFTER.read_bytes()) == EXPECTED_RAFT_SHA, "工作区 raft_node.cpp == before（尚未改动）")
    check(sha(AFTER_CMAKE.read_bytes()) == EXPECTED_CMAKE_SHA, "工作区 CMakeLists.txt == before")
    check(AFTER_H.read_bytes() == BEFORE_H.read_bytes(), "raft_node.h 与备份逐字节一致（本步不动）")
    for p in (RECOVERY_CPP, APPLY_CPP, INTERNAL_H):
        check(not p.exists(), f"新文件尚不存在：{p.name}")
    before_text = before_raw.decode("utf-8")
    check("\r" not in before_text, "before 为 LF（无 CRLF）")
    before_cmake = BEFORE_CMAKE.read_bytes().decode("utf-8")
    check("\r" not in before_cmake, "before CMakeLists.txt 为 LF")

    lines = before_text.splitlines(keepends=True)
    template_text = "".join(lines[TEMPLATE[0] - 1 : TEMPLATE[1]])
    recovery_block = "".join(lines[RECOVERY_BLOCK[0] - 1 : RECOVERY_BLOCK[1]])
    apply_block = "".join(lines[APPLY_BLOCK[0] - 1 : APPLY_BLOCK[1]])
    check(recovery_block.startswith("auto RaftNode::PersistTermVoteLocked("),
          "recovery 块起点 = PersistTermVoteLocked")
    check(recovery_block.endswith("}\n\n"), "recovery 块终点 = FinishRecovery 右花括号 + 空行")
    check(apply_block.startswith("auto RaftNode::ApplyCommitted()"),
          "apply 块起点 = ApplyCommitted")
    check(apply_block.endswith("}\n"), "apply 块终点 = ApplyCommitted 右花括号")
    check("template <typename Hook, typename... Args>" in template_text,
          "模板块含 InvokeTestHook 模板声明")
    check("inline void InvokeTestHook(" in template_text, "模板块含 InvokeTestHook 定义")

    # ── 1) 生成新文件 ──────────────────────────────────────────────
    internal_h = build_internal_h(template_text)
    recovery_cpp = build_recovery_cpp(recovery_block)
    apply_cpp = build_apply_cpp(apply_block)
    raft_cpp = build_raft_cpp(before_text)
    cmake = build_cmake(before_cmake)

    for label, content in (
        ("raft_node_internal.h", internal_h),
        ("raft_recovery.cpp", recovery_cpp),
        ("raft_apply.cpp", apply_cpp),
        ("raft_node.cpp", raft_cpp),
        ("CMakeLists.txt", cmake),
    ):
        check("\r" not in content, f"{label} 生成为 LF（无 CRLF）")

    INTERNAL_H.write_bytes(internal_h.encode("utf-8"))
    RECOVERY_CPP.write_bytes(recovery_cpp.encode("utf-8"))
    APPLY_CPP.write_bytes(apply_cpp.encode("utf-8"))
    AFTER.write_bytes(raft_cpp.encode("utf-8"))
    AFTER_CMAKE.write_bytes(cmake.encode("utf-8"))

    # ── 2) 自检：逐字节包含被搬块 ─────────────────────────────────
    check(recovery_block in recovery_cpp, "raft_recovery.cpp 逐字节包含 319-629 原文")
    check(apply_block in apply_cpp, "raft_apply.cpp 逐字节包含 630-712 原文")
    check(template_text in internal_h, "raft_node_internal.h 逐字节包含 44-55 原文")
    moved_defs = [
        "PersistTermVoteLocked", "PersistHardStateLocked", "LoadHardState", "CompactWal",
        "WalFsyncCount", "RecoverFromWal", "RecoveryDiag", "FailRecovery", "FinishRecovery",
    ]
    check(all(f"RaftNode::{n}(" in recovery_cpp for n in moved_defs),
          "raft_recovery.cpp 含全部 9 个 recovery 定义")
    check("RaftNode::ApplyCommitted(" in apply_cpp, "raft_apply.cpp 含 ApplyCommitted")

    print()
    for label, path in (
        ("src/replication/raft_node.cpp", AFTER),
        ("src/replication/raft_recovery.cpp", RECOVERY_CPP),
        ("src/replication/raft_apply.cpp", APPLY_CPP),
        ("src/replication/raft_node_internal.h", INTERNAL_H),
        ("src/replication/CMakeLists.txt", AFTER_CMAKE),
    ):
        data = path.read_bytes()
        print(f"      {label}\t{len(data.decode('utf-8').splitlines())} 行\t{len(data)} B\t{sha(data)}")
    print()
    print("== apply_s4_split: OK ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
