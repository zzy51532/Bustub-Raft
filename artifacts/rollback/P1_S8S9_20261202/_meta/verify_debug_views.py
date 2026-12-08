#!/usr/bin/env python3
"""P1-S9：核对 scripts/run_project_step_by_step.py 的 DEBUG_VIEWS 锚点。

检查：
  1. 脚本语法可编译（py_compile）；
  2. DEBUG_VIEWS 每条形如 (标签, 相对路径, token)，文件存在；
  3. token 在文件里能找到（对应 find_line 的 `token in line` 语义）；
  4. 统计「指向旧大文件」的锚点数（应为 0）：tcp_transport.cpp 上的服务端/raft 锚点、
     raft_node.cpp 上的写路径锚点。
只读，不改文件。退出码 0 = PASS。
"""
from __future__ import annotations

import ast
import py_compile
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
SCRIPT = ROOT / "scripts" / "run_project_step_by_step.py"

failed = 0


def check(cond: bool, message: str) -> None:
    global failed
    print(("PASS  " if cond else "FAIL  ") + message)
    if not cond:
        failed += 1


check(SCRIPT.is_file(), f"脚本存在：{SCRIPT.relative_to(ROOT)}")
try:
    py_compile.compile(str(SCRIPT), cfile=str(Path(tempfile.gettempdir()) / "rpsbs.pyc"), doraise=True)
    check(True, "py_compile 语法通过")
except py_compile.PyCompileError as exc:  # pragma: no cover
    check(False, f"py_compile 失败：{exc}")
    sys.exit(1)

tree = ast.parse(SCRIPT.read_text(encoding="utf-8"))
views: dict[str, list[tuple[str, str, str]]] = {}
for node in tree.body:
    if isinstance(node, ast.Assign) and any(getattr(t, "id", None) == "DEBUG_VIEWS" for t in node.targets):
        views = ast.literal_eval(node.value)

check(len(views) == 8, f"DEBUG_VIEWS 视图数 = {len(views)}（期望 8）")
total = 0
bad: list[str] = []
old_tcp_raft: list[str] = []
for view, hops in views.items():
    for label, relative, token in hops:
        total += 1
        path = ROOT / relative
        if not path.is_file():
            bad.append(f"{view}/{label}: 文件不存在 {relative}")
            continue
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        hit = next((n for n, line in enumerate(lines, 1) if token in line), None)
        if hit is None:
            bad.append(f"{view}/{label}: token 未找到 {relative} :: {token}")
        if relative == "src/replication/tcp_transport.cpp" and any(
            key in token for key in ("ReplicaServer::", "ApplyCommitted", "ReplicateOnce", "AdvanceCommitLocked")
        ):
            old_tcp_raft.append(f"{view}/{label}")
        if relative == "src/replication/raft_node.cpp" and any(
            key in token for key in ("RaftNode::Propose", "RaftNode::AppendEntries", "RaftNode::ApplyCommitted",
                                     "RaftNode::RecoverFromWal", "RaftNode::RaftLoop", "RaftNode::StartElection")
        ):
            old_tcp_raft.append(f"{view}/{label}")
for item in bad:
    print(f"FAIL  {item}")
failed += len(bad)
check(not bad, f"全部 {total} 条锚点的文件与 token 都能定位")
check(not old_tcp_raft, "没有残留指向旧大文件的错位锚点（服务端/raft 写路径已改指新文件）")
check(total == 38, f"锚点总数 = {total}（拆分前 38 条，一条不增不减）")
print("\nRESULT: PASS" if failed == 0 else f"\nRESULT: FAILED ({failed} 项)")
sys.exit(0 if failed == 0 else 1)
