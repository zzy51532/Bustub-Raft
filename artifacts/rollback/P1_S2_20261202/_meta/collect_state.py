#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S2 落盘后状态采集（只读）：行数/字节/token/sha256/构建产物/环境 → _meta/evidence/state.txt。

token 词法与 s2_equiv.py 同源（直接复用其 Lexer，避免两份实现漂移）。
"""

from __future__ import annotations

import hashlib
import importlib.util
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S2_20261202"
OUT = ROLL / "_meta/evidence/state.txt"


def sha(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load_lexer():
    spec = importlib.util.spec_from_file_location("s2_equiv", ROLL / "_meta/s2_equiv.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)  # type: ignore[union-attr]
    return mod.toks


def file_line(label: str, rel: str, toks) -> str:
    path = ROOT / rel
    data = path.read_bytes()
    text = data.decode("utf-8")
    mtime = path.stat().st_mtime
    return (
        f"  {label:<26} {rel:<58} 行={text.count(chr(10)):>5} 字节={len(data):>7} "
        f"tokens={len(toks(text)):>6} sha256={sha(path)[:16]}…"
    )


def bin_line(label: str, rel: str) -> str:
    path = ROOT / rel
    if not path.is_file():
        return f"  {label:<26} {rel:<58} MISSING"
    st = path.stat()
    return f"  {label:<26} {rel:<58} {st.st_size:>10}B sha256={sha(path)[:16]}…"


def main() -> int:
    toks = load_lexer()
    lines: list[str] = []
    lines.append("== P1-S2（49b §3.4 wire codec 拆分）落盘状态 ==")
    lines.append("")
    lines.append("== 改动面（4 改/增 + 1 新增内部头 + 1 冻结头零 diff）")
    lines.append("[before（P1-S1 after，备份副本）]")
    lines.append(file_line("before tcp_transport.cpp", "artifacts/rollback/P1_S2_20261202/files/src/replication/tcp_transport.cpp", toks))
    lines.append("[after]")
    lines.append(file_line("改 tcp_transport.cpp", "src/replication/tcp_transport.cpp", toks))
    lines.append(file_line("新 wire_codec.cpp", "src/replication/wire_codec.cpp", toks))
    lines.append(file_line("新 wire_codec_internal.h", "src/replication/wire_codec_internal.h", toks))
    lines.append(file_line("改 CMakeLists.txt", "src/replication/CMakeLists.txt", toks))
    lines.append(file_line("改 verify_dir1.sh", "scripts/linux/verify_dir1.sh", toks))
    lines.append(file_line("零diff tcp_transport.h", "src/include/replication/tcp_transport.h", toks))
    lines.append("")
    lines.append("== after_files.sha256（完整 sha256 见同目录）")
    for rel in [
        "src/replication/tcp_transport.cpp",
        "src/replication/wire_codec.cpp",
        "src/replication/wire_codec_internal.h",
        "src/replication/CMakeLists.txt",
        "scripts/linux/verify_dir1.sh",
        "src/include/replication/tcp_transport.h",
    ]:
        lines.append(f"  {sha(ROOT / rel)}  {rel}")
    lines.append("")
    lines.append("== 构建产物")
    lines.append("[Linux (WSL, build-linux, Ninja/RelWithDebInfo/g++ 15.2.0)]")
    for rel in [
        "build-linux/bin/replicationd",
        "build-linux/bin/raftctl",
        "build-linux/bin/bustub-replica",
        "build-linux/test/replication_protocol_test",
        "build-linux/test/tcp_robustness_test",
        "build-linux/test/append_batch_test",
        "build-linux/test/sql_rpc_version_test",
        "build-linux/test/chunked_snapshot_test",
        "build-linux/lib/libbustub.a",
    ]:
        lines.append(bin_line("linux", rel))
    lines.append("[Windows (MinGW g++ 13.2.0, build，仅本节要求的 bustub_replication OBJECT 目标)]")
    lines.append(bin_line("windows-obj", "build/src/replication/CMakeFiles/bustub_replication.dir/wire_codec.cpp.obj"))
    lines.append(bin_line("windows-obj", "build/src/replication/CMakeFiles/bustub_replication.dir/tcp_transport.cpp.obj"))
    lines.append("")
    lines.append("== token 账（去注释/空白；见 _meta/s2_equiv.py E9）")
    lines.append("  tcp_transport.cpp before tokens = 17650（2561 行）")
    lines.append("    - 被搬 wire 块 tokens        = 7095（第 59-957 行，899 行；tokens 守恒 E9a）")
    lines.append("    + #include wire_codec_internal.h = 3")
    lines.append("    + 48 行显式 using             = 240")
    lines.append("  tcp_transport.cpp after  tokens = 10798（1712 行）  （17650 − 7095 + 3 + 240 = 10798）")
    lines.append("  新文件 tokens: wire_codec.cpp=6786（876 行） / wire_codec_internal.h=1227（145 行） / 合计=8013")
    lines.append("  43 纯 wire 函数 body tokens = 5761；46 函数（含帧读写/常量时间比较）body tokens = 6193")
    lines.append("")
    lines.append("== 环境")
    lines.append("  WSL: cmake 4.2.3 | ninja 1.13.2 | g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0 | clang-format 19.1.5 | python 3.14.4")
    lines.append("  Windows: cmake 3.31.6-msvc6 | ninja 1.12.1（VS2022 内置） | MinGW g++ 13.2.0")
    lines.append("")
    lines.append("== 本次会话改动/新增文件（相对 P1-S2 before）")
    lines.append("  改：src/replication/tcp_transport.cpp")
    lines.append("  改：src/replication/CMakeLists.txt")
    lines.append("  改：scripts/linux/verify_dir1.sh")
    lines.append("  新：src/replication/wire_codec.cpp")
    lines.append("  新：src/replication/wire_codec_internal.h")
    lines.append("  零 diff：src/include/replication/tcp_transport.h")
    lines.append("  未动（S3 范围）：src/replication/tcp_transport.cpp 的 ReplicaServer/TcpTransport/tls_server_thread 全部原样")

    text = "\n".join(lines) + "\n"
    OUT.write_bytes(text.encode("utf-8"))
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
