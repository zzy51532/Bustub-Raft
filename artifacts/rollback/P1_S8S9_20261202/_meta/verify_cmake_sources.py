#!/usr/bin/env python3
"""P1-S8（49b §3.10.3）：核对 src/replication/CMakeLists.txt 的 add_library 源列表。

检查项：
  A. add_library(bustub_replication OBJECT ...) 里显式列出的 .cpp 存在；
  B. src/replication/*.cpp 与「CMake 列表（展开 ${BUSTUB_SOCKET_SOURCES} /
     ${BUSTUB_S3_BACKEND_SOURCES}）」的差集恰好等于**三个有意排除项**：
       - replicated_wal.cpp        （P4b legacy，编进 bustub_legacy_replication）
       - s3_object_store_aws.cpp   （BUSTUB_ENABLE_S3=ON + AWSSDK 才编译）
       - s3_object_store_curl.cpp  （BUSTUB_ENABLE_S3=ON + CURL 才编译）
  C. P1 新增的 15 个文件全部在列表/平台变量里（漏一个就不可编译）；
  D. 分组顺序：raft 组全部在 tcp 组之前，tcp 组在平台组之前，平台组在既有模块之前。

只读脚本，不改任何文件。退出码 0 = 全部 PASS。
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
CMAKE = ROOT / "src" / "replication" / "CMakeLists.txt"
REPL_DIR = ROOT / "src" / "replication"

P1_NEW_CPP = [
    "socket_posix.cpp",
    "socket_win32.cpp",
    "wire_codec.cpp",
    "replica_server.cpp",
    "replica_server_serve.cpp",
    "raft_recovery.cpp",
    "raft_apply.cpp",
    "raft_election.cpp",
    "raft_replication.cpp",
    "raft_read.cpp",
    "raft_snapshot.cpp",
]
P1_NEW_TOTAL = 15  # 11 个 .cpp + socket_internal.h / wire_codec_internal.h / replica_server_internal.h / raft_node_internal.h
EXCLUDED = {
    "replicated_wal.cpp": "P4b legacy -> bustub_legacy_replication（src/CMakeLists.txt 单独 add_library）",
    "s3_object_store_aws.cpp": "BUSTUB_ENABLE_S3=ON + AWSSDK 后端（BustubS3Backend.cmake）",
    "s3_object_store_curl.cpp": "BUSTUB_ENABLE_S3=ON + CURL 后端（BustubS3Backend.cmake）",
}
PLATFORM_VARS = {
    "BUSTUB_SOCKET_SOURCES": ["socket_posix.cpp"],  # 本脚本在 Linux/WSL 跑，按 POSIX 分支展开
    "BUSTUB_S3_BACKEND_SOURCES": [],  # 默认 OFF 展开为空
}
# 分组顺序检查用的代表文件（按期望先后）
ORDER = [
    ("rafter", ["raft_node.cpp", "raft_recovery.cpp", "raft_apply.cpp", "raft_election.cpp",
                "raft_replication.cpp", "raft_read.cpp", "raft_snapshot.cpp"]),
    ("tcp", ["tcp_transport.cpp", "replica_server.cpp", "replica_server_serve.cpp", "wire_codec.cpp"]),
    ("platform", ["${BUSTUB_SOCKET_SOURCES}"]),
    ("rest", ["readiness.cpp", "wal_file.cpp"]),
]

failed = 0


def check(cond: bool, message: str) -> None:
    global failed
    print(("PASS  " if cond else "FAIL  ") + message)
    if not cond:
        failed += 1


text = CMAKE.read_text(encoding="utf-8")
start = text.find("add_library(\n  bustub_replication\n  OBJECT")
if start < 0:
    print("FAIL  找不到 add_library(bustub_replication OBJECT ...) 块")
    sys.exit(1)
# 花括号/圆括号配对扫描到 add_library 的右括号
depth = 0
end = -1
for i in range(start, len(text)):
    if text[i] == "(":
        depth += 1
    elif text[i] == ")":
        depth -= 1
        if depth == 0:
            end = i
            break
if end < 0:
    print("FAIL  add_library 块括号不配对")
    sys.exit(1)
block = text[start:end]

tokens: list[str] = []
for line in block.splitlines():
    line = line.split("#", 1)[0].strip()
    if not line:
        continue
    for token in line.split():
        tokens.append(token)

listed: list[str] = []
for token in tokens:
    if token.startswith("${"):
        var = token[2:-1]
        listed.extend(PLATFORM_VARS.get(var, []))
    elif token.endswith(".cpp"):
        listed.append(token)

existing = sorted(p.name for p in REPL_DIR.glob("*.cpp"))
excluded = sorted(EXCLUDED)

# 平台变量 ${BUSTUB_SOCKET_SOURCES} 在 CMake 配置期按平台展开；源列表本身只写变量。
# 因此两个分支都要能对上：POSIX 分支 → socket_posix.cpp；Windows 分支 → socket_win32.cpp。
def expand(platform_cpp: str) -> list[str]:
    out: list[str] = []
    for token in tokens:
        if token.startswith("${"):
            var = token[2:-1]
            if var == "BUSTUB_SOCKET_SOURCES":
                out.append(platform_cpp)
            else:
                out.extend(PLATFORM_VARS.get(var, []))
        elif token.endswith(".cpp"):
            out.append(token)
    return out


branches = {"POSIX": "socket_posix.cpp", "Windows": "socket_win32.cpp"}
check(len(listed) == len(set(listed)), f"add_library 无重复源（{len(listed)} 项）")
for platform_name, platform_cpp in branches.items():
    branch_listed = expand(platform_cpp)
    other = "socket_win32.cpp" if platform_cpp == "socket_posix.cpp" else "socket_posix.cpp"
    expected = sorted(name for name in existing if name not in EXCLUDED and name != other)
    check(sorted(branch_listed) == expected,
          f"[{platform_name} 分支] 源列表 == ls src/replication/*.cpp − 3 个有意排除项 − 另一平台分支"
          f"（{len(branch_listed)} == {len(expected)}）")
check(all((REPL_DIR / name).is_file() for name in P1_NEW_CPP), "P1 新增的 11 个 .cpp 全部存在")
for name in P1_NEW_CPP:
    if name in branches.values():
        check(any(name in expand(p) for p in branches.values()),
              f"P1 新增平台源 {name} 由 ${{BUSTUB_SOCKET_SOURCES}} 覆盖（另一平台分支）")
    else:
        check(name in listed, f"P1 新增 {name} 在源列表内")
check(len(P1_NEW_CPP) == 11, "P1 新增 cpp 数量登记 = 11")
for header in ("socket_internal.h", "wire_codec_internal.h", "replica_server_internal.h", "raft_node_internal.h"):
    check((REPL_DIR / header).is_file(), f"P1 新增内部头 {header} 存在")

# 分组顺序：用过滤后的非注释 token 序列定位
seq = [t for t in tokens if t.endswith(".cpp") or t.startswith("${BUSTUB_SOCKET_SOURCES}")]
positions = []
for group, members in ORDER:
    idx = [seq.index(member) for member in members if member in seq]
    positions.append((group, idx[0] if idx else -1))
ok = all(positions[i][1] >= 0 and positions[i][1] < positions[i + 1][1] for i in range(len(positions) - 1))
check(ok, "分组顺序 raft → tcp → 平台 → 既有模块：" + " < ".join(f"{g}@{p}" for g, p in positions))

total_new = len(list(REPL_DIR.glob("*.cpp"))) - len(EXCLUDED)
print(f"\nsrc/replication/*.cpp = {len(existing)}；排除 {len(EXCLUDED)}：{sorted(EXCLUDED)}")
print(f"add_library 实际编译 .cpp = {len(listed)}（POSIX 分支含 socket_posix.cpp）；"
      f"P1 新增 .cpp = {len(P1_NEW_CPP)}；P1 新增文件（含 4 个内部头）= {P1_NEW_TOTAL}")
print("RESULT: PASS" if failed == 0 else f"RESULT: FAILED ({failed} 项)")
sys.exit(0 if failed == 0 else 1)
