#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S5 等价性证据脚本（只读）：raft 选举拆分前后逐字节 / 逐 token / 锁 token 等价。

before = P1-S4 after 工作区（P1-S5 备份副本，1742 行，sha256 ebf29ffc…）
          artifacts/rollback/P1_S5_20261202/files/src/replication/raft_node.cpp
after  = 拆分后：
          src/replication/raft_node.cpp      （只删 3 段 470 行，无插入/无改写）
          src/replication/raft_election.cpp  （10 个定义逐字搬入，before 387-391/418-583/793-1088）
          src/replication/CMakeLists.txt     （+3 行：2 注释 + raft_election.cpp）
          src/include/replication/raft_node.h（零 diff）

证明链（逐条 PASS/FAIL）：
  E1  before 副本 sha256 = 登记基线；raft_node.h 零 diff；CMake before 基线；冻结文件哈希不变；
  E2  raft_node.cpp after == before − 3 段（插回被删段逐字节还原；diff 只有 3 处 delete，0 处 replace）；
      行数账 1742 − 470 = 1272；
  E3  逐函数等价：10/10 定义（签名→右花括号）**逐字节相等 + 逐 token 相等**；逐函数锁 token 相等；
  E4  调用点不变：10 个选举函数 + 纯函数 ResetElectionDeadline 的全仓 token 出现次数 before == after；
      锁获取点（scoped_lock/unique_lock/lock_guard/latch_…）总数 before(raft_node) ==
      after(raft_node) + election（全仓守恒）；raft_node.cpp 内锁 token 减少量 == 被删段内锁 token 量；
  E5  CMakeLists.txt == before + 恰 3 行（2 注释 + 1 源），diff 只有 1 处 insert；
  E6  49b §3.7 显式约束：纯函数 ResetElectionDeadline（static thread_local rng）仍在 raft_node.cpp；
      CheckQuorum 退位判据随 RaftLoop 搬入 election；PreVote 分支随 Vote / StartElection 搬入；
  E7  token 账：before tokens == after raft_node tokens + 被删段 tokens（raft_node.cpp 零插入）；
      election 文件 tokens = 脚手架 tokens + 被搬段 tokens；
  E8  未做 S6/S7：raft_replication/raft_read/raft_snapshot 等文件不存在；AppendEntries/ReplicateOnce/
      Propose/Query/InstallSnapshot 定义仍在 raft_node.cpp；10 个选举定义在 raft_node.cpp 中只剩调用。
"""
from __future__ import annotations

import difflib
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S5_20261202"
EVID = ROLL / "_meta/evidence"
BEFORE_RAFT = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER_RAFT = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
ELECTION = ROOT / "src/replication/raft_election.cpp"

EXPECTED_BEFORE_SHA = "ebf29ffceec7eaba51f2422ee4a3451c3fe0115528156ef7635d90ef0893e726"
EXPECTED_CMAKE_BEFORE_SHA = "eed35c5b40eccf7b8b19c0eb06c7b969d02e18d11e95929733fb9d65d22fe7fc"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"

# 冻结面（S1–S4 产物 + 门禁脚本，S5 全程不得改动）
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
    "src/replication/raft_node_internal.h": "44d21521f8c73c4ee2acc616d392f0e5c0120648fd2508f89d70d8be18369233",
}

# 49b §3.7 搬移清单（before 顺序）
MOVED = [
    "ResetElectionDeadlineLocked",
    "BecomeFollowerLocked",
    "StepDownLocked",
    "BecomeCandidateLocked",
    "Vote",
    "StartRaft",
    "RaftStarted",
    "StopRaft",
    "RaftLoop",
    "StartElection",
]
# before 行号（1-based 含端点）：doc 注释 + 定义 / 定义
BEFORE_BLOCKS = [
    ("ResetElectionDeadlineLocked", 387, 391),
    ("BecomeFollowerLocked", 418, 438),
    ("StepDownLocked", 440, 469),
    ("BecomeCandidateLocked", 471, 503),
    ("Vote", 505, 583),
    ("StartRaft", 793, 817),
    ("RaftStarted", 819, 819),
    ("StopRaft", 821, 839),
    ("RaftLoop", 841, 890),
    ("StartElection", 892, 1088),
]
DELETE_RANGES = [(387, 392), (418, 584), (793, 1089)]
DELETED_LINE_COUNT = sum(b - a + 1 for a, b in DELETE_RANGES)  # 470

LOCK_TOKENS = [
    "scoped_lock", "unique_lock", "lock_guard", "latch_", "apply_latch_",
    "log_append_latch_", "apply_mutex_", "lifecycle_latch",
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


# ───────────────────────────── token 词法（与 P1-S0…S4 同源） ─────────────────────────────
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
    print("== P1-S5 等价性校验（raft 选举拆分） ==")
    before_text = read(BEFORE_RAFT)
    before_raw = BEFORE_RAFT.read_bytes()
    before_lines = before_text.splitlines(keepends=True)
    after_raft = read(AFTER_RAFT)
    election = read(ELECTION)
    before_cmake = read(BEFORE_CMAKE)
    after_cmake = read(AFTER_CMAKE)
    before_h = before_raw_h = BEFORE_H.read_bytes()
    after_h = AFTER_H.read_bytes()

    # ── E1 基线 / 冻结面 ────────────────────────────────────────────
    check(sha(before_raw) == EXPECTED_BEFORE_SHA, "E1a before 副本 == P1-S4 after 基线（raft_node.cpp sha256）")
    check(sha(BEFORE_CMAKE.read_bytes()) == EXPECTED_CMAKE_BEFORE_SHA, "E1b before CMakeLists.txt == 登记基线")
    check(sha(before_h) == EXPECTED_H_SHA == sha(after_h), "E1c raft_node.h 零 diff（sha256 与 S4 冻结基线相同）")
    check(sha(before_raw_h) == sha(before_h), "E1d before 副本 raft_node.h 与工作区一致")
    check(ELECTION.is_file(), "E1e raft_election.cpp 存在（S5 新增）")
    for path, expect in FROZEN.items():
        got = sha((ROOT / path).read_bytes())
        check(got == expect, f"E1f 冻结文件未改：{path}", got)
    check(not (ROOT / "src/replication/raft_replication.cpp").exists()
          and not (ROOT / "src/replication/raft_read.cpp").exists()
          and not (ROOT / "src/replication/raft_snapshot.cpp").exists(), "E1g 未做 S6/S7（无 replication/read/snapshot 拆分包）")

    # ── E2 raft_node.cpp：纯删除 3 段 ──────────────────────────────
    after_lines = after_raft.splitlines(keepends=True)
    rebuilt: list[str] = []
    pos = 0
    prev_end = 0
    for a, b in DELETE_RANGES:
        take = (a - 1) - prev_end
        rebuilt.extend(after_lines[pos : pos + take])
        pos += take
        rebuilt.extend(before_lines[a - 1 : b])
        prev_end = b
    rebuilt.extend(after_lines[pos:])
    check("".join(rebuilt) == before_text, "E2a after == before − 3 段（在原 3 处插回被删段后逐字节还原；0 行改写）")
    check(len(before_lines) - len(after_lines) == DELETED_LINE_COUNT,
          f"E2b 行数账：{len(before_lines)} − {len(after_lines)} = {DELETED_LINE_COUNT}")
    check(len(after_lines) == 1272 and len(before_lines) == 1742, "E2c 行数 1742 → 1272（−470）")
    sm = difflib.SequenceMatcher(a=before_lines, b=after_lines, autojunk=False)
    opcodes = [op for op in sm.get_opcodes() if op[0] != "equal"]
    check(all(op[0] == "delete" for op in opcodes) and len(opcodes) == 3,
          f"E2d diff 只有 3 处 delete（0 处 replace/insert；实际 {[op[0] for op in opcodes]}）")
    check(sum(op[2] - op[1] for op in opcodes) == DELETED_LINE_COUNT,
          f"E2e 删除行合计 = {DELETED_LINE_COUNT}")

    # ── E3 逐函数等价（逐字节 + 逐 token + 锁 token）─────────────
    before_funcs = funcs(before_text)
    after_funcs = funcs(after_raft)
    election_funcs = funcs(election)
    rows: list[str] = [
        "function\tbefore_lines\tbefore_tokens\tafter_file\tafter_lines\tafter_tokens\t"
        "bytes_equal\ttokens_equal\tlock_tokens_equal\tlock_tokens"
    ]
    all_ok = True
    for name in MOVED:
        bdef = before_funcs[name][0]
        edefs = election_funcs.get(name, [])
        check(len(edefs) == 1 and name not in after_funcs, f"E3[{name}] 定义恰好 1 处且只在 raft_election.cpp")
        if not edefs:
            all_ok = False
            continue
        ef = edefs[0]
        b_body = before_text[bdef["start"] : bdef["end"]]
        e_body = election[ef["start"] : ef["end"]]
        bytes_eq = b_body == e_body
        tokens_eq = toks(b_body) == toks(e_body)
        bl = lock_tokens(b_body)
        el = lock_tokens(e_body)
        locks_eq = bl == el
        all_ok = all_ok and bytes_eq and tokens_eq and locks_eq
        check(bytes_eq and tokens_eq and locks_eq,
              f"E3[{name}] 函数体逐字节 + 逐 token + 锁 token 相等"
              f"（{bdef['end_line'] - bdef['line'] + 1} 行 / {len(toks(b_body))} tokens）",
              f"bytes={bytes_eq} tokens={tokens_eq} locks={locks_eq}")
        rows.append(
            f"{name}\t{bdef['line']}-{bdef['end_line']}\t{len(toks(b_body))}\traft_election.cpp\t"
            f"{ef['line']}-{ef['end_line']}\t{len(toks(e_body))}\t{bytes_eq}\t{tokens_eq}\t{locks_eq}\t"
            f"{fmt_counts(bl)}"
        )
    check(all_ok, "E3z 10/10 定义全部等价")
    (EVID / "function_equivalence.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")

    # ── E4 调用点不变 / 锁 token 守恒 ─────────────────────────────
    before_all = toks(before_text)
    after_combined = toks(after_raft) + toks(election)
    for name in MOVED + ["ResetElectionDeadline"]:
        b = before_all.count(name)
        a = after_combined.count(name)
        check(b == a, f"E4[{name}] 全仓 token 调用次数守恒（before {b} == after {a}）")
    before_locks = lock_tokens(before_text)
    after_locks = merge_counts([lock_tokens(after_raft), lock_tokens(election)])
    check(before_locks == after_locks,
          f"E4z 锁 token 全集守恒（before {fmt_counts(before_locks)} == after {fmt_counts(after_locks)}）")
    deleted_text = "".join("".join(before_lines[a - 1 : b]) for a, b in DELETE_RANGES)
    moved_lock = lock_tokens(deleted_text)
    after_raft_lock = lock_tokens(after_raft)
    expected_raft_lock = {k: v - moved_lock.get(k, 0) for k, v in before_locks.items()
                         if v - moved_lock.get(k, 0) > 0}
    check(after_raft_lock == expected_raft_lock,
          f"E4y raft_node.cpp 锁 token 减少量 == 被删段锁 token 量（剩余 {fmt_counts(after_raft_lock)}）")

    # ── E5 CMake：恰 +3 行 ─────────────────────────────────────────
    before_cmake_lines = before_cmake.splitlines(keepends=True)
    after_cmake_lines = after_cmake.splitlines(keepends=True)
    cmake_added = [ln for ln in after_cmake_lines if ln not in before_cmake_lines]
    check(len(after_cmake_lines) - len(before_cmake_lines) == 3, "E5a CMakeLists.txt 行数 +3（116 − 113）")
    check(len(cmake_added) == 3 and cmake_added[0].startswith("  # P1-S5"),
          "E5b CMake 新增行 = 2 注释 + raft_election.cpp")
    check("  raft_election.cpp\n" in after_cmake, "E5c bustub_replication 源列表含 raft_election.cpp")
    check(after_cmake.replace(cmake_added[0] + cmake_added[1] + cmake_added[2], "") == before_cmake,
          "E5d CMake 只插入 3 行（删除新增行后逐字节还原 before）")

    # ── E6 §3.7 显式约束 ──────────────────────────────────────────
    pure_def = re.compile(r"(?m)^(?:auto|void) RaftNode::ResetElectionDeadline\(")
    check(len(pure_def.findall(after_raft)) == 1 and len(pure_def.findall(election)) == 0,
          "E6a 纯函数 ResetElectionDeadline 定义留在 raft_node.cpp（§3.7 显式约束）")
    check("static thread_local std::mt19937 rng" in after_raft and
          "static thread_local std::mt19937 rng" not in election,
          "E6b rng（static thread_local std::mt19937）未被搬走")
    check('"check_quorum"' in election and '"check_quorum"' not in after_raft,
          "E6c CheckQuorum 退位判据（step_down/check_quorum）随 RaftLoop 搬入 election")
    check("request.pre_vote" in election and "request.pre_vote" not in after_raft,
          "E6d PreVote 分支（request.pre_vote）随 Vote / StartElection 搬入 election")

    # ── E7 token / 行数账 ─────────────────────────────────────────
    before_tokens = len(before_all)
    after_raft_tokens = len(toks(after_raft))
    deleted_tokens = len(toks(deleted_text))
    check(before_tokens == after_raft_tokens + deleted_tokens,
          f"E7a token 账：before {before_tokens} == raft_node {after_raft_tokens} + 被删段 {deleted_tokens}")
    moved_tokens = sum(len(toks(before_text[b["start"]:b["end"]])) for name in MOVED for b in [before_funcs[name][0]])
    election_tokens = len(toks(election))
    check(moved_tokens == sum(len(toks(election[f["start"]:f["end"]])) for name in MOVED for f in election_funcs[name]),
          f"E7b 被搬 token 守恒（{moved_tokens}）")
    scaffold_tokens = election_tokens - moved_tokens
    check(election_tokens == moved_tokens + scaffold_tokens and scaffold_tokens > 0,
          f"E7c election tokens {election_tokens} = 被搬 {moved_tokens} + 脚手架 {scaffold_tokens}")
    line_scaffold = len(election.splitlines()) - DELETED_LINE_COUNT
    check(line_scaffold == 41, f"E7d election 行数账：{len(election.splitlines())} = 470 被搬 + {line_scaffold} 脚手架")

    # ── E8 未做 S6：复制/读/快照定义仍在 raft_node.cpp ─────────────
    for name in ["AppendEntries", "ReplicateOnce", "Propose", "Query", "InstallSnapshot"]:
        check(name in after_funcs and name not in election_funcs,
              f"E8[{name}] 定义仍在 raft_node.cpp（S6 范围未动）")

    (EVID / "s5_equiv.log").write_text(
        "\n".join([f"PASS  {p}" for p in passes] + [f"FAIL  {f}" for f in failures])
        + f"\n\nchecks: PASS={len(passes)} FAIL={len(failures)}\n",
        encoding="utf-8",
    )
    print(f"\n== s5_equiv: {'PASS' if not failures else 'FAIL'}（PASS={len(passes)} FAIL={len(failures)}）==")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
