#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S3 机械搬移：从 tcp_transport.cpp 拆出 ReplicaServer 服务端（49b §3.5）。

before = artifacts/rollback/P1_S3_20261202/files/src/replication/tcp_transport.cpp
         （P1-S2 after 工作区，1712 行，sha256 84d3ae29...）

动作（只删/只插，函数体逐字截取、不经过任何手工编辑）：
  A. tcp_transport.cpp  删除 2 个块（匿名空间 tls_server_thread、ReplicaServer 全部定义）；
  B. replica_server_internal.h  新增：前向声明 + inline thread_local tls_server_thread；
  C. replica_server.cpp         新增：ReplicaServer 装配/生命周期/Facade（50 个定义）；
  D. replica_server_serve.cpp   新增：ReplicaServer 服务线程/入站 RPC（3 个定义：Apply/ServeLoop/ServeConnection）；
  E. src/replication/CMakeLists.txt  加 2 个源（+2 行注释）。

行尾统一 LF；UTF-8 写盘。
"""
from __future__ import annotations

import hashlib
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S3_20261202"
BEFORE_TCP = ROLL / "files/src/replication/tcp_transport.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/tcp_transport.h"

AFTER_TCP = ROOT / "src/replication/tcp_transport.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/tcp_transport.h"
SERVER_CPP = ROOT / "src/replication/replica_server.cpp"
SERVE_CPP = ROOT / "src/replication/replica_server_serve.cpp"
INTERNAL_H = ROOT / "src/replication/replica_server_internal.h"

EXPECTED_BEFORE_SHA = "84d3ae294b88d733da866e1373ce3c81ecb3fbcc847d31cb2db88d24179bf7c8"
EXPECTED_BEFORE_CMAKE_SHA = "348c52ac3443c0bd51c351b329b05657545b5ab6649d892dfc5255c3e87e6d5a"
EXPECTED_H_SHA = "83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb"

# before 行号（1-based，含端点）
NS_START, NS_END = 108, 122          # 匿名空间 `namespace {` … `}  // namespace` + 其后空行
RS_START, RS_SPLIT = 151, 734        # ReplicaServer 段头 … Term() + 其后空行
SERVE_START, SERVE_END = 735, 1054   # Apply 前导注释 … ServeConnection 结尾 `}`
TCP_AFTER = 1055                     # TcpTransport 段头


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_lf(path: pathlib.Path, text: str) -> None:
    data = text.encode("utf-8")
    if b"\r" in data:
        raise SystemExit(f"拒绝写入 CRLF：{path}")
    path.write_bytes(data)


def main() -> int:
    if not BEFORE_TCP.is_file():
        raise SystemExit(f"缺备份副本：{BEFORE_TCP}")
    before_raw = BEFORE_TCP.read_bytes()
    before = before_raw.decode("utf-8")
    lines = before.splitlines(keepends=True)

    if sha(before_raw) != EXPECTED_BEFORE_SHA:
        raise SystemExit(f"before 副本 sha256 不符：{sha(before_raw)}")
    if sha(AFTER_TCP.read_bytes()) != EXPECTED_BEFORE_SHA:
        raise SystemExit("工作区 tcp_transport.cpp 不是 P1-S3 before 基线（已改动？先回滚）")
    if sha(AFTER_H.read_bytes()) != EXPECTED_H_SHA:
        raise SystemExit("tcp_transport.h 不是冻结基线（先检查）")
    if BEFORE_H.read_bytes() != AFTER_H.read_bytes():
        raise SystemExit("tcp_transport.h 与备份不一致")
    if sha(AFTER_CMAKE.read_bytes()) != EXPECTED_BEFORE_CMAKE_SHA:
        raise SystemExit("CMakeLists.txt 不是登记基线")
    for p in (SERVER_CPP, SERVE_CPP, INTERNAL_H):
        if p.exists():
            raise SystemExit(f"S3 新文件已存在（先回滚）：{p}")

    if len(lines) != 1712:
        raise SystemExit(f"行数异常：{len(lines)}")
    assert lines[NS_START - 1].startswith("namespace {"), lines[NS_START - 1]
    assert lines[NS_END - 2].startswith("}  // namespace"), lines[NS_END - 2]
    assert lines[NS_END - 1].strip() == "", lines[NS_END - 1]
    assert lines[RS_START - 1].startswith("//==="), lines[RS_START - 1]
    assert lines[RS_START].startswith("// ReplicaServer"), lines[RS_START]
    assert lines[RS_SPLIT].lstrip().startswith("// S5c：follower 侧 AppendEntries"), lines[RS_SPLIT]
    assert lines[SERVE_END - 1].startswith("}"), lines[SERVE_END - 1]
    assert lines[TCP_AFTER - 1].startswith("//===") and "TcpTransport" in lines[TCP_AFTER], lines[TCP_AFTER]

    ns_block = "".join(lines[NS_START - 1 : NS_END])       # 108-122
    server_block = "".join(lines[RS_START - 1 : RS_SPLIT])  # 151-734
    serve_block = "".join(lines[SERVE_START - 1 : SERVE_END])  # 735-1054

    # ── A. tcp_transport.cpp = 1-107 + 123-150 + 1055-1712（纯删除） ──
    after_tcp = "".join(lines[: NS_START - 1]) + "".join(lines[NS_END : RS_START - 1]) + "".join(lines[TCP_AFTER - 1 :])

    # ── B. replica_server_internal.h ──
    internal_h = """\
//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_server_internal.h
//
// Identification: src/replication/replica_server_internal.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S3（49b §3.5）：ReplicaServer 服务端拆分的内部共享声明层。
//
// 只放跨 TU 共用的一个符号：线程归属标记 `tls_server_thread`（原 tcp_transport.cpp
// 匿名命名空间里的 TU 级 thread_local）。拆成 replica_server.cpp / replica_server_serve.cpp
// 两个 TU 后必须保证全树只有一份变量，故改为 C++17 `inline thread_local` 放进本头；
// 两个 TU 各自 `using tcp_internal::tls_server_thread;`，调用点逐字不变。
//
// 本头只做前向声明（不 include tcp_transport.h），避免扩大所有包含者的编译面。
// 内部层：不属于 61 条兼容 API（`src/include/replication/tcp_transport.h` 零改动）。
//
//===----------------------------------------------------------------------===//

#pragma once

namespace bustub::replication {

class ReplicaServer;

namespace tcp_internal {

/**
 * B6/T05：线程归属标记。
 *
 * 在 ServeLoop / ServeConnection（worker）/ RaftLoop 入口置为所属 ReplicaServer。
 * Stop/StopRaft/Shutdown/StartRaft 先检查它：若调用线程就是本 server 的后台线程，
 * 记录 kError 后拒绝执行——否则 join 自己 = 永久挂起，违反 C15-6 第 3 条。
 * 用 thread_local 而不是比较 std::thread::id，是为了避免与 Start()/Stop() 并发时
 * 读 std::thread 对象的 data race（那些路径本身也在 lifecycle_latch_ 外读取）。
 */
inline thread_local const ReplicaServer *tls_server_thread = nullptr;

}  // namespace tcp_internal

}  // namespace bustub::replication
"""

    # ── C. replica_server.cpp ──
    server_cpp = """\
//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_server.cpp
//
// Identification: src/replication/replica_server.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S3（49b §3.5）：ReplicaServer 装配 / 生命周期 / Facade 转发（从 tcp_transport.cpp 拆出）。
// 50 个成员函数定义（ctor/dtor + 48 个方法）逐字搬自拆分前 tcp_transport.cpp 第 151-734 行；
// 只改文件位置，不改函数体 / 锁序 / 调用点。类声明仍在 tcp_transport.h（零 diff）。
//
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>  // NOLINT
#include <mutex>   // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "replica_server_internal.h"
#include "replication/crc32.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"
#include "socket_internal.h"
#include "wire_codec_internal.h"

namespace bustub::replication {
// P1-S3（49b §3.5）：从 tcp_transport.cpp 拆出；显式 using 保持原调用点逐字不变。
using tcp_internal::CloseSocket;
using tcp_internal::EnsureWinsock;
using tcp_internal::kInvalidSocket;
using tcp_internal::ShutdownSocket;
using tcp_internal::Socket;
using tcp_internal::tls_server_thread;
// P1-S2（49b §3.4）：wire 符号在 tcp_internal；ctor 里以 `&FillAppendEntries` 引用。
using tcp_internal::FillAppendEntries;

""" + server_block + """}  // namespace bustub::replication
"""

    # ── D. replica_server_serve.cpp ──
    serve_cpp = """\
//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_server_serve.cpp
//
// Identification: src/replication/replica_server_serve.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S3（49b §3.5）：ReplicaServer 服务线程 / 入站 RPC 分发（从 tcp_transport.cpp 拆出）。
// 3 个成员函数定义（Apply / ServeLoop / ServeConnection）逐字搬自拆分前 tcp_transport.cpp
// 第 735-1054 行；只改文件位置，不改函数体 / 锁序 / 调用点。
// 每连接一线程、认证、C6 协议协商入口、全部 RPC 分发都在这里。
//
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <algorithm>
#include <atomic>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <memory>  // NOLINT
#include <mutex>   // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replica_server_internal.h"
#include "replication/crc32.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"
#include "socket_internal.h"
#include "wire_codec_internal.h"

namespace bustub::replication {
// P1-S3（49b §3.5）：从 tcp_transport.cpp 拆出；显式 using 保持原调用点逐字不变。
using tcp_internal::CloseSocket;
using tcp_internal::kAcceptPollMs;
using tcp_internal::kInvalidSocket;
using tcp_internal::kSocketTimeoutMs;
using tcp_internal::SetNoDelay;
using tcp_internal::SetSocketTimeouts;
using tcp_internal::Socket;
using tcp_internal::tls_server_thread;
using tcp_internal::WaitReadable;
// P1-S2（49b §3.4）：wire 符号在 tcp_internal；显式 using 保持原调用点逐字不变。
using tcp_internal::ByteWriter;
using tcp_internal::ConstantTimeEquals;
using tcp_internal::DecodeAppendRequest;
using tcp_internal::DecodeAuth;
using tcp_internal::DecodePeerFaults;
using tcp_internal::DecodePropose;
using tcp_internal::DecodeProtocolHello;
using tcp_internal::DecodeQuery;
using tcp_internal::DecodeRequestVote;
using tcp_internal::DecodeSnapshotChunk;
using tcp_internal::DecodeSnapshotRequest;
using tcp_internal::DecodeSqlRequest;
using tcp_internal::EncodeAppendReply;
using tcp_internal::EncodePeerFaultsReply;
using tcp_internal::EncodeProposeReply;
using tcp_internal::EncodeProtocolReply;
using tcp_internal::EncodeQueryReply;
using tcp_internal::EncodeReplicaStats;
using tcp_internal::EncodeRequestVoteReply;
using tcp_internal::EncodeSnapshotChunkReply;
using tcp_internal::EncodeSnapshotReply;
using tcp_internal::EncodeSqlReply;
using tcp_internal::EncodeTakeSnapshotReply;
using tcp_internal::MsgType;
using tcp_internal::ReadFrame;
using tcp_internal::WriteFrame;

//===----------------------------------------------------------------------===//
// ReplicaServer：服务线程 / 入站 RPC 分发
//===----------------------------------------------------------------------===//

""" + serve_block + """
}  // namespace bustub::replication
"""

    # ── E. CMakeLists.txt = before + 4 行（2 注释 + 2 源） ──
    cmake_before = BEFORE_CMAKE.read_bytes().decode("utf-8")
    cmake_lines = cmake_before.splitlines(keepends=True)
    anchor = "  tcp_transport.cpp\n"
    if cmake_lines[44] != anchor:
        raise SystemExit(f"CMake 锚点行不符：{cmake_lines[44]!r}")
    insert = (
        "  # P1-S3（49b §3.5）：ReplicaServer 服务端从 tcp_transport.cpp 拆出（装配/生命周期 +\n"
        "  # 入站 RPC 分发两个 TU）；线程归属标记在 replica_server_internal.h（inline thread_local）。\n"
        "  replica_server.cpp\n"
        "  replica_server_serve.cpp\n"
    )
    cmake_after = "".join(cmake_lines[:45]) + insert + "".join(cmake_lines[45:])

    # ── 写盘 ──
    write_lf(AFTER_TCP, after_tcp)
    write_lf(INTERNAL_H, internal_h)
    write_lf(SERVER_CPP, server_cpp)
    write_lf(SERVE_CPP, serve_cpp)
    write_lf(AFTER_CMAKE, cmake_after)

    def stat(p: pathlib.Path) -> str:
        data = p.read_bytes()
        return f"{p.relative_to(ROOT)}: {len(data.splitlines())} 行 / {len(data)} B / sha256 {sha(data)[:16]}…"

    print("== P1-S3 机械搬移完成 ==")
    for p in (AFTER_TCP, INTERNAL_H, SERVER_CPP, SERVE_CPP, AFTER_CMAKE, AFTER_H):
        print("  " + stat(p))
    print(f"  删除块 1（匿名空间 tls_server_thread）：before 第 {NS_START}-{NS_END} 行（{NS_END - NS_START + 1} 行）")
    print(f"  删除块 2（ReplicaServer 定义）：before 第 {RS_START}-{SERVE_END} 行（{SERVE_END - RS_START + 1} 行）")
    print(f"  其中 replica_server.cpp 块 = 第 {RS_START}-{RS_SPLIT} 行（{RS_SPLIT - RS_START + 1} 行）；"
          f"serve 块 = 第 {SERVE_START}-{SERVE_END} 行（{SERVE_END - SERVE_START + 1} 行）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
