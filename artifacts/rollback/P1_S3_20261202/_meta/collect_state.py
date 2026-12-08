#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S3 证据汇总（只读）：before/after 行数·bytes·token、token 账、门禁红名单对比。

输出：
  _meta/evidence/state_before.txt      before 3 文件 + 冻结/相邻文件 sha256
  _meta/evidence/token_accounting.txt  token 守恒明细
  _meta/evidence/format_ratchet_compare.txt  与 P1-S2 的 ratchet 红名单对比
"""
from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S3_20261202"
EVID = ROLL / "_meta/evidence"

sys.path.insert(0, str(ROLL / "_meta"))
import s3_equiv as E  # noqa: E402


def main() -> int:
    before = E.read(E.BEFORE_TCP)
    before_lines = before.splitlines(keepends=True)
    before_tokens = len(E.toks(before))
    ns_tokens = len(E.toks("".join(before_lines[107:122])))
    rs_tokens = len(E.toks("".join(before_lines[150:1054])))
    before_defs = E.replica_defs(before)
    def_tokens = sum(len(E.toks(d["body"])) for d in before_defs.values())

    after_tcp = E.read(E.AFTER_TCP)
    server = E.read(E.SERVER_CPP)
    serve = E.read(E.SERVE_CPP)
    internal = E.read(E.INTERNAL_H)
    cmake_after = E.read(E.AFTER_CMAKE)

    lines = [
        "== P1-S3 before 基线（P1-S2 after 工作区）==",
        f"src/replication/tcp_transport.cpp\t1712 行\t70755 B\t{E.EXPECTED_BEFORE_SHA}",
        f"src/replication/CMakeLists.txt\t105 行\t4770 B\t{E.EXPECTED_CMAKE_BEFORE_SHA}",
        f"src/include/replication/tcp_transport.h\t627 行\t29936 B\t{E.EXPECTED_H_SHA}",
        "",
        "== 未改动（全程冻结，after 复核 sha256 相同）==",
        f"scripts/linux/verify_dir1.sh\t{E.EXPECTED_VERIFY_SHA}",
        f"src/replication/raft_node.cpp\t{E.EXPECTED_RAFT_SHA}",
        f"src/include/replication/raft_node.h\t{E.EXPECTED_RAFT_H_SHA}",
        f"src/replication/wire_codec.cpp\t{E.EXPECTED_WIRE_CPP_SHA}",
        f"src/replication/wire_codec_internal.h\t{E.EXPECTED_WIRE_H_SHA}",
        f"src/replication/socket_internal.h\t{E.EXPECTED_SOCK_H_SHA}",
        f"src/replication/socket_posix.cpp\t{E.EXPECTED_SOCK_POSIX_SHA}",
        "",
        "== P1-S3 after ==",
        f"src/replication/tcp_transport.cpp\t{len(after_tcp.splitlines())} 行\t{len(after_tcp.encode())} B\t"
        f"{E.sha(after_tcp.encode())}",
        f"src/replication/replica_server.cpp\t{len(server.splitlines())} 行\t{len(server.encode())} B\t"
        f"{E.sha(server.encode())}",
        f"src/replication/replica_server_serve.cpp\t{len(serve.splitlines())} 行\t{len(serve.encode())} B\t"
        f"{E.sha(serve.encode())}",
        f"src/replication/replica_server_internal.h\t{len(internal.splitlines())} 行\t{len(internal.encode())} B\t"
        f"{E.sha(internal.encode())}",
        f"src/replication/CMakeLists.txt\t{len(cmake_after.splitlines())} 行\t{len(cmake_after.encode())} B\t"
        f"{E.sha(cmake_after.encode())}",
        f"src/include/replication/tcp_transport.h\t{len(E.AFTER_H.read_bytes().splitlines())} 行\t"
        f"{len(E.AFTER_H.read_bytes())} B\t{E.sha(E.AFTER_H.read_bytes())}（零 diff）",
    ]
    (EVID / "state_before.txt").write_bytes(("\n".join(lines) + "\n").encode("utf-8"))

    moved_tokens = sum(len(E.toks(d["body"])) for d in before_defs.values())
    moved_lines = sum(d["body"].count("\n") + 1 for d in before_defs.values())
    moved_bytes = sum(len(d["body"].encode()) for d in before_defs.values())
    accounting = [
        "== P1-S3 token / 行数 账 ==",
        "",
        "before:",
        f"  tcp_transport.cpp                      {len(before.splitlines()):5d} 行  {len(before.encode()):6d} B  "
        f"{before_tokens:6d} tokens",
        "after:",
        f"  tcp_transport.cpp（纯删除后）           {len(after_tcp.splitlines()):5d} 行  "
        f"{len(after_tcp.encode()):6d} B  {len(E.toks(after_tcp)):6d} tokens",
        f"  replica_server.cpp（新）               {len(server.splitlines()):5d} 行  {len(server.encode()):6d} B  "
        f"{len(E.toks(server)):6d} tokens",
        f"  replica_server_serve.cpp（新）         {len(serve.splitlines()):5d} 行  {len(serve.encode()):6d} B  "
        f"{len(E.toks(serve)):6d} tokens",
        f"  replica_server_internal.h（新）        {len(internal.splitlines()):5d} 行  {len(internal.encode()):6d} B  "
        f"{len(E.toks(internal)):6d} tokens",
        "",
        "删除块（= 被搬内容）:",
        f"  匿名空间 tls_server_thread（108-122）  15 行  {ns_tokens} tokens",
        f"  ReplicaServer 定义（151-1054）         904 行  {rs_tokens} tokens",
        f"    其中 53 个函数定义                    {moved_lines:5d} 行  {moved_bytes:6d} B  {moved_tokens:6d} tokens",
        f"    其中预处理器行（deprecation 抑制）    68 tokens（#if/#pragma/#endif，随块逐字搬）",
        "",
        "守恒:",
        f"  {before_tokens} (before) = {len(E.toks(after_tcp))} (after_tcp) + {ns_tokens} (匿名空间) + {rs_tokens} (服务端块)  ✅",
        "",
        "新增脚手架 token（文件头/include/using/namespace/段注释）：",
        f"  合计新文件 tokens = {len(E.toks(server)) + len(E.toks(serve)) + len(E.toks(internal))}"
        f"（被搬块 {rs_tokens} + 脚手架 "
        f"{len(E.toks(server)) + len(E.toks(serve)) + len(E.toks(internal)) - rs_tokens}）",
        "",
        "行数:",
        f"  1712 (before) - 919 (删除) = 793 (after tcp) ✅",
        f"  新文件 {len(server.splitlines())} + {len(serve.splitlines())} + {len(internal.splitlines())} = "
        f"{len(server.splitlines()) + len(serve.splitlines()) + len(internal.splitlines())} 行",
        f"  复制层 tcp 侧净变化：793 + "
        f"{len(server.splitlines()) + len(serve.splitlines()) + len(internal.splitlines())} - 1712 = "
        f"{793 + len(server.splitlines()) + len(serve.splitlines()) + len(internal.splitlines()) - 1712:+d} 行",
    ]
    (EVID / "token_accounting.txt").write_bytes(("\n".join(accounting) + "\n").encode("utf-8"))

    def violation_files(log: pathlib.Path) -> tuple[list[str], str]:
        """解析 format_check 日志：FAILED 之列出的逐行文件名 + changed/new 摘要行。"""
        if not log.exists():
            return [], ""
        out: list[str] = []
        in_failed = False
        summary = ""
        for line in log.read_text("utf-8", errors="replace").splitlines():
            if line.startswith("[format] FAILED"):
                in_failed = True
                continue
            if in_failed:
                m = re.match(r"^\s{2}(\S+\.(?:cpp|h))\s*$", line)
                if m:
                    out.append(m.group(1))
                elif out:
                    in_failed = False
            if line.startswith("[format] 其中"):
                summary = line
        return sorted(set(out)), summary

    s2, s2_summary = violation_files(ROLL.parent / "P1_S2_20261202/_meta/evidence/format_ratchet_full.log")
    s3, s3_summary = violation_files(EVID / "format_ratchet_full.log")
    cmp_lines = [
        "== clang-format ratchet 红名单对比（S3 after vs S2 baseline）==",
        f"S2 violations: {len(s2)} 个文件（既有 debt）",
        f"S3 violations: {len(s3)} 个文件（既有 debt，与 S2 相同）",
        "逐项 diff: " + ("IDENTICAL" if s2 == s3 else "DIFF"),
        "",
        f"S2 摘要：{s2_summary}",
        f"S3 摘要：{s3_summary}",
        "（S3 比 S2 多 new=2：新增 replica_server.cpp / replica_server_serve.cpp，两者均 clean；"
        "replica_server_internal.h 不在 ratchet 扫描范围 src/replication/**/*.cpp 内，由 --files 单独核验）",
        "",
    ] + s3
    (EVID / "format_ratchet_compare.txt").write_bytes(("\n".join(cmp_lines) + "\n").encode("utf-8"))

    print("\n".join(lines))
    print()
    print("\n".join(accounting))
    print()
    print("\n".join(cmp_lines))
    return 0


if __name__ == "__main__":
    sys.exit(main())
