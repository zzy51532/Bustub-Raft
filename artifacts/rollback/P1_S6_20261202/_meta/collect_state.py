#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S6 证据汇总（只读）：before/after 行数·bytes·token、token 账、逐函数规模。

输出：
  _meta/evidence/state_before.txt       before 3 文件 + 冻结面 sha256
  _meta/evidence/state_after.txt        after 5 文件（含零 diff 头）sha256
  _meta/evidence/token_accounting.txt   token / 行数守恒明细
  _meta/moved_functions.tsv             6 个定义 before → after 行号映射
"""
from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S6_20261202"
EVID = ROLL / "_meta/evidence"

sys.path.insert(0, str(ROLL / "_meta"))
import s6_equiv as E  # noqa: E402


def count_defs(text: str) -> int:
    return len(list(E.DEF_RE.finditer(text)))


def main() -> int:
    EVID.mkdir(parents=True, exist_ok=True)
    before = E.read(E.BEFORE_RAFT)
    before_lines = before.splitlines(keepends=True)
    before_tokens = E.toks(before)
    after_raft = E.read(E.AFTER_RAFT)
    repl = E.read(E.REPL)
    rd = E.read(E.READ)
    cmake_after = E.read(E.AFTER_CMAKE)
    h_bytes = E.AFTER_H.read_bytes()
    deleted_text = "".join(before_lines[E.DELETE_RANGE[0] - 1:E.DELETE_RANGE[1]])
    before_funcs = E.funcs(before)
    repl_funcs = E.funcs(repl)
    read_funcs = E.funcs(rd)

    state_before = [
        "== P1-S6 before 基线（P1-S5 after 工作区）==",
        f"src/replication/raft_node.cpp\t{len(before.splitlines())} 行\t{len(before.encode())} B\t"
        f"{E.EXPECTED_BEFORE_SHA}\t{count_defs(before)} 个 RaftNode 定义",
        f"src/replication/CMakeLists.txt\t{len(E.read(E.BEFORE_CMAKE).splitlines())} 行\t"
        f"{len(E.BEFORE_CMAKE.read_bytes())} B\t{E.EXPECTED_CMAKE_BEFORE_SHA}",
        f"src/include/replication/raft_node.h\t{len(E.read(E.BEFORE_H).splitlines())} 行\t"
        f"{len(E.BEFORE_H.read_bytes())} B\t{E.EXPECTED_H_SHA}",
        "",
        "== 未改动（全程冻结，after 复核 sha256 相同）==",
    ]
    state_before += [f"{path}\t{sha}" for path, sha in E.FROZEN.items()]

    state_after = [
        "== P1-S6 after ==",
        f"src/replication/raft_node.cpp\t{len(after_raft.splitlines())} 行\t{len(after_raft.encode())} B\t"
        f"{E.sha(after_raft.encode())}\t{count_defs(after_raft)} 个定义",
        f"src/replication/raft_replication.cpp（新）\t{len(repl.splitlines())} 行\t"
        f"{len(repl.encode())} B\t{E.sha(repl.encode())}\t{count_defs(repl)} 个定义",
        f"src/replication/raft_read.cpp（新）\t{len(rd.splitlines())} 行\t"
        f"{len(rd.encode())} B\t{E.sha(rd.encode())}\t{count_defs(rd)} 个定义",
        f"src/replication/CMakeLists.txt\t{len(cmake_after.splitlines())} 行\t{len(cmake_after.encode())} B\t"
        f"{E.sha(cmake_after.encode())}",
        f"src/include/replication/raft_node.h\t{len(h_bytes.splitlines())} 行\t{len(h_bytes)} B\t"
        f"{E.sha(h_bytes)}（零 diff）",
    ]

    moved_rows = [
        "function\ttarget\tbefore_line_start\tbefore_line_end\tlines\ttokens\tbytes\t"
        "after_line_start\tafter_line_end"
    ]
    total_lines = total_tokens = total_bytes = 0
    for name, (target, _, _) in E.MOVED.items():
        b = before_funcs[name][0]
        a = (repl_funcs if target == "raft_replication.cpp" else read_funcs)[name][0]
        body = before[b["start"]:b["end"]]
        n_lines = b["end_line"] - b["line"] + 1
        n_tokens = len(E.toks(body))
        n_bytes = len(body.encode())
        total_lines += n_lines
        total_tokens += n_tokens
        total_bytes += n_bytes
        moved_rows.append(
            f"{name}\t{target}\t{b['line']}\t{b['end_line']}\t{n_lines}\t{n_tokens}\t{n_bytes}\t"
            f"{a['line']}\t{a['end_line']}"
        )
    moved_rows.append(f"TOTAL\t-\t-\t-\t{total_lines}\t{total_tokens}\t{total_bytes}\t-\t-")

    accounting = [
        "== P1-S6 逐函数搬移清单（before 行号 → 新文件行号）==",
    ]
    accounting += moved_rows
    accounting += [
        "",
        "== token / 行数账 ==",
        f"before raft_node.cpp tokens                              : {len(before_tokens)}",
        f"after  raft_node.cpp tokens                              : {len(E.toks(after_raft))}",
        f"被删 1 段（387-1048）tokens                               : {len(E.toks(deleted_text))}",
        f"守恒：{len(E.toks(after_raft))} + {len(E.toks(deleted_text))} = "
        f"{len(E.toks(after_raft)) + len(E.toks(deleted_text))} == {len(before_tokens)} (before)",
        "",
        f"raft_replication.cpp tokens                              : {len(E.toks(repl))}",
        f"raft_read.cpp tokens                                     : {len(E.toks(rd))}",
        f"被搬函数体 tokens 合计（6 个定义）                        : {total_tokens}",
        f"新文件脚手架 tokens（文件头/include/namespace/using）     : "
        f"{len(E.toks(repl)) + len(E.toks(rd)) - total_tokens}",
        "",
        f"before raft_node.cpp 行数                                : {len(before.splitlines())}",
        f"after  raft_node.cpp 行数                                : {len(after_raft.splitlines())}",
        f"删除行数                                                  : "
        f"{len(before.splitlines()) - len(after_raft.splitlines())}"
        f"（= 单段 {E.DELETED_LINE_COUNT} 行，删除率 "
        f"{(len(before.splitlines()) - len(after_raft.splitlines())) / len(before.splitlines()) * 100:.1f}%）",
        f"raft_replication.cpp 行数                                 : {len(repl.splitlines())}"
        f"（≤550 目标：{'PASS' if len(repl.splitlines()) <= 550 else 'FAIL'}）",
        f"raft_read.cpp 行数                                        : {len(rd.splitlines())}",
        "",
        f"定义守恒：before {count_defs(before)} == raft_node {count_defs(after_raft)}"
        f" + raft_replication {count_defs(repl)} + raft_read {count_defs(rd)}",
    ]

    (EVID / "state_before.txt").write_text("\n".join(state_before) + "\n", encoding="utf-8")
    (EVID / "state_after.txt").write_text("\n".join(state_after) + "\n", encoding="utf-8")
    (EVID / "token_accounting.txt").write_text("\n".join(accounting) + "\n", encoding="utf-8")
    (ROLL / "_meta/moved_functions.tsv").write_text("\n".join(moved_rows) + "\n", encoding="utf-8")
    print("\n".join(accounting))
    return 0


if __name__ == "__main__":
    sys.exit(main())
