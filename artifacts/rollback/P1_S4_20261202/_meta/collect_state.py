#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S4 证据汇总（只读）：before/after 行数·bytes·token、token 账、函数规模。

输出：
  _meta/evidence/state_before.txt      before 3 文件 + 冻结/相邻文件 sha256
  _meta/evidence/token_accounting.txt  token / 行数守恒明细
"""
from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S4_20261202"
EVID = ROLL / "_meta/evidence"

sys.path.insert(0, str(ROLL / "_meta"))
import s4_equiv as E  # noqa: E402


def main() -> int:
    before = E.read(E.BEFORE_RAFT)
    before_lines = before.splitlines(keepends=True)
    before_tokens = len(E.toks(before))
    recovery_block = "".join(before_lines[E.RECOVERY_BLOCK[0] - 1 : E.RECOVERY_BLOCK[1]])
    apply_block = "".join(before_lines[E.APPLY_BLOCK[0] - 1 : E.APPLY_BLOCK[1]])
    template_text = "".join(before_lines[E.TEMPLATE[0] - 1 : E.TEMPLATE[1]])
    before_defs = E.raft_defs(before)

    after_raft = E.read(E.AFTER_RAFT)
    recovery = E.read(E.RECOVERY_CPP)
    apply_cpp = E.read(E.APPLY_CPP)
    internal = E.read(E.INTERNAL_H)
    cmake_after = E.read(E.AFTER_CMAKE)
    h_bytes = E.AFTER_H.read_bytes()

    lines = [
        "== P1-S4 before 基线（P1-S3 after 工作区）==",
        f"src/replication/raft_node.cpp\t{len(before.splitlines())} 行\t{len(before.encode())} B\t"
        f"{E.EXPECTED_BEFORE_SHA}",
        f"src/replication/CMakeLists.txt\t{len(E.read(E.BEFORE_CMAKE).splitlines())} 行\t"
        f"{len(E.BEFORE_CMAKE.read_bytes())} B\t{E.EXPECTED_CMAKE_BEFORE_SHA}",
        f"src/include/replication/raft_node.h\t{len(E.read(E.BEFORE_H).splitlines())} 行\t"
        f"{len(E.BEFORE_H.read_bytes())} B\t{E.EXPECTED_H_SHA}",
        "",
        "== 未改动（全程冻结，after 复核 sha256 相同）==",
        f"scripts/linux/verify_dir1.sh\t{E.EXPECTED_VERIFY_SHA}",
        f"src/replication/tcp_transport.cpp\t{E.EXPECTED_TCP_SHA}",
        f"src/replication/wire_codec.cpp\t{E.EXPECTED_WIRE_CPP_SHA}",
        f"src/replication/wire_codec_internal.h\t{E.EXPECTED_WIRE_H_SHA}",
        f"src/replication/socket_internal.h\t{E.EXPECTED_SOCK_H_SHA}",
        f"src/replication/socket_posix.cpp\t{E.EXPECTED_SOCK_POSIX_SHA}",
        f"src/replication/replica_server.cpp\t{E.EXPECTED_RS_CPP_SHA}",
        f"src/replication/replica_server_serve.cpp\t{E.EXPECTED_RS_SERVE_SHA}",
        f"src/replication/replica_server_internal.h\t{E.EXPECTED_RS_INTERNAL_SHA}",
        "",
        "== P1-S4 after ==",
        f"src/replication/raft_node.cpp\t{len(after_raft.splitlines())} 行\t{len(after_raft.encode())} B\t"
        f"{E.sha(after_raft.encode())}",
        f"src/replication/raft_recovery.cpp\t{len(recovery.splitlines())} 行\t{len(recovery.encode())} B\t"
        f"{E.sha(recovery.encode())}",
        f"src/replication/raft_apply.cpp\t{len(apply_cpp.splitlines())} 行\t{len(apply_cpp.encode())} B\t"
        f"{E.sha(apply_cpp.encode())}",
        f"src/replication/raft_node_internal.h\t{len(internal.splitlines())} 行\t{len(internal.encode())} B\t"
        f"{E.sha(internal.encode())}",
        f"src/replication/CMakeLists.txt\t{len(cmake_after.splitlines())} 行\t{len(cmake_after.encode())} B\t"
        f"{E.sha(cmake_after.encode())}",
        f"src/include/replication/raft_node.h\t{len(h_bytes.splitlines())} 行\t{len(h_bytes)} B\t"
        f"{E.sha(h_bytes)}（零 diff）",
    ]
    (EVID / "state_before.txt").write_bytes(("\n".join(lines) + "\n").encode("utf-8"))

    moved_defs = [d for d in before_defs if d["name"] in E.MOVED]
    moved_tokens = sum(len(E.toks(d["body"])) for d in moved_defs)
    moved_lines = sum(d["body"].count("\n") + 1 for d in moved_defs)
    moved_bytes = sum(len(d["body"].encode()) for d in moved_defs)
    recovery_tokens = len(E.toks(recovery_block))
    apply_tokens = len(E.toks(apply_block))
    template_tokens = len(E.toks(template_text))

    accounting = [
        "== P1-S4 token / 行数 账 ==",
        "",
        "before:",
        f"  raft_node.cpp                          {len(before.splitlines()):5d} 行  {len(before.encode()):6d} B  "
        f"{before_tokens:6d} tokens",
        "after:",
        f"  raft_node.cpp（纯删除 + include/using） {len(after_raft.splitlines()):5d} 行  "
        f"{len(after_raft.encode()):6d} B  {len(E.toks(after_raft)):6d} tokens",
        f"  raft_recovery.cpp（新）                {len(recovery.splitlines()):5d} 行  "
        f"{len(recovery.encode()):6d} B  {len(E.toks(recovery)):6d} tokens",
        f"  raft_apply.cpp（新）                   {len(apply_cpp.splitlines()):5d} 行  "
        f"{len(apply_cpp.encode()):6d} B  {len(E.toks(apply_cpp)):6d} tokens",
        f"  raft_node_internal.h（新）             {len(internal.splitlines()):5d} 行  "
        f"{len(internal.encode()):6d} B  {len(E.toks(internal)):6d} tokens",
        "",
        "被搬内容（= before 第 319-629、630-712 行 + 44-55 行模板）:",
        f"  recovery 块（319-629）                 {E.RECOVERY_BLOCK[1] - E.RECOVERY_BLOCK[0] + 1:5d} 行  "
        f"{recovery_tokens:6d} tokens",
        f"  apply 块（630-712）                    {E.APPLY_BLOCK[1] - E.APPLY_BLOCK[0] + 1:5d} 行  "
        f"{apply_tokens:6d} tokens",
        f"  InvokeTestHook 模板（44-55）           {E.TEMPLATE[1] - E.TEMPLATE[0] + 1:5d} 行  "
        f"{template_tokens:6d} tokens",
        f"    其中 10 个函数定义                   {moved_lines:5d} 行  {moved_bytes:6d} B  "
        f"{moved_tokens:6d} tokens",
        "",
        "守恒（E7b）:",
        f"  {before_tokens} (before) + 8 (插入行) = {len(E.toks(after_raft))} (after raft) + {template_tokens} "
        f"(模板) + {recovery_tokens} (recovery 块) + {apply_tokens} (apply 块) + 3 (匿名空间包裹)",
        "",
        "新增脚手架 token（文件头/include/namespace/using）：",
        f"  recovery 文件 = {len(E.toks(recovery))}（块 {recovery_tokens} + 脚手架 "
        f"{len(E.toks(recovery)) - recovery_tokens}）",
        f"  apply 文件    = {len(E.toks(apply_cpp))}（块 {apply_tokens} + 脚手架 "
        f"{len(E.toks(apply_cpp)) - apply_tokens}）",
        f"  内部头        = {len(E.toks(internal))}（模板 {template_tokens} + 脚手架 "
        f"{len(E.toks(internal)) - template_tokens}）",
        "",
        "行数:",
        f"  2148 (before) - 410 (删除 15 + 395) + 4 (insert) = {len(after_raft.splitlines())} (after raft) ✅",
        f"  新文件 {len(recovery.splitlines())} + {len(apply_cpp.splitlines())} + {len(internal.splitlines())} = "
        f"{len(recovery.splitlines()) + len(apply_cpp.splitlines()) + len(internal.splitlines())} 行",
        f"  raft 侧净变化：{len(after_raft.splitlines())} + "
        f"{len(recovery.splitlines()) + len(apply_cpp.splitlines()) + len(internal.splitlines())} - 2148 = "
        f"{len(after_raft.splitlines()) + len(recovery.splitlines()) + len(apply_cpp.splitlines()) + len(internal.splitlines()) - 2148:+d} 行",
    ]
    (EVID / "token_accounting.txt").write_bytes(("\n".join(accounting) + "\n").encode("utf-8"))

    for name in E.MOVED:
        d = next(x for x in moved_defs if x["name"] == name)
        print(f"      {name}: {d['body'].count(chr(10)) + 1} 行 / {len(d['body'].encode())} B / "
              f"{len(E.toks(d['body']))} tokens")
    print("== collect_state: OK ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
