#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S1 落盘脚本：把 tcp_transport.cpp 的平台 socket 层拆到 socket_internal.h / socket_*.cpp。

本脚本**只做机械搬移**（删除 include 块 + 删除 57~270 区 + 加 include/using），
不重排其余文本、不改任何调用点。拆分前文件取自
``artifacts/rollback/P1_S1_20261202/files/src/replication/tcp_transport.cpp``（格式化后工作区副本），
并先断言工作区文件与该副本逐字节一致（before 基线）。
"""

from __future__ import annotations

import hashlib
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]  # repo root
BEFORE = ROOT / "artifacts/rollback/P1_S1_20261202/files/src/replication/tcp_transport.cpp"
TARGET = ROOT / "src/replication/tcp_transport.cpp"

INCLUDE_LINE = '#include "socket_internal.h"\n'

# 17 个裸符号：显式 using 保持原调用点逐字不变（49b §4.8 R3：限定名 + 显式 using）。
USING_BLOCK = """\
// P1-S1（49b §3.3）：平台 socket 原语已搬到 tcp_internal（声明/常量/RAII 在 socket_internal.h），
// 这里用显式 using 保持原调用点逐字不变。
using tcp_internal::Socket;
using tcp_internal::kInvalidSocket;
using tcp_internal::CloseSocket;
using tcp_internal::RecvAll;
using tcp_internal::SendAll;
using tcp_internal::EnsureWinsock;
using tcp_internal::kSocketTimeoutMs;
using tcp_internal::kConnectTimeoutMs;
using tcp_internal::SetSocketTimeouts;
using tcp_internal::kVoteTimeoutMs;
using tcp_internal::kAppendTimeoutMs;
using tcp_internal::SocketTimeoutScope;
using tcp_internal::SetNoDelay;
using tcp_internal::ConnectSocket;
using tcp_internal::kAcceptPollMs;
using tcp_internal::ShutdownSocket;
using tcp_internal::WaitReadable;
"""


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def fail(msg: str) -> None:
    print("FAIL: " + msg)
    sys.exit(1)


def main() -> int:
    before_bytes = BEFORE.read_bytes()
    target_bytes = TARGET.read_bytes()
    if before_bytes != target_bytes:
        fail("工作区 tcp_transport.cpp 与 P1-S1 before 副本不一致（先确认基线）")
    text = before_bytes.decode("utf-8")
    lines = text.splitlines(keepends=True)

    def find(pred, start=0, what="line"):
        for i in range(start, len(lines)):
            if pred(lines[i]):
                return i
        fail(f"找不到 {what}")
        raise AssertionError

    # 1) 平台 include 块：以 `#ifdef _WIN32` + winsock2 开头、以第 53 行 `#endif` 结尾。
    inc_start = find(lambda ln: ln.strip() == "#ifdef _WIN32")
    if lines[inc_start + 1].strip() != "#include <winsock2.h>":
        fail("include 块起点不符合预期")
    inc_end = inc_start
    while lines[inc_end].strip() != "#endif":
        inc_end += 1
    if lines[inc_end + 1].strip() != "":
        fail("include 块结尾后应为空行")
    if lines[inc_end + 2].strip() != "namespace bustub::replication {":
        fail("include 块后应是 namespace bustub::replication {")
    inc_block = lines[inc_start : inc_end + 1]

    # 2) socket helpers 区：`#ifdef _WIN32` + `using Socket = SOCKET;` 起，
    #    到 `#endif` + `}` + 空行 + Wire format 段注释 止。
    sock_start = None
    for i in range(inc_end + 1, len(lines) - 1):
        if lines[i].strip() == "#ifdef _WIN32" and lines[i + 1].strip() == "using Socket = SOCKET;":
            sock_start = i
            break
    if sock_start is None:
        fail("找不到 socket 区起点（#ifdef _WIN32 + using Socket = SOCKET;）")
    sock_end = sock_start
    while True:
        if (
            lines[sock_end].strip() == "#endif"
            and lines[sock_end + 1].strip() == "}"
            and lines[sock_end + 2].strip() == ""
            and lines[sock_end + 3].startswith("//===")
        ):
            break
        sock_end += 1
    sock_block = lines[sock_start : sock_end + 3]  # 含尾部空行
    # 区内不得有 `#if defined(_WIN32)` 之外的平台条件（拆分脚本只认 _WIN32）。
    for ln in sock_block:
        s = ln.strip()
        if s.startswith("#if") or s.startswith("#else") or s.startswith("#endif"):
            if "_WIN32" not in s and not s.startswith(("#else", "#endif")):
                fail(f"socket 区出现非 _WIN32 条件：{s}")

    # 3) 生成 after：删除两块 + 加 include + 加 using。
    #    include 块连同其后的空行一起删，保留其前的空行（wal_writer.h 之后只留一行空行）。
    out = lines[:inc_start] + lines[inc_end + 2 : sock_start] + lines[sock_end + 3 :]
    # 删掉 include 块后，wal_writer.h 与 namespace 之间原来只剩一个空行（保留）。
    wal_idx = None
    for i, ln in enumerate(out):
        if ln.strip() == '#include "replication/wal_writer.h"':
            wal_idx = i
            break
    if wal_idx is None:
        fail("找不到 wal_writer.h include")
    out = out[: wal_idx + 1] + [INCLUDE_LINE] + out[wal_idx + 1 :]

    ns_idx = None
    for i, ln in enumerate(out):
        if ln.strip() == "namespace bustub::replication {":
            ns_idx = i
            break
    if ns_idx is None:
        fail("找不到 namespace bustub::replication {")
    out = out[: ns_idx + 1] + [USING_BLOCK] + out[ns_idx + 1 :]

    after_text = "".join(out)
    TARGET.write_bytes(after_text.encode("utf-8"))

    # 证据：把三块被搬走的原文另存，供报告核对。
    meta = ROOT / "artifacts/rollback/P1_S1_20261202/_meta"
    meta.mkdir(parents=True, exist_ok=True)
    (meta / "moved_include_block.txt").write_bytes("".join(inc_block).encode("utf-8"))
    (meta / "moved_socket_block.txt").write_bytes("".join(sock_block).encode("utf-8"))
    (meta / "after_tcp_transport.sha256").write_text(sha(TARGET.read_bytes()) + "\n")
    print(f"include block: lines {inc_start + 1}-{inc_end + 1} ({len(inc_block)} lines)")
    print(f"socket  block: lines {sock_start + 1}-{sock_end + 1} ({len(sock_block)} lines incl. trailing blank)")
    print(f"before sha256: {sha(before_bytes)}")
    print(f"after  sha256: {sha(TARGET.read_bytes())}")
    print(f"before lines: {len(lines)}  after lines: {after_text.count(chr(10))}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
