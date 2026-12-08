#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S7 等价性证据脚本（只读）：raft 快照拆分前后逐字节 / 逐 token / 锁等价。

before = P1-S6 after 工作区（P1-S7 备份副本，610 行，sha256 350ba246…）
          artifacts/rollback/P1_S7_20261202/files/src/replication/raft_node.cpp
after  = 拆分后：
          src/replication/raft_node.cpp         （只删 3 段 308-386 / 399-414 / 420-509，共 185 行；无插入/无改写）
          src/replication/raft_snapshot.cpp     （11 个定义逐字搬入；227 行）
          src/replication/CMakeLists.txt        （+3 行：2 注释 + raft_snapshot.cpp）
          src/include/replication/raft_node.h   （零 diff）
          src/replication/raft_node_internal.h  （零 diff；S7 无需新增共享声明）

证明链（逐条 PASS/FAIL）：
  E1  before 副本 / CMake / raft_node.h sha256 = 登记基线；S1–S6 冻结产物哈希不变；
      raft_snapshot.cpp 存在；
  E2  raft_node.cpp after == before − 3 段（插回被删段逐字节还原；diff 只有 3 处 delete，0 replace/insert）；
      行数账 610 − 185 = 425；
  E3  逐函数等价：11/11 定义（签名→右花括号）逐字节 + 逐 token + 逐函数锁 token 相等；
      每个定义恰好 1 处且只在 raft_snapshot.cpp；
  E4  调用点不变：11 个函数名 + 关键锁内调用（StepDownLocked / BecomeFollowerLocked /
      PersistHardStateLocked / ApplyCommitted 等）token 出现次数 before == after(node+snapshot)；
      锁 token 全集守恒；raft_node.cpp 锁 token 减少量 == 被删段锁 token 量；
  E5  CMakeLists.txt == before + 恰 3 行（2 注释 + raft_snapshot.cpp）；
  E6  §3.9 内容边界：11 个快照定义在 raft_snapshot.cpp；S5e 访问器 / 观测 / 配置 / 纯函数
      （Latch / ApplyMutex / ClusterSize / PersistErrors / MetricRefs / 纯函数 …）仍在 raft_node.cpp；
      崩溃点钩子账：on_install_stage 3 处随 InstallSnapshot 搬入 snapshot；全树 InvokeTestHook 调用点守恒；
  E7  token / 行数账：before tokens == after raft_node tokens + 被删段 tokens；
      snapshot = 被搬 11 函数 tokens + 脚手架；行数 610 = 425 + 185；snapshot 227 行；
  E8  S6 不回退：raft_replication.cpp / raft_read.cpp 冻结哈希不变；6 个 S6 定义仍在各自文件；
  E9  S5 不回退：raft_election.cpp 冻结哈希不变；10 个选举定义仍在 election 文件；
  E10 定义守恒：before 70 == raft_node 59 + raft_snapshot 11。
"""
from __future__ import annotations

import difflib
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S7_20261202"
EVID = ROLL / "_meta/evidence"
BEFORE_RAFT = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER_RAFT = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
SNAP = ROOT / "src/replication/raft_snapshot.cpp"

EXPECTED_BEFORE_SHA = "350ba24694eda833d8af42b6305f4d8c7cddb86cbbcf928478d18e37f185a834"
EXPECTED_CMAKE_BEFORE_SHA = "ebc67e510dd7dca80bc71b97e98c4557ce736165b7d1d3d25a0fa61e2142414d"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"

# 冻结面（S1–S6 产物 + 门禁脚本，S7 全程不得改动）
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
    "src/replication/raft_replication.cpp": "5a5a8aca9dff81469b8310527e7519959f31fb7b5af3a3e97785185372e41b3b",
    "src/replication/raft_read.cpp": "5c853143daa7c972611409bfd07927eef814ea4738e3923c7dce4e3545c528e3",
}

# 49b §3.9 搬移清单（name, before 行范围）
MOVED = {
    "InstallSnapshot": (308, 385),
    "SnapshotTermAt": (399, 403),
    "SnapshotBaseIndex": (405, 408),
    "CompactRaftLog": (410, 413),
    "OnHigherTerm": (420, 429),
    "OnSnapshotSent": (431, 438),
    "AdoptLeader": (440, 456),
    "InstallBase": (458, 486),
    "FenceInstall": (488, 501),
    "InstallFenced": (503, 503),
    "InstallFenceReason": (505, 508),
}
DELETE_RANGES = [(308, 386), (399, 414), (420, 509)]
DELETED_LINE_COUNT = sum(b - a + 1 for a, b in DELETE_RANGES)  # 185

LOCK_TOKENS = [
    "scoped_lock", "unique_lock", "lock_guard", "latch_", "apply_latch_",
    "log_append_latch_", "apply_mutex_", "lifecycle_latch",
]

# E4 调用点守恒（before raft_node.cpp 内出现次数 == after raft_node + raft_snapshot）
CALL_SITE_TOKENS = [
    "InstallSnapshot", "SnapshotTermAt", "SnapshotBaseIndex", "CompactRaftLog", "OnHigherTerm",
    "OnSnapshotSent", "AdoptLeader", "InstallBase", "FenceInstall", "InstallFenced",
    "InstallFenceReason", "StepDownLocked", "BecomeFollowerLocked", "PersistHardStateLocked",
    "ApplyCommitted", "MonotonicNow", "install_fenced_", "install_fence_reason_", "persist_errors_",
]

# E6 S5e 访问器 / 观测 / 配置 / 纯函数（必须留在 raft_node.cpp）
STAY_IN_NODE = [
    "Latch", "ApplyLatch", "ApplyMutex", "ClusterSize", "PersistErrors", "ApplyErrors", "WalBaseIndex",
    "LeaseReads", "LeaseFallbacks", "MetricRefs", "ClusterPorts", "FollowerLagEntries", "Transport",
    "SetTransportLocked", "LeaseConfigSafeLocked", "RevalidateLeaseLocked", "InvalidateLeaseLocked",
    "LeaseValidLocked", "MajorityIndex", "AdvanceCommitIndex", "ResetElectionDeadline",
]

# E8 S6 已搬走的 6 个定义（S7 不得回迁）
S6_DEFS = {
    "raft_replication.cpp": ["MajorityIndexLocked", "AdvanceCommitLocked", "AppendEntries", "ReplicateOnce", "Propose"],
    "raft_read.cpp": ["Query"],
}

# E9 S5 已搬走的 10 个选举定义（S7 不得回迁）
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


# ───────────────────────────── token 词法（与 P1-S0…S6 同源） ─────────────────────────────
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


def count_defs(text: str) -> int:
    return len(list(DEF_RE.finditer(text)))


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
    print("== P1-S7 等价性校验（raft 快照拆分） ==")
    before_text = read(BEFORE_RAFT)
    before_raw = BEFORE_RAFT.read_bytes()
    before_lines = before_text.splitlines(keepends=True)
    after_raft = read(AFTER_RAFT)
    snap = read(SNAP)
    before_cmake = read(BEFORE_CMAKE)
    after_cmake = read(AFTER_CMAKE)
    before_h = BEFORE_H.read_bytes()
    after_h = AFTER_H.read_bytes()

    # ── E1 基线 / 冻结面 ────────────────────────────────────────────
    check(sha(before_raw) == EXPECTED_BEFORE_SHA, "E1a before 副本 == P1-S6 after 基线（raft_node.cpp sha256）")
    check(sha(BEFORE_CMAKE.read_bytes()) == EXPECTED_CMAKE_BEFORE_SHA, "E1b before CMakeLists.txt == P1-S6 after 基线")
    check(sha(before_h) == EXPECTED_H_SHA == sha(after_h), "E1c raft_node.h 零 diff（sha256 与冻结基线相同）")
    check(SNAP.is_file(), "E1d raft_snapshot.cpp 存在（S7 新增）")
    for path, expect in FROZEN.items():
        got = sha((ROOT / path).read_bytes())
        check(got == expect, f"E1e 冻结文件未改：{path}", got)

    # ── E2 raft_node.cpp：3 段纯删除 ──────────────────────────────
    after_lines = after_raft.splitlines(keepends=True)
    deleted_texts: list[str] = []
    for a, b in DELETE_RANGES:
        deleted_texts.append("".join(before_lines[a - 1:b]))
    deleted_text = "".join(deleted_texts)
    check(len(deleted_texts) == 3 and sum(len(t.splitlines()) for t in deleted_texts) == DELETED_LINE_COUNT,
          f"E2a 3 个删除段行数合计 = {DELETED_LINE_COUNT}")
    check(sum(1 for t in deleted_texts if t.endswith("\n")) == 3, "E2b 3 个删除段均以换行结束（按行边界删除）")

    # 插回（按原位）逐字节还原（ai 单独跟踪 after 行下标，不能与 before 行号混用）
    cursor, ai, rebuilt = 0, 0, []
    for (a, b), seg in zip(DELETE_RANGES, deleted_texts):
        take = (a - 1) - cursor  # 该删除段之前保留的行数
        rebuilt.append("".join(after_lines[ai:ai + take]))
        ai += take
        rebuilt.append(seg)
        cursor = b
    rebuilt.append("".join(after_lines[ai:]))
    check("".join(rebuilt) == before_text, "E2c after + 3 个被删段按原位插回 == before（逐字节还原；0 行改写）")
    check(len(before_lines) - len(after_lines) == DELETED_LINE_COUNT,
          f"E2d 行数账：{len(before_lines)} − {len(after_lines)} = {DELETED_LINE_COUNT}")
    check(len(after_lines) == 425 and len(before_lines) == 610, "E2e 行数 610 → 425（−185）")
    expected_after = "".join(before_lines[:307] + before_lines[386:398]
                             + before_lines[414:419] + before_lines[509:])
    check(after_raft == expected_after, "E2f after == before − {308-386, 399-414, 420-509}（3 段直接删除）")
    sm = difflib.SequenceMatcher(a=before_lines, b=after_lines, autojunk=False)
    opcodes = [op for op in sm.get_opcodes() if op[0] != "equal"]
    check(all(op[0] == "delete" for op in opcodes) and len(opcodes) == 3,
          f"E2g diff 只有 3 处 delete（0 处 replace/insert；实际 {[op[0] for op in opcodes]}）")
    check(sum(op[2] - op[1] for op in opcodes) == DELETED_LINE_COUNT,
          f"E2h 删除行合计 = {DELETED_LINE_COUNT}")

    # ── E3 逐函数等价（逐字节 + 逐 token + 锁 token）─────────────
    before_funcs = funcs(before_text)
    after_funcs = funcs(after_raft)
    snap_funcs = funcs(snap)
    rows: list[str] = [
        "function\ttarget\tbefore_lines\tbefore_tokens\tafter_lines\tafter_tokens\t"
        "bytes_equal\ttokens_equal\tlock_tokens_equal\tlock_tokens"
    ]
    all_ok = True
    for name, (s, e) in MOVED.items():
        bdef = before_funcs[name][0]
        check(bdef["line"] == s and bdef["end_line"] == e,
              f"E3[{name}] before 行号 = 登记值 {s}-{e}（实际 {bdef['line']}-{bdef['end_line']}）")
        defs_in_snap = snap_funcs.get(name, [])
        check(len(defs_in_snap) == 1 and name not in after_funcs,
              f"E3[{name}] 定义恰好 1 处且只在 raft_snapshot.cpp")
        if not defs_in_snap:
            all_ok = False
            continue
        adef = defs_in_snap[0]
        b_body = before_text[bdef["start"]:bdef["end"]]
        a_body = snap[adef["start"]:adef["end"]]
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
            f"{name}\traft_snapshot.cpp\t{bdef['line']}-{bdef['end_line']}\t{len(toks(b_body))}\t"
            f"{adef['line']}-{adef['end_line']}\t{len(toks(a_body))}\t{bytes_eq}\t{tokens_eq}\t{locks_eq}\t"
            f"{fmt_counts(bl)}"
        )
    check(all_ok, "E3z 11/11 定义全部等价")
    (EVID / "function_equivalence.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")

    # ── E4 调用点不变 / 锁 token 守恒 ─────────────────────────────
    before_all = toks(before_text)
    after_combined = toks(after_raft) + toks(snap)
    for name in CALL_SITE_TOKENS:
        n_before = before_all.count(name)
        n_after = after_combined.count(name)
        check(n_before == n_after, f"E4[{name}] token 出现次数守恒（before {n_before} == after {n_after}）")
    before_locks = lock_tokens(before_text)
    after_locks = merge_counts([lock_tokens(after_raft), lock_tokens(snap)])
    check(before_locks == after_locks,
          f"E4z 锁 token 全集守恒（before {fmt_counts(before_locks)} == after {fmt_counts(after_locks)}）")
    moved_lock = lock_tokens(deleted_text)
    after_raft_lock = lock_tokens(after_raft)
    expected_raft_lock = {k: v - moved_lock.get(k, 0) for k, v in before_locks.items()
                          if v - moved_lock.get(k, 0) > 0}
    check(after_raft_lock == expected_raft_lock,
          f"E4y raft_node.cpp 锁 token 减少量 == 被删段锁 token 量（剩余 {fmt_counts(after_raft_lock)}）")
    check(moved_lock == lock_tokens(snap) or
          all(moved_lock.get(k, 0) <= lock_tokens(snap).get(k, 0) for k in LOCK_TOKENS),
          f"E4x 快照文件锁 token ⊇ 被搬函数锁 token（{fmt_counts(lock_tokens(snap))}）")

    # ── E5 CMake：恰 +3 行 ─────────────────────────────────────────
    before_cmake_lines = before_cmake.splitlines(keepends=True)
    after_cmake_lines = after_cmake.splitlines(keepends=True)
    cmake_added = [ln for ln in after_cmake_lines if ln not in before_cmake_lines]
    check(len(after_cmake_lines) - len(before_cmake_lines) == 3, "E5a CMakeLists.txt 行数 +3（123 − 120）")
    check(len(cmake_added) == 3 and cmake_added[0].lstrip().startswith("# P1-S7"),
          "E5b CMake 新增行 = 2 注释 + raft_snapshot.cpp")
    check("  raft_snapshot.cpp\n" in after_cmake, "E5c bustub_replication 源列表含 raft_snapshot.cpp")
    check(after_cmake.replace("".join(cmake_added), "") == before_cmake,
          "E5d CMake 只插入 3 行（删除新增行后逐字节还原 before）")

    # ── E6 §3.9 内容边界 ──────────────────────────────────────────
    for name in MOVED:
        check(name in snap_funcs and name not in after_funcs, f"E6a[{name}] 在 raft_snapshot.cpp、不在 raft_node.cpp")
    for name in STAY_IN_NODE:
        check(name in after_funcs and name not in snap_funcs,
              f"E6c[{name}] S5e 访问器 / 观测 / 配置 / 纯函数仍留在 raft_node.cpp")
    check(snap.count('on_install_stage') == 3 and before_text.count('on_install_stage') == 3,
          "E6f 崩溃点钩子 on_install_stage 调用点守恒（before 3 == snapshot 3，doc34 I-7 三阶段）")
    check(snap.count("InvokeTestHook(") == 3 and after_raft.count("InvokeTestHook(") == 0,
          "E6g InvokeTestHook 调用点账：raft_node.cpp 3 → raft_snapshot.cpp 3")
    repl = read(ROOT / "src/replication/raft_replication.cpp")
    apply_cpp = read(ROOT / "src/replication/raft_apply.cpp")
    check(snap.count("InvokeTestHook(") + repl.count("InvokeTestHook(") + apply_cpp.count("InvokeTestHook(") == 14,
          "E6h 全树 InvokeTestHook 调用点 14 = snapshot 3 + replication 9 + apply 2（不丢不重）")

    # ── E7 token / 行数账 ─────────────────────────────────────────
    before_tokens = len(before_all)
    after_raft_tokens = len(toks(after_raft))
    deleted_tokens = len(toks(deleted_text))
    check(before_tokens == after_raft_tokens + deleted_tokens,
          f"E7a token 账：before {before_tokens} == raft_node {after_raft_tokens} + 被删段 {deleted_tokens}")
    moved_tokens = sum(len(toks(before_text[before_funcs[n][0]["start"]:before_funcs[n][0]["end"]]))
                       for n in MOVED)
    check(moved_tokens == deleted_tokens,
          f"E7b 被删段 tokens == 11 个函数体 tokens（{moved_tokens}；段内只有定义 + 空行）")
    snap_tokens = len(toks(snap))
    check(snap_tokens == moved_tokens + (snap_tokens - moved_tokens) and snap_tokens > moved_tokens,
          f"E7c snapshot tokens {snap_tokens} = 被搬 {moved_tokens} + 脚手架 {snap_tokens - moved_tokens}")
    check(len(after_lines) == len(before_lines) - DELETED_LINE_COUNT,
          f"E7d 行数账：{len(before_lines)} = {len(after_lines)} + {DELETED_LINE_COUNT}")
    check(len(after_lines) <= 550 and len(snap.splitlines()) <= 550,
          f"E7e S7 后 raft_node.cpp {len(after_lines)} 行 / raft_snapshot.cpp {len(snap.splitlines())} 行，均 ≤550")

    # ── E8 S6 不回退 ──────────────────────────────────────────────
    for fname, names in S6_DEFS.items():
        target = read(ROOT / "src/replication" / fname)
        tf = funcs(target)
        for name in names:
            check(name in tf and name not in after_funcs and name not in snap_funcs,
                  f"E8[{name}] 定义仍在 {fname}（S6 不回退）")

    # ── E9 S5 不回退：选举定义仍在 election 文件 ─────────────────
    election = read(ROOT / "src/replication/raft_election.cpp")
    election_funcs = funcs(election)
    for name in S5_ELECTION:
        check(name in election_funcs and name not in after_funcs,
              f"E9[{name}] 定义仍在 raft_election.cpp（S5 不回退）")

    # ── E10 定义守恒 ─────────────────────────────────────────────
    check(count_defs(before_text) == 70 and count_defs(after_raft) == 59 and count_defs(snap) == 11,
          f"E10 定义守恒：before 70 == raft_node {count_defs(after_raft)} + snapshot {count_defs(snap)}")

    (EVID / "s7_equiv.log").write_text(
        "\n".join([f"PASS  {p}" for p in passes] + [f"FAIL  {f}" for f in failures])
        + f"\n\nchecks: PASS={len(passes)} FAIL={len(failures)}\n",
        encoding="utf-8",
    )
    print(f"\n== s7_equiv: {'PASS' if not failures else 'FAIL'}（PASS={len(passes)} FAIL={len(failures)}）==")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
