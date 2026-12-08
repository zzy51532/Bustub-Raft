#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S6 等价性证据脚本（只读）：raft 复制/写路径 + 读路径拆分前后逐字节 / 逐 token / 锁等价。

before = P1-S5 after 工作区（P1-S6 备份副本，1272 行，sha256 91bae30d…）
          artifacts/rollback/P1_S6_20261202/files/src/replication/raft_node.cpp
after  = 拆分后：
          src/replication/raft_node.cpp         （只删 1 段 387-1048，662 行；无插入/无改写）
          src/replication/raft_replication.cpp   （5 个定义逐字搬入；550 行）
          src/replication/raft_read.cpp          （Query 逐字搬入；190 行）
          src/replication/CMakeLists.txt         （+4 行：2 注释 + 2 源）
          src/include/replication/raft_node.h    （零 diff）

证明链（逐条 PASS/FAIL）：
  E1  before 副本 sha256 = 登记基线；raft_node.h 零 diff；CMake before 基线；S1-S5 冻结文件哈希不变；
      raft_replication.cpp / raft_read.cpp 存在；S7 的 raft_snapshot.cpp 不存在；
  E2  raft_node.cpp after == before − 1 段（插回被删段逐字节还原；diff 只有 1 处 delete，0 replace）；
      行数账 1272 − 662 = 610；
  E3  逐函数等价：6/6 定义（签名→右花括号）逐字节 + 逐 token + 逐函数锁 token 相等；
      每个定义恰好 1 处且只在登记的目标文件；
  E4  调用点不变：6 个函数名 + 关键写路径调用（ApplyCommitted / AdvanceCommitLocked / StepDownLocked /
      InvokeTestHook / install_fenced_）token 出现次数 before == after(3 文件)；
      锁 token 全集守恒；raft_node.cpp 锁 token 减少量 == 被删段锁 token 量；
  E5  CMakeLists.txt == before + 恰 4 行（2 注释 + raft_replication.cpp + raft_read.cpp）；
  E6  §3.8 内容边界：复制/写路径 5 个定义在 raft_replication.cpp，读路径 Query 在 raft_read.cpp；
      lease/观测/纯函数（MajorityIndex / AdvanceCommitIndex / Lease* / SetLease*）仍留在 raft_node.cpp；
      崩溃点钩子账 12 = raft_node 3（InstallSnapshot）+ replication 9（AE 5 + Propose 4）；
  E7  token / 行数账：before tokens == after raft_node tokens + 被删段 tokens；
      replication = 被搬 5 函数 + 脚手架；read = Query + 脚手架；
  E8  未做 S7：InstallSnapshot / SnapshotTermAt / InstallBase / FenceInstall 等定义仍在 raft_node.cpp，
      不存在 raft_snapshot.cpp；
  E9  S5 不回退：raft_election.cpp 冻结哈希不变、10 个选举定义仍在 election 文件。
"""
from __future__ import annotations

import difflib
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S6_20261202"
EVID = ROLL / "_meta/evidence"
BEFORE_RAFT = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER_RAFT = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
REPL = ROOT / "src/replication/raft_replication.cpp"
READ = ROOT / "src/replication/raft_read.cpp"

EXPECTED_BEFORE_SHA = "91bae30d81a58eb5bf6dad23b337f6821f66df72e4c5e1586705cdfae7b9ee37"
EXPECTED_CMAKE_BEFORE_SHA = "49d1e5386d6f6b0fb412930afe46e7f423e0e1d2503d2267b9df231628cfe30e"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"

# 冻结面（S1–S5 产物 + 门禁脚本，S6 全程不得改动）
FROZEN = {
    "scripts/linux/verify_dir1.sh": "2ffd42bcd2aca9b03b8b39f45bedaea9ceb60743406c83696a3ac7191ff22421",
    "src/replication/tcp_transport.cpp": "adee630410975d9e1aab9652f8aa55eb831b7d1adab1b036a3474464925e27eb",
    "src/replication/wire_codec.cpp": "be69690bf4ee5460cc1182022491784c92f7b879223b30e606821023284e7041",
    "src/replication/wire_codec_internal.h": "3e0d57c5eed51b695aa45e5b2c136951ee2c82dee77e28b916a8bed68674f584",
    "src/replication/socket_internal.h": "e4cb6bd122e46b2f5524e4c230b74becbf3263872c2a58036e7197a8a64e1fe9",
    "src/replication/socket_posix.cpp": "607289f6cb1041110854c73a7eb5b1cbbb81af748cc40ef3c170b91473b8408e",
    "src/replication/replica_server.cpp": "bf4ad6662e36cd8ed4014682b7bb2decce3282ac8ebb75491fa320855c3683e5",
    "src/replication/replica_server_serve.cpp": "4360c4250d4cc775b8fb42a62e248b7bc9381c9bf3e05ce4483de2f65abb1957",
    "src/replication/replica_server_internal.h": "f22887834007751f045d1a8018c6e9983389a658a06f95bbcef71cb3228e73be",
    "src/replication/raft_recovery.cpp": "cc2a9d2ec5ec66905af389078d2d5ccfb95cefc8b61515450dfdf300c986f9f4",
    "src/replication/raft_apply.cpp": "3310a9144f38e3a6e4de0c81a50d874252ead3dae0cec3c9c7efc59e276bf814",
    "src/replication/raft_election.cpp": "e28736a026e7114173c477e9a547ef865ff3a6c01c2e6ea0c4ffff4c7ea5649a",
    "src/replication/raft_node_internal.h": "44d21521f8c73c4ee2acc616d392f0e5c0120648fd2508f89d70d8be18369233",
}

# 49b §3.8 搬移清单（name, 目标文件, before 行范围, doc/横幅是否随行）
MOVED = {
    "MajorityIndexLocked": ("raft_replication.cpp", 387, 394),
    "AdvanceCommitLocked": ("raft_replication.cpp", 396, 405),
    "AppendEntries": ("raft_replication.cpp", 407, 612),  # 407-410 段横幅 + 412 doc + 定义
    "ReplicateOnce": ("raft_replication.cpp", 614, 893),  # 614-618 段横幅 + ReplicateOnce + Propose
    "Propose": ("raft_replication.cpp", 739, 893),
    "Query": ("raft_read.cpp", 895, 1047),
}
DELETE_RANGE = (387, 1048)
DELETED_LINE_COUNT = DELETE_RANGE[1] - DELETE_RANGE[0] + 1  # 662

LOCK_TOKENS = [
    "scoped_lock", "unique_lock", "lock_guard", "latch_", "apply_latch_",
    "log_append_latch_", "apply_mutex_", "lifecycle_latch",
]

# E4 调用点守恒（before raft_node.cpp 内出现次数 == after raft_node+repl+read）
# 注：不列 InvokeTestHook（定义/using 行计数会因"每个新 TU 各一条 using"而 +1，改由 E6g 用
#     "InvokeTestHook(" 调用形态逐文件计数）
CALL_SITE_TOKENS = [
    "MajorityIndexLocked", "AdvanceCommitLocked", "AppendEntries", "ReplicateOnce", "Propose", "Query",
    "ApplyCommitted", "StepDownLocked", "install_fenced_",
]

# E6 lease / 配置 / 观测 / 纯函数（必须留在 raft_node.cpp）
STAY_IN_NODE = [
    "LeaseConfigSafeLocked", "RevalidateLeaseLocked", "InvalidateLeaseLocked", "LeaseValid",
    "LeaseValidLocked", "SetLeaseReadEnabled", "SetLeaseDurationMs", "SetMaxClockDriftMs",
    "LeaseReads", "LeaseFallbacks", "MajorityIndex", "AdvanceCommitIndex",
]

# E8 S7 范围（本步不得搬走）
STAY_S7 = [
    "InstallSnapshot", "SnapshotTermAt", "SnapshotBaseIndex", "CompactRaftLog",
    "OnHigherTerm", "OnSnapshotSent", "AdoptLeader", "InstallBase", "FenceInstall",
    "InstallFenced", "InstallFenceReason",
]

# E9 S5 已搬走的 10 个选举定义（S6 不得回迁）
S5_ELECTION = [
    "ResetElectionDeadlineLocked", "BecomeFollowerLocked", "StepDownLocked", "BecomeCandidateLocked",
    "Vote", "StartRaft", "RaftStarted", "StopRaft", "RaftLoop", "StartElection",
]

failures: list[str] = []
passes: list[str] = []


def check(cond: bool, msg: str, detail: str = "") -> bool:
    if cond:
        passes.append(msg)
        print(f"PASS  {msg}")
    else:
        failures.append(msg)
        print(f"FAIL  {msg}" + (f"  [{detail}]" if detail else ""))
    return cond


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read(path: pathlib.Path) -> str:
    return path.read_bytes().decode("utf-8")


# ───────────────────────────── token 词法（与 P1-S0…S5 同源） ─────────────────────────────
PUNCTS = {
    ">>=", "<<=", "->*", "...", "::", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", ".*", "##",
}


class Lexer:
    def __init__(self, text: str):
        self.s = text
        self.n = len(text)

    def tokens(self) -> list[str]:
        s, n, out, i = self.s, self.n, [], 0
        while i < n:
            c = s[i]
            if c in " \t\r\n\f\v":
                i += 1
                continue
            if c == "/" and i + 1 < n and s[i + 1] == "/":
                j = s.find("\n", i + 2)
                i = n if j < 0 else j + 1
                continue
            if c == "/" and i + 1 < n and s[i + 1] == "*":
                j = s.find("*/", i + 2)
                i = n if j < 0 else j + 2
                continue
            if c == '"':
                j = i + 1
                while j < n:
                    if s[j] == "\\":
                        j += 2
                        continue
                    if s[j] == '"':
                        j += 1
                        break
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            if c == "'":
                j = i + 1
                while j < n:
                    if s[j] == "\\":
                        j += 2
                        continue
                    if s[j] == "'":
                        j += 1
                        break
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            if c.isalpha() or c == "_":
                j = i + 1
                while j < n and (s[j].isalnum() or s[j] == "_"):
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            if c.isdigit():
                j = i + 1
                while j < n and (s[j].isalnum() or s[j] in "._'"):
                    j += 1
                out.append(s[i:j])
                i = j
                continue
            matched = None
            for width in (3, 2):
                if i + width <= n and s[i : i + width] in PUNCTS:
                    matched = s[i : i + width]
                    break
            if matched is not None:
                out.append(matched)
                i += len(matched)
            else:
                out.append(c)
                i += 1
        return out


def toks(text: str) -> list[str]:
    return Lexer(text).tokens()


def brace_block(text: str, open_idx: int) -> tuple[int, int]:
    depth, i, n = 0, open_idx, len(text)
    while i < n:
        c = text[i]
        if c in "\"'":
            q, i = c, i + 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == q:
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] in "/*":
            if text[i + 1] == "/":
                j = text.find("\n", i + 2)
                i = n if j < 0 else j + 1
            else:
                j = text.find("*/", i + 2)
                i = n if j < 0 else j + 2
            continue
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return open_idx, i
        i += 1
    raise AssertionError("大括号未闭合")


DEF_RE = re.compile(r"(?m)^(?:(?:auto|void) )?RaftNode::(~?\w+)\(")


def line_of(text: str, index: int) -> int:
    return text.count("\n", 0, index) + 1


def funcs(text: str) -> dict[str, list[dict]]:
    out: dict[str, list[dict]] = {}
    for m in DEF_RE.finditer(text):
        open_idx = text.find("{", m.start())
        if open_idx < 0:
            raise AssertionError(f"定义无函数体：{text[m.start():m.start() + 80]!r}")
        _, close = brace_block(text, open_idx)
        out.setdefault(m.group(1), []).append(
            {
                "name": m.group(1),
                "start": m.start(),
                "end": close + 1,
                "line": line_of(text, m.start()),
                "end_line": line_of(text, close),
            }
        )
    return out


def lock_tokens(text: str) -> dict[str, int]:
    counts: dict[str, int] = {}
    for t in toks(text):
        if t in LOCK_TOKENS:
            counts[t] = counts.get(t, 0) + 1
    return counts


def merge_counts(parts: list[dict[str, int]]) -> dict[str, int]:
    out: dict[str, int] = {}
    for p in parts:
        for k, v in p.items():
            out[k] = out.get(k, 0) + v
    return out


def fmt_counts(c: dict[str, int]) -> str:
    return ", ".join(f"{k}={c[k]}" for k in LOCK_TOKENS if c.get(k)) or "0"


def main() -> int:
    EVID.mkdir(parents=True, exist_ok=True)
    print("== P1-S6 等价性校验（raft 复制/写路径 + 读路径拆分） ==")
    before_text = read(BEFORE_RAFT)
    before_raw = BEFORE_RAFT.read_bytes()
    before_lines = before_text.splitlines(keepends=True)
    after_raft = read(AFTER_RAFT)
    repl = read(REPL)
    rd = read(READ)
    before_cmake = read(BEFORE_CMAKE)
    after_cmake = read(AFTER_CMAKE)
    before_h = BEFORE_H.read_bytes()
    after_h = AFTER_H.read_bytes()

    # ── E1 基线 / 冻结面 ────────────────────────────────────────────
    check(sha(before_raw) == EXPECTED_BEFORE_SHA, "E1a before 副本 == P1-S5 after 基线（raft_node.cpp sha256）")
    check(sha(BEFORE_CMAKE.read_bytes()) == EXPECTED_CMAKE_BEFORE_SHA, "E1b before CMakeLists.txt == 登记基线")
    check(sha(before_h) == EXPECTED_H_SHA == sha(after_h), "E1c raft_node.h 零 diff（sha256 与 S4/S5 冻结基线相同）")
    check(REPL.is_file() and READ.is_file(), "E1d raft_replication.cpp / raft_read.cpp 存在（S6 新增）")
    for path, expect in FROZEN.items():
        got = sha((ROOT / path).read_bytes())
        check(got == expect, f"E1e 冻结文件未改：{path}", got)
    check(not (ROOT / "src/replication/raft_snapshot.cpp").exists(), "E1f 未做 S7（无 raft_snapshot.cpp）")

    # ── E2 raft_node.cpp：单段纯删除 ──────────────────────────────
    after_lines = after_raft.splitlines(keepends=True)
    a, b = DELETE_RANGE
    deleted_text = "".join(before_lines[a - 1:b])
    rebuilt = "".join(after_lines[: a - 1]) + deleted_text + "".join(after_lines[a - 1:])
    check(rebuilt == before_text, "E2a after == before − 1 段（插回被删段 387-1048 后逐字节还原；0 行改写）")
    check(len(before_lines) - len(after_lines) == DELETED_LINE_COUNT,
          f"E2b 行数账：{len(before_lines)} − {len(after_lines)} = {DELETED_LINE_COUNT}")
    check(len(after_lines) == 610 and len(before_lines) == 1272, "E2c 行数 1272 → 610（−662）")
    sm = difflib.SequenceMatcher(a=before_lines, b=after_lines, autojunk=False)
    opcodes = [op for op in sm.get_opcodes() if op[0] != "equal"]
    check(all(op[0] == "delete" for op in opcodes) and len(opcodes) == 1,
          f"E2d diff 只有 1 处 delete（0 处 replace/insert；实际 {[op[0] for op in opcodes]}）")
    check(sum(op[2] - op[1] for op in opcodes) == DELETED_LINE_COUNT,
          f"E2e 删除行合计 = {DELETED_LINE_COUNT}")

    # ── E3 逐函数等价（逐字节 + 逐 token + 锁 token）─────────────
    before_funcs = funcs(before_text)
    after_funcs = funcs(after_raft)
    repl_funcs = funcs(repl)
    read_funcs = funcs(rd)
    file_funcs = {"raft_replication.cpp": repl_funcs, "raft_read.cpp": read_funcs}
    rows: list[str] = [
        "function\ttarget\tbefore_lines\tbefore_tokens\tafter_lines\tafter_tokens\t"
        "bytes_equal\ttokens_equal\tlock_tokens_equal\tlock_tokens"
    ]
    all_ok = True
    for name, (target, _, _) in MOVED.items():
        bdef = before_funcs[name][0]
        defs_in_target = file_funcs[target].get(name, [])
        check(len(defs_in_target) == 1 and name not in after_funcs,
              f"E3[{name}] 定义恰好 1 处且只在 {target}")
        if not defs_in_target:
            all_ok = False
            continue
        adef = defs_in_target[0]
        target_text = repl if target == "raft_replication.cpp" else rd
        b_body = before_text[bdef["start"]:bdef["end"]]
        a_body = target_text[adef["start"]:adef["end"]]
        bytes_eq = b_body == a_body
        tokens_eq = toks(b_body) == toks(a_body)
        bl = lock_tokens(b_body)
        al = lock_tokens(a_body)
        locks_eq = bl == al
        all_ok = all_ok and bytes_eq and tokens_eq and locks_eq
        check(bytes_eq and tokens_eq and locks_eq,
              f"E3[{name}] 函数体逐字节 + 逐 token + 锁 token 相等"
              f"（{bdef['end_line'] - bdef['line'] + 1} 行 / {len(toks(b_body))} tokens）",
              f"bytes={bytes_eq} tokens={tokens_eq} locks={locks_eq}")
        rows.append(
            f"{name}\t{target}\t{bdef['line']}-{bdef['end_line']}\t{len(toks(b_body))}\t"
            f"{adef['line']}-{adef['end_line']}\t{len(toks(a_body))}\t{bytes_eq}\t{tokens_eq}\t{locks_eq}\t"
            f"{fmt_counts(bl)}"
        )
    check(all_ok, "E3z 6/6 定义全部等价")
    (EVID / "function_equivalence.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")

    # ── E4 调用点不变 / 锁 token 守恒 ─────────────────────────────
    before_all = toks(before_text)
    after_combined = toks(after_raft) + toks(repl) + toks(rd)
    for name in CALL_SITE_TOKENS:
        n_before = before_all.count(name)
        n_after = after_combined.count(name)
        check(n_before == n_after, f"E4[{name}] 全仓 token 出现次数守恒（before {n_before} == after {n_after}）")
    before_locks = lock_tokens(before_text)
    after_locks = merge_counts([lock_tokens(after_raft), lock_tokens(repl), lock_tokens(rd)])
    check(before_locks == after_locks,
          f"E4z 锁 token 全集守恒（before {fmt_counts(before_locks)} == after {fmt_counts(after_locks)}）")
    moved_lock = lock_tokens(deleted_text)
    after_raft_lock = lock_tokens(after_raft)
    expected_raft_lock = {k: v - moved_lock.get(k, 0) for k, v in before_locks.items()
                          if v - moved_lock.get(k, 0) > 0}
    check(after_raft_lock == expected_raft_lock,
          f"E4y raft_node.cpp 锁 token 减少量 == 被删段锁 token 量（剩余 {fmt_counts(after_raft_lock)}）")

    # ── E5 CMake：恰 +4 行 ─────────────────────────────────────────
    before_cmake_lines = before_cmake.splitlines(keepends=True)
    after_cmake_lines = after_cmake.splitlines(keepends=True)
    cmake_added = [ln for ln in after_cmake_lines if ln not in before_cmake_lines]
    check(len(after_cmake_lines) - len(before_cmake_lines) == 4, "E5a CMakeLists.txt 行数 +4（120 − 116）")
    check(len(cmake_added) == 4 and cmake_added[0].lstrip().startswith("# P1-S6"),
          "E5b CMake 新增行 = 2 注释 + raft_replication.cpp + raft_read.cpp")
    check("  raft_replication.cpp\n" in after_cmake and "  raft_read.cpp\n" in after_cmake,
          "E5c bustub_replication 源列表含 raft_replication.cpp / raft_read.cpp")
    check(after_cmake.replace("".join(cmake_added), "") == before_cmake,
          "E5d CMake 只插入 4 行（删除新增行后逐字节还原 before）")

    # ── E6 §3.8 内容边界 ──────────────────────────────────────────
    for name in ["MajorityIndexLocked", "AdvanceCommitLocked", "AppendEntries", "ReplicateOnce", "Propose"]:
        check(name in repl_funcs, f"E6a[{name}] 在 raft_replication.cpp")
    check("Query" in read_funcs and "Query" not in repl_funcs, "E6b Query 在 raft_read.cpp（读路径单独成文件）")
    for name in STAY_IN_NODE:
        check(name in after_funcs and name not in repl_funcs and name not in read_funcs,
              f"E6c[{name}] lease/观测/纯函数仍留在 raft_node.cpp")
    read_index_markers = ['"read-index"', '"lease-read"', "readindex_fallbacks_total_", "lease_reads_total_"]
    for marker in read_index_markers:
        n_before = before_text.count(marker)
        n_after_rd = rd.count(marker)
        n_after_node = after_raft.count(marker)
        check(n_before == n_after_rd + n_after_node,
              f"E6e 读路径标记 {marker} 守恒（before {n_before} == read {n_after_rd} + node {n_after_node}）")
    hooks = ["follower_before_wal_write", "follower_after_rewind", "follower_after_wal_fsync",
             "after_apply_before_reply", "after_apply_before_ack", "before_wal_append",
             "after_wal_append", "on_install_stage"]
    for hook in hooks:
        n_before = before_text.count(hook)
        n_after = after_raft.count(hook) + repl.count(hook) + rd.count(hook)
        check(n_before == n_after, f"E6f 崩溃点钩子 {hook} 调用点守恒（before {n_before} == after {n_after}）")
    check(repl.count("InvokeTestHook(") == 9 and after_raft.count("InvokeTestHook(") == 3
          and before_text.count("InvokeTestHook(") == 12,
          "E6g InvokeTestHook 调用点账 12 = node 3（InstallSnapshot）+ replication 9（AE 5 + Propose 4）")

    # ── E7 token / 行数账 ─────────────────────────────────────────
    before_tokens = len(before_all)
    after_raft_tokens = len(toks(after_raft))
    deleted_tokens = len(toks(deleted_text))
    check(before_tokens == after_raft_tokens + deleted_tokens,
          f"E7a token 账：before {before_tokens} == raft_node {after_raft_tokens} + 被删段 {deleted_tokens}")
    moved_repl = sum(len(toks(after_text)) for n in MOVED if MOVED[n][0] == "raft_replication.cpp"
                     for after_text in
                     [repl[repl_funcs[n][0]["start"]:repl_funcs[n][0]["end"]]])
    moved_read = len(toks(rd[read_funcs["Query"][0]["start"]:read_funcs["Query"][0]["end"]]))
    check(moved_repl == sum(len(toks(before_text[before_funcs[n][0]["start"]:before_funcs[n][0]["end"]]))
                            for n in MOVED if MOVED[n][0] == "raft_replication.cpp"),
          f"E7b 被搬 replication 函数 token 守恒（{moved_repl}）")
    check(moved_read == len(toks(before_text[before_funcs["Query"][0]["start"]:before_funcs["Query"][0]["end"]])),
          f"E7c 被搬 Query token 守恒（{moved_read}）")
    check(len(toks(repl)) == moved_repl + (len(toks(repl)) - moved_repl) and len(toks(repl)) > moved_repl,
          f"E7d replication tokens {len(toks(repl))} = 被搬 {moved_repl} + 脚手架 {len(toks(repl)) - moved_repl}")
    check(len(toks(rd)) == moved_read + (len(toks(rd)) - moved_read) and len(toks(rd)) > moved_read,
          f"E7e read tokens {len(toks(rd))} = 被搬 {moved_read} + 脚手架 {len(toks(rd)) - moved_read}")
    check(len(after_lines) == len(before_lines) - DELETED_LINE_COUNT,
          f"E7f 行数账：{len(before_lines)} = {len(after_lines)} + {DELETED_LINE_COUNT}")
    check(len(repl.splitlines()) <= 550 and len(rd.splitlines()) <= 550,
          f"E7g S6 新增 raft 文件 ≤550 行（repl {len(repl.splitlines())} / read {len(rd.splitlines())}）；"
          f"raft_node.cpp {len(after_lines)} 行（S7 搬走快照 11 定义后到最终 ≤550，本步不越界）")

    # ── E8 未做 S7：快照定义仍在 raft_node.cpp ────────────────────
    for name in STAY_S7:
        check(name in after_funcs and name not in repl_funcs and name not in read_funcs,
              f"E8[{name}] 定义仍在 raft_node.cpp（S7 范围未动）")

    # ── E9 S5 不回退：选举定义仍在 election 文件 ─────────────────
    election = read(ROOT / "src/replication/raft_election.cpp")
    election_funcs = funcs(election)
    for name in S5_ELECTION:
        check(name in election_funcs and name not in after_funcs,
              f"E9[{name}] 定义仍在 raft_election.cpp（S5 不回退）")

    (EVID / "s6_equiv.log").write_text(
        "\n".join([f"PASS  {p}" for p in passes] + [f"FAIL  {f}" for f in failures])
        + f"\n\nchecks: PASS={len(passes)} FAIL={len(failures)}\n",
        encoding="utf-8",
    )
    print(f"\n== s6_equiv: {'PASS' if not failures else 'FAIL'}（PASS={len(passes)} FAIL={len(failures)}）==")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
