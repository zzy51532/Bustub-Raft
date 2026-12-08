#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S5 证据汇总（只读）：before/after 行数·bytes·token、token 账、逐函数规模。

输出：
  _meta/evidence/state_before.txt      before 3 文件 + 冻结面 sha256
  _meta/evidence/state_after.txt       after 4 文件（含零 diff 头）sha256
  _meta/evidence/token_accounting.txt  token / 行数守恒明细
  _meta/moved_functions.tsv            10 个定义 before → after 行号映射
"""
from __future__ import annotations

import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S5_20261202"
EVID = ROLL / "_meta/evidence"

sys.path.insert(0, str(ROLL / "_meta"))
import s5_equiv as E  # noqa: E402


def count_defs(text: str) -> int:
    return len(list(E.DEF_RE.finditer(text)))


def main() -> int:
    EVID.mkdir(parents=True, exist_ok=True)
    before = E.read(E.BEFORE_RAFT)
    before_lines = before.splitlines(keepends=True)
    before_tokens = E.toks(before)
    after_raft = E.read(E.AFTER_RAFT)
    election = E.read(E.ELECTION)
    cmake_after = E.read(E.AFTER_CMAKE)
    h_bytes = E.AFTER_H.read_bytes()
    deleted_text = "".join("".join(before_lines[a - 1 : b]) for a, b in E.DELETE_RANGES)
    before_funcs = E.funcs(before)
    election_funcs = E.funcs(election)

    state_before = [
        "== P1-S5 before 基线（P1-S4 after 工作区）==",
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
        "== P1-S5 after ==",
        f"src/replication/raft_node.cpp\t{len(after_raft.splitlines())} 行\t{len(after_raft.encode())} B\t"
        f"{E.sha(after_raft.encode())}\t{count_defs(after_raft)} 个定义",
        f"src/replication/raft_election.cpp（新）\t{len(election.splitlines())} 行\t"
        f"{len(election.encode())} B\t{E.sha(election.encode())}\t{count_defs(election)} 个定义",
        f"src/replication/CMakeLists.txt\t{len(cmake_after.splitlines())} 行\t{len(cmake_after.encode())} B\t"
        f"{E.sha(cmake_after.encode())}",
        f"src/include/replication/raft_node.h\t{len(h_bytes.splitlines())} 行\t{len(h_bytes)} B\t"
        f"{E.sha(h_bytes)}（零 diff）",
    ]

    moved_rows = [
        "function\tbefore_line_start\tbefore_line_end\tlines\ttokens\tbytes\t"
        "after_file\tafter_line_start\tafter_line_end"
    ]
    total_lines = total_tokens = total_bytes = 0
    for name in E.MOVED:
        b = before_funcs[name][0]
        e = election_funcs[name][0]
        body = before[b["start"] : b["end"]]
        n_lines = b["end_line"] - b["line"] + 1
        n_tokens = len(E.toks(body))
        n_bytes = len(body.encode())
        total_lines += n_lines
        total_tokens += n_tokens
        total_bytes += n_bytes
        moved_rows.append(
            f"{name}\t{b['line']}\t{b['end_line']}\t{n_lines}\t{n_tokens}\t{n_bytes}\t"
            f"raft_election.cpp\t{e['line']}\t{e['end_line']}"
        )
    moved_rows.append(f"TOTAL\t-\t-\t{total_lines}\t{total_tokens}\t{total_bytes}\t-\t-\t-")

    accounting = [
        "== P1-S5 逐函数搬移清单（before 行号 → raft_election.cpp 行号）==",
    ]
    accounting += moved_rows
    accounting += [
        "",
        "== token / 行数账 ==",
        f"before raft_node.cpp tokens                              : {len(before_tokens)}",
        f"after  raft_node.cpp tokens                              : {len(E.toks(after_raft))}",
        f"被删 3 段 tokens                                          : {len(E.toks(deleted_text))}",
        f"守恒：{len(E.toks(after_raft))} + {len(E.toks(deleted_text))} = "
        f"{len(E.toks(after_raft)) + len(E.toks(deleted_text))} == {len(before_tokens)} (before)",
        "",
        f"raft_election.cpp tokens                                 : {len(E.toks(election))}",
        f"  = 被搬函数体 tokens {total_tokens} + 脚手架（文件头/include/namespace）"
        f" {len(E.toks(election)) - total_tokens}",
        "",
        f"before raft_node.cpp 行数                                : {len(before.splitlines())}",
        f"after  raft_node.cpp 行数                                : {len(after_raft.splitlines())}",
        f"删除行数                                                  : "
        f"{len(before.splitlines()) - len(after_raft.splitlines())}"
        f"（= 3 段 {E.DELETED_LINE_COUNT} 行，删除率 "
        f"{(len(before.splitlines()) - len(after_raft.splitlines())) / len(before.splitlines()) * 100:.1f}%）",
        f"raft_election.cpp 行数                                    : {len(election.splitlines())}"
        f" = 被搬 470 行 + 脚手架 {len(election.splitlines()) - E.DELETED_LINE_COUNT} 行",
        "",
        f"定义守恒：before {count_defs(before)} == raft_node {count_defs(after_raft)}"
        f" + raft_election {count_defs(election)}",
    ]

    (EVID / "state_before.txt").write_text("\n".join(state_before) + "\n", encoding="utf-8")
    (EVID / "state_after.txt").write_text("\n".join(state_after) + "\n", encoding="utf-8")
    (EVID / "token_accounting.txt").write_text("\n".join(accounting) + "\n", encoding="utf-8")
    (ROLL / "_meta/moved_functions.tsv").write_text("\n".join(moved_rows) + "\n", encoding="utf-8")
    print("\n".join(accounting))
    return 0


if __name__ == "__main__":
    sys.exit(main())
