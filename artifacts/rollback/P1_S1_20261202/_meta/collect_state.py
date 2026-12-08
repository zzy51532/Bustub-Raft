#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S1 证据收集：把行数/字节/token/哈希/构建产物/环境写入 _meta/evidence/state.txt。只读 + 写证据文本。"""

from __future__ import annotations

import datetime
import hashlib
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
META = ROOT / "artifacts/rollback/P1_S1_20261202/_meta"
EVID = META / "evidence"
EVID.mkdir(parents=True, exist_ok=True)

# 复用 s1_equiv.py 的词法/定位逻辑
sys.path.insert(0, str(META))
import importlib.util

spec = importlib.util.spec_from_file_location("s1", META / "s1_equiv.py")
s1 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(s1)

FILES = {
    "src/replication/tcp_transport.cpp": "P1-S1 before（格式化后副本）",
    "src/replication/socket_internal.h": "新增：声明/常量/RAII（tcp_internal）",
    "src/replication/socket_posix.cpp": "新增：POSIX 实现（8 函数）",
    "src/replication/socket_win32.cpp": "新增：winsock2 实现（8 函数）",
    "src/replication/CMakeLists.txt": "改动：WIN32 条件 + BUSTUB_SOCKET_SOURCES",
    "src/include/replication/tcp_transport.h": "冻结公有头（零 diff）",
}


def sha_file(p: pathlib.Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def tok_count(p: pathlib.Path) -> int:
    return len(s1.toks(p.read_text(encoding="utf-8")))


def lines_bytes(p: pathlib.Path) -> tuple[int, int]:
    b = p.read_bytes()
    return len(b.decode("utf-8").splitlines()), len(b)


now = datetime.datetime.now().astimezone().strftime("%Y-%m-%dT%H:%M:%S%z")
out: list[str] = []
out.append(f"== P1-S1 落盘状态 @ {now}")
out.append("")

out.append("== 改动面（5 改/增 + 1 冻结头零 diff）")
before = ROOT / "artifacts/rollback/P1_S1_20261202/files/src/replication/tcp_transport.cpp"
after = ROOT / "src/replication/tcp_transport.cpp"
for rel, desc in FILES.items():
    p = ROOT / rel
    if rel == "src/include/replication/tcp_transport.h":
        bp = ROOT / "artifacts/rollback/P1_S1_20261202/files/src/include/replication/tcp_transport.h"
        ln, sz = lines_bytes(p)
        out.append(f"  [零diff] {rel:<44} {ln:>5}行 {sz:>7}B  sha={sha_file(p)}  (before sha={sha_file(bp)})")
        continue
    if rel == "src/replication/CMakeLists.txt":
        bp = ROOT / "artifacts/rollback/P1_S1_20261202/files/src/replication/CMakeLists.txt"
        ln, sz = lines_bytes(p)
        out.append(f"  [改动]   {rel:<44} {ln:>5}行 {sz:>7}B  (before {len(bp.read_text(encoding='utf-8').splitlines())}行/{len(bp.read_bytes())}B)")
        out.append(f"           before sha={sha_file(bp)}")
        out.append(f"           after  sha={sha_file(p)}")
        continue
    ln, sz = lines_bytes(p)
    out.append(f"  [{desc}]")
    out.append(f"           {rel:<44} {ln:>5}行 {sz:>7}B  tokens={tok_count(p)}")
    out.append(f"           sha={sha_file(p)}")
    if rel == "src/replication/tcp_transport.cpp":
        out.append(f"           before: {len(before.read_text(encoding='utf-8').splitlines())}行 "
                   f"{len(before.read_bytes())}B tokens={tok_count(before)} sha={sha_file(before)}")

# socket 区/新文件 token 账
bl = before.read_text(encoding="utf-8").splitlines(keepends=True)
i0, i1, s0, s1_ = s1.find_blocks(bl)
inc = "".join(bl[i0 : i1 + 1])
sock = "".join(bl[s0 : s1_ + 1])
after_text = after.read_text(encoding="utf-8")
n_before, n_after = tok_count(before), tok_count(after)
using_lines = [ln for ln in after_text.splitlines() if ln.strip().startswith("using tcp_internal::")]
using_tokens = sum(len(s1.toks(ln)) for ln in using_lines)
out.append("")
out.append("== token 账（去注释/空白；见 _meta/s1_equiv.py）")
out.append(f"  tcp_transport.cpp before tokens = {n_before}")
out.append(f"    - 平台 include 块 tokens      = {len(s1.toks(inc))}（第 {i0+1}-{i1+1} 行，两平台分支）")
out.append(f"    - socket helpers 区 tokens    = {len(s1.toks(sock))}（第 {s0+1}-{s1_+1} 行，含两平台实现）")
out.append(f"    + #include \"socket_internal.h\" = {len(s1.toks('#include \"socket_internal.h\"'))}")
out.append(f"    + 17 行显式 using             = {using_tokens}")
out.append(f"  tcp_transport.cpp after  tokens = {n_after}  （{n_before} − {len(s1.toks(inc))} − {len(s1.toks(sock))} + "
           f"{len(s1.toks('#include \"socket_internal.h\"'))} + {using_tokens} = {n_before - len(s1.toks(inc)) - len(s1.toks(sock)) + len(s1.toks('#include \"socket_internal.h\"')) + using_tokens}）")
hdr = ROOT / "src/replication/socket_internal.h"
pos = ROOT / "src/replication/socket_posix.cpp"
win = ROOT / "src/replication/socket_win32.cpp"
out.append(f"  新文件 tokens: socket_internal.h={tok_count(hdr)} / socket_posix.cpp={tok_count(pos)} / "
           f"socket_win32.cpp={tok_count(win)} / 合计={tok_count(hdr)+tok_count(pos)+tok_count(win)}")
out.append(f"  新文件行数: {len(hdr.read_text(encoding='utf-8').splitlines())} + "
           f"{len(pos.read_text(encoding='utf-8').splitlines())} + "
           f"{len(win.read_text(encoding='utf-8').splitlines())} = "
           f"{len(hdr.read_text(encoding='utf-8').splitlines())+len(pos.read_text(encoding='utf-8').splitlines())+len(win.read_text(encoding='utf-8').splitlines())} 行")
out.append(f"  tcp_transport.cpp 行数: {len(bl)} → {len(after_text.splitlines())}（净 −{len(bl)-len(after_text.splitlines())}）")

# 构建产物
out.append("")
out.append("== 构建产物")
for plat, base, targets in [
    ("Linux (WSL, build-linux)", ROOT / "build-linux",
     ["bin/replicationd", "bin/raftctl", "bin/bustub-replica", "test/replication_protocol_test",
      "test/tcp_robustness_test", "test/log_replication_test"]),
    ("Windows (MinGW, build)", ROOT / "build",
     ["bin/replicationd.exe", "bin/raftctl.exe", "bin/bustub-replica.exe", "test/replication_protocol_test.exe",
      "test/tcp_robustness_test.exe", "test/log_replication_test.exe"]),
]:
    out.append(f"  [{plat}]")
    for rel in targets:
        p = base / rel
        if p.is_file():
            st = p.stat()
            when = datetime.datetime.fromtimestamp(st.st_mtime).astimezone().strftime("%Y-%m-%d %H:%M:%S")
            out.append(f"    {rel:<40} {st.st_size:>12}B  mtime={when}  sha256={sha_file(p)[:16]}…")
        else:
            out.append(f"    {rel:<40} MISSING")

# 环境
out.append("")
out.append("== 环境")
for cmd in [
    ["wsl.exe", "-e", "bash", "-lc",
     "cd /mnt/c/Users/Administrator/Desktop/bustub-master && cmake --version | head -1; ninja --version; "
     "g++ --version | head -1; ~/.local/opt/clang-format-19.1.5/bin/clang-format --version"],
]:
    try:
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=60)
        out.append("  WSL: " + r.stdout.strip().replace("\n", " | "))
    except Exception as exc:  # noqa: BLE001
        out.append(f"  WSL env probe failed: {exc}")

# 本次改动的全量文件集（按 mtime > 会话开始时间）
out.append("")
out.append("== 本次会话改动文件（src/scripts/test/tools 下 mtime > 2026-12-02 00:30）")
r = subprocess.run(
    ["wsl.exe", "-e", "bash", "-lc",
     "cd /mnt/c/Users/Administrator/Desktop/bustub-master && find src scripts test tools -newermt '2026-12-02 00:30' -type f | sort"],
    capture_output=True, text=True, timeout=60,
)
out.extend("  " + ln for ln in r.stdout.strip().splitlines())

text = "\n".join(out) + "\n"
(EVID / "state.txt").write_text(text, encoding="utf-8")
print(text)
