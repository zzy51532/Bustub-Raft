#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S4 等价性证据脚本（只读）：raft 持久化/恢复/apply 拆分前后逐字节 / 逐 token 等价。

before = P1-S3 after 工作区（P1-S4 备份副本，2148 行，sha256 48f83422…）
          artifacts/rollback/P1_S4_20261202/files/src/replication/raft_node.cpp
after  = 拆分后：
          src/replication/raft_node.cpp          （删 2 块：匿名空间 InvokeTestHook 15 行、
                                                  持久化/恢复/apply 块 395 行；另加 1 行 include
                                                  + 1 行 using（2 行注释）保持其余 12 处调用逐字）
          src/replication/raft_recovery.cpp      （9 个定义，before 319-629 逐字）
          src/replication/raft_apply.cpp         （1 个定义 ApplyCommitted，before 630-712 逐字）
          src/replication/raft_node_internal.h   （InvokeTestHook 模板，before 44-55 逐字）
          src/replication/CMakeLists.txt         （+4 行：2 注释 + 2 源）

证明链（逐条 PASS/FAIL）：
  E1  before 副本 sha256 = 登记基线；raft_node.h 零 diff；新文件存在；CMake before 基线；
  E2  raft_node.cpp after == before − 2 块 + 4 行（include×1 + using 块 3 行）**逐字节重建**，
      diff 只有 2 处 delete + 2 处 insert（无 replace）；
  E3  96 个 RaftNode 定义 → 86（留在 raft_node.cpp）+ 9（recovery）+ 1（apply），
      10 个被搬定义**逐字节 + 逐 token 相等**；
  E4  InvokeTestHook 模板跨 TU 单一定义（内部头 raft_internal），全仓 1 定义 + 2 using + 14 调用；
      不 include test/support/crash_point.h（doc33 §1.3）；
  E5  CMakeLists.txt == before + 恰 4 行（2 注释 + 2 源），diff 只有 1 处 insert；
  E6  冻结面：raft_node.h / verify_dir1.sh / tcp_transport.cpp / wire / socket / ReplicaServer
      拆分产物 sha256 全部不变；
  E7  token / 行数账（before = after_raft + 被搬块 − 插入行）；
  E8  未做 S5/S6/S7：raft_election/raft_replication/raft_read/raft_snapshot 等文件不存在，
      选举/复制/快照定义仍在 raft_node.cpp（含 S5 明确不搬的 ResetElectionDeadline 纯函数）。
"""
from __future__ import annotations

import difflib
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]
ROLL = ROOT / "artifacts/rollback/P1_S4_20261202"
BEFORE_RAFT = ROLL / "files/src/replication/raft_node.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/raft_node.h"
AFTER_RAFT = ROOT / "src/replication/raft_node.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/raft_node.h"
RECOVERY_CPP = ROOT / "src/replication/raft_recovery.cpp"
APPLY_CPP = ROOT / "src/replication/raft_apply.cpp"
INTERNAL_H = ROOT / "src/replication/raft_node_internal.h"
VERIFY = ROOT / "scripts/linux/verify_dir1.sh"
TCP_CPP = ROOT / "src/replication/tcp_transport.cpp"
WIRE_CPP = ROOT / "src/replication/wire_codec.cpp"
WIRE_H = ROOT / "src/replication/wire_codec_internal.h"
SOCK_H = ROOT / "src/replication/socket_internal.h"
SOCK_POSIX = ROOT / "src/replication/socket_posix.cpp"
RS_CPP = ROOT / "src/replication/replica_server.cpp"
RS_SERVE = ROOT / "src/replication/replica_server_serve.cpp"
RS_INTERNAL = ROOT / "src/replication/replica_server_internal.h"

EXPECTED_BEFORE_SHA = "48f83422ca3593e20f7ea7ae816a689eb1fdf0c5bf88ef736b03af2bbb020303"
EXPECTED_CMAKE_BEFORE_SHA = "f555952fc3ece4b14c2c1d52dc615e9fd82337cdd29220ee2ca3d3459927727f"
EXPECTED_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"
EXPECTED_VERIFY_SHA = "2ffd42bcd2aca9b03b8b39f45bedaea9ceb60743406c83696a3ac7191ff22421"
EXPECTED_TCP_SHA = "adee630410975d9e1aab9652f8aa55eb831b7d1adab1b036a3474464925e27eb"
EXPECTED_WIRE_CPP_SHA = "be69690bf4ee5460cc1182022491784c92f7b879223b30e606821023284e7041"
EXPECTED_WIRE_H_SHA = "3e0d57c5eed51b695aa45e5b2c136951ee2c82dee77e28b916a8bed68674f584"
EXPECTED_SOCK_H_SHA = "e4cb6bd122e46b2f5524e4c230b74becbf3263872c2a58036e7197a8a64e1fe9"
EXPECTED_SOCK_POSIX_SHA = "607289f6cb1041110854c73a7eb5b1cbbb81af748cc40ef3c170b91473b8408e"
EXPECTED_RS_CPP_SHA = "bf4ad6662e36cd8ed4014682b7bb2decce3282ac8ebb75491fa320855c3683e5"
EXPECTED_RS_SERVE_SHA = "4360c4250d4cc775b8fb42a62e248b7bc9381c9bf3e05ce4483de2f65abb1957"
EXPECTED_RS_INTERNAL_SHA = "f22887834007751f045d1a8018c6e9983389a658a06f95bbcef71cb3228e73be"

# before 行号（1-based，含端点）
NS_DELETE = (43, 57)          # 匿名空间 InvokeTestHook（含尾部空行）
TEMPLATE = (44, 55)           # 模板 + 注释（搬入内部头）
MOVE_DELETE = (319, 713)      # 持久化/恢复/apply 块（含尾部空行）
RECOVERY_BLOCK = (319, 629)   # PersistTermVoteLocked … FinishRecovery
APPLY_BLOCK = (630, 712)      # ApplyCommitted
INCLUDE_AFTER_LINE = 32       # "replication/raft_messages.h"
NAMESPACE_OPEN_LINE = 41      # "namespace bustub::replication {"
CMAKE_AFTER_LINE = 44         # "  raft_node.cpp"

INCLUDE_LINE = '#include "replication/raft_node_internal.h"\n'
USING_COMMENT = (
    "// P1-S4（49b §3.6）：InvokeTestHook 模板移入 raft_node_internal.h；\n"
    "// 显式 using 保持其余 12 处调用点逐字不变。\n"
)
USING_LINE = "using raft_internal::InvokeTestHook;\n"

MOVED_RECOVERY = [
    "PersistTermVoteLocked", "PersistHardStateLocked", "LoadHardState", "CompactWal",
    "WalFsyncCount", "RecoverFromWal", "RecoveryDiag", "FailRecovery", "FinishRecovery",
]
MOVED_APPLY = ["ApplyCommitted"]
MOVED = MOVED_RECOVERY + MOVED_APPLY

failures: list[str] = []
passes: list[str] = []
notes: list[str] = []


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


# ───────────────────────────── token 词法（与 P1-S0/S1/S2/S3 同源） ─────────────────────────────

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
    """从 text[open_idx]=='{' 起做括号匹配（跳过字符串/注释），返回 (open, close) 下标。"""
    depth, i, n = 0, open_idx, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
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


def line_of(text: str, index: int) -> int:
    return text.count("\n", 0, index) + 1


DEF_RE = re.compile(r"(?m)^(?:(?:auto|void) )?RaftNode::(~?\w+)\(")


def raft_defs(text: str) -> list[dict]:
    out: list[dict] = []
    for m in DEF_RE.finditer(text):
        start = m.start()
        open_idx = text.find("{", start)
        if open_idx < 0:
            raise AssertionError(f"定义无函数体：{text[start:start + 80]!r}")
        _, close = brace_block(text, open_idx)
        out.append({"name": m.group(1), "body": text[start : close + 1], "start": start,
                    "line": line_of(text, start), "end_line": line_of(text, close)})
    return out


def defs_by_name(defs: list[dict]) -> dict[str, dict]:
    out: dict[str, dict] = {}
    for d in defs:
        out.setdefault(d["name"], []).append(d)  # type: ignore[arg-type]
    return out


def count_pattern(text: str, pattern: str) -> int:
    return len(re.findall(pattern, text))


def main() -> int:
    print("== P1-S4 等价性校验（raft 持久化/恢复/apply 拆分） ==")
    before_text = read(BEFORE_RAFT)
    before_raw = before_text.encode("utf-8")
    before_lines = before_text.splitlines(keepends=True)
    after_raft = read(AFTER_RAFT)
    recovery_cpp = read(RECOVERY_CPP)
    apply_cpp = read(APPLY_CPP)
    internal_h = read(INTERNAL_H)
    before_cmake = read(BEFORE_CMAKE)
    after_cmake = read(AFTER_CMAKE)
    before_h = read(BEFORE_H)
    after_h_bytes = AFTER_H.read_bytes()
    verify_text = read(VERIFY)

    # ── E1 基线 / 冻结面 ──────────────────────────────────────────────
    check(sha(before_raw) == EXPECTED_BEFORE_SHA, "E1a before 副本 == P1-S3 after 基线（raft_node.cpp sha256）")
    check(sha(after_h_bytes) == EXPECTED_H_SHA and after_h_bytes == BEFORE_H.read_bytes(),
          "E1b 冻结头 src/include/replication/raft_node.h 零 diff（sha256 相等）")
    check(RECOVERY_CPP.is_file() and APPLY_CPP.is_file() and INTERNAL_H.is_file(),
          "E1c 新增文件存在（raft_recovery.cpp / raft_apply.cpp / raft_node_internal.h）")
    check(internal_h.count("#pragma once") == 1, "E1d raft_node_internal.h 恰有 1 个 #pragma once")
    check(sha(BEFORE_CMAKE.read_bytes()) == EXPECTED_CMAKE_BEFORE_SHA, "E1e before CMakeLists.txt == 登记基线")
    check(sha(AFTER_RAFT.read_bytes()) != EXPECTED_BEFORE_SHA, "E1f raft_node.cpp 已改动（sha256 变化）")

    # ── E2 raft_node.cpp == before − 2 块 + 4 行（逐字节重建） ─────────
    expected_after = []
    for idx, line in enumerate(before_lines):
        lineno = idx + 1
        if lineno == INCLUDE_AFTER_LINE + 1:
            expected_after.append(INCLUDE_LINE)
        if NS_DELETE[0] <= lineno <= NS_DELETE[1]:
            continue
        if MOVE_DELETE[0] <= lineno <= MOVE_DELETE[1]:
            continue
        expected_after.append(line)
        if lineno == NAMESPACE_OPEN_LINE:
            expected_after.append(USING_COMMENT)
            expected_after.append(USING_LINE)
    expected_after_text = "".join(expected_after)
    check(expected_after_text == after_raft,
          "E2a after == before − 第 43-57、319-713 行 + include/using 4 行（逐字节重建）",
          f"len {len(expected_after_text)} vs {len(after_raft)}" if expected_after_text != after_raft else "")
    deleted = (NS_DELETE[1] - NS_DELETE[0] + 1) + (MOVE_DELETE[1] - MOVE_DELETE[0] + 1)
    check(len(after_raft.splitlines()) == 2148 - deleted + 4,
          f"E2b 行数 2148 - {deleted} + 4 = {2148 - deleted + 4} 行（实测 {len(after_raft.splitlines())} 行）")
    # 行多重集差分：独立证明"只删了这 410 行、只插了这 4 行"（不受 difflib 对齐策略影响）
    from collections import Counter

    removed = Counter(before_lines) - Counter(after_raft.splitlines(keepends=True))
    added = Counter(after_raft.splitlines(keepends=True)) - Counter(before_lines)
    expected_added = Counter(USING_COMMENT.splitlines(keepends=True) + [USING_LINE, INCLUDE_LINE])
    expected_removed = Counter(before_lines[NS_DELETE[0] - 1 : NS_DELETE[1]]
                               + before_lines[MOVE_DELETE[0] - 1 : MOVE_DELETE[1]])
    check(added == expected_added, "E2c after 相对 before 只新增 4 行（内部头 include + 2 行注释 + using）",
          f"added={sum(added.values())} 行")
    check(removed == expected_removed,
          "E2d after 相对 before 只删除 410 行（第 43-57 行匿名空间 + 第 319-713 行持久化/恢复/apply 块）",
          f"removed={sum(removed.values())} 行")
    diff_ops = [op for op in difflib.SequenceMatcher(a=before_lines,
                                                     b=after_raft.splitlines(keepends=True)).get_opcodes()
                if op[0] != "equal"]
    notes.append("unified diff 形态：" + "，".join(
        f"{op[0]} before[{op[1] + 1}:{op[2]}] → after[{op[3] + 1}:{op[4]}]" for op in diff_ops))
    moved_left = [n for n in MOVED if f"RaftNode::{n}(" in after_raft]
    check(not moved_left, "E2e after raft_node.cpp 无任何被搬定义残留", str(moved_left))
    check(count_pattern(after_raft, r"(?m)^namespace \{") == 0, "E2f after 匿名空间已删除（namespace { 0 处）")
    check(count_pattern(after_raft, r"(?m)^inline void InvokeTestHook\(") == 0,
          "E2g after raft_node.cpp 无 InvokeTestHook 模板定义（已进内部头）")
    check(after_raft.count('#include "replication/raft_node_internal.h"') == 1
          and after_raft.count("using raft_internal::InvokeTestHook;") == 1,
          "E2h after 恰有 1 行内部头 include + 1 行 using")

    # ── E3 96 → 86 + 9 + 1 个定义；10/10 逐字节 + 逐 token ────────────
    before_defs = raft_defs(before_text)
    after_raft_defs = raft_defs(after_raft)
    recovery_defs = raft_defs(recovery_cpp)
    apply_defs = raft_defs(apply_cpp)
    check(len(before_defs) == 96, "E3a before RaftNode 定义恰好 96 个", str(len(before_defs)))
    check(len(after_raft_defs) == 86, "E3b after raft_node.cpp 恰好 86 个定义（96 − 10）", str(len(after_raft_defs)))
    check(len(recovery_defs) == 9 and [d["name"] for d in recovery_defs] == MOVED_RECOVERY,
          "E3c raft_recovery.cpp 恰好 9 个定义（顺序同 49b 清单）", str([d["name"] for d in recovery_defs]))
    check(len(apply_defs) == 1 and apply_defs[0]["name"] == "ApplyCommitted",
          "E3d raft_apply.cpp 恰好 1 个定义（ApplyCommitted）", str([d["name"] for d in apply_defs]))
    moved_defs = {d["name"]: d for d in recovery_defs + apply_defs}
    check(set(moved_defs) == set(MOVED), "E3e 被搬定义名字集合 == 49b 清单（无丢失/无新增）",
          f"缺失={sorted(set(MOVED) - set(moved_defs))} 多余={sorted(set(moved_defs) - set(MOVED))}")
    before_moved = {d["name"]: d for d in before_defs if d["name"] in MOVED}
    check(len(before_moved) == 10, "E3f before 中 10 个被搬定义各恰 1 处", str(sorted(before_moved)))
    byte_ok = [n for n in MOVED if before_moved[n]["body"] == moved_defs[n]["body"]]
    tok_ok = [n for n in MOVED if toks(before_moved[n]["body"]) == toks(moved_defs[n]["body"])]
    check(len(byte_ok) == 10, "E3g 10/10 被搬定义函数体逐字节相等", f"{len(byte_ok)}/10")
    check(len(tok_ok) == 10, "E3h 10/10 被搬定义函数体逐 token 相等", f"{len(tok_ok)}/10")
    # 定义不重复：全仓每个被搬函数恰 1 个定义
    all_cpp = {}
    for p in sorted((ROOT / "src").rglob("*.cpp")):
        all_cpp[p.relative_to(ROOT).as_posix()] = p.read_bytes().decode("utf-8", errors="replace")
    dup = {n: sum(1 for t in all_cpp.values() if f"RaftNode::{n}(" in t) for n in MOVED}
    check(all(v == 1 for v in dup.values()), "E3i 全仓 10 个被搬定义各恰 1 个（无重复定义）", str(dup))
    check(all(f"RaftNode::{n}(" not in after_raft for n in MOVED), "E3j 10 个被搬定义已全部离开 raft_node.cpp")
    check(count_pattern(recovery_cpp, r"(?m)^(?:(?:auto|void) )?RaftNode::") == 9, "E3k recovery 文件 RaftNode:: 定义数 = 9")
    check(count_pattern(apply_cpp, r"(?m)^(?:(?:auto|void) )?RaftNode::") == 1, "E3l apply 文件 RaftNode:: 定义数 = 1")
    recovery_block = "".join(before_lines[RECOVERY_BLOCK[0] - 1 : RECOVERY_BLOCK[1]])
    apply_block = "".join(before_lines[APPLY_BLOCK[0] - 1 : APPLY_BLOCK[1]])
    template_text = "".join(before_lines[TEMPLATE[0] - 1 : TEMPLATE[1]])
    check(recovery_block in recovery_cpp, "E3m raft_recovery.cpp 逐字节包含 before 319-629 原文")
    check(apply_block in apply_cpp, "E3n raft_apply.cpp 逐字节包含 before 630-712 原文")
    check(template_text in internal_h, "E3o raft_node_internal.h 逐字节包含 before 44-55 原文")

    # 锁 token 计数（49b §3.6 R4：纯移动不得"顺手"改锁序/临界区；E1 例外 = Persist* 由调用方持 latch_）
    LOCK_WORDS = ["latch_", "apply_mutex_", "apply_latch_", "std::scoped_lock", "std::unique_lock"]
    lock_ok = True
    lock_detail = []
    for name in MOVED:
        b_tokens = toks(before_moved[name]["body"])
        a_tokens = toks(moved_defs[name]["body"])
        b_counts = tuple(b_tokens.count(w) for w in LOCK_WORDS)
        a_counts = tuple(a_tokens.count(w) for w in LOCK_WORDS)
        lock_ok = lock_ok and b_counts == a_counts
        lock_detail.append(f"{name}:{b_counts}")
    check(lock_ok, "E3p 10/10 函数体锁 token 计数逐函数相等（latch_/apply_mutex_/apply_latch_/scoped_lock）",
          "; ".join(lock_detail))
    whole_ok = True
    for w in LOCK_WORDS:
        whole_ok = whole_ok and (
            len(toks(before_text)) and
            toks(before_text).count(w)
            == toks(after_raft).count(w) + toks(recovery_cpp).count(w) + toks(apply_cpp).count(w)
        )
    check(whole_ok, "E3q 全仓锁 token 守恒：before raft_node.cpp == after raft_node.cpp + recovery + apply")

    # 逐函数 TSV + 行号映射
    tsv = ["name\tfile\tafter_start_line\tverbatim\tbody_tokens\tbefore_lines\tafter_lines\tsha256"]
    mapping = ["name\tbefore_lines\tafter_file\tafter_lines"]
    for name in MOVED:
        b = before_moved[name]
        a = moved_defs[name]
        a_file = "raft_recovery.cpp" if name in MOVED_RECOVERY else "raft_apply.cpp"
        b_lines = f"{b['line']}-{b['end_line']}"
        a_lines = f"{a['line']}-{a['end_line']}"
        verbatim = "byte+token" if (b["body"] == a["body"] and toks(b["body"]) == toks(a["body"])) else "DIFF"
        tsv.append(f"{name}\t{a_file}\t{a['line']}\t{verbatim}\t{len(toks(b['body']))}\t{b_lines}\t{a_lines}\t"
                   f"{sha(b['body'].encode('utf-8'))}")
        mapping.append(f"{name}\t{b_lines}\t{a_file}\t{a_lines}")
    evid = ROLL / "_meta/evidence"
    evid.mkdir(parents=True, exist_ok=True)
    (evid / "function_equivalence.tsv").write_bytes(("\n".join(tsv) + "\n").encode("utf-8"))
    (ROLL / "_meta/moved_functions.tsv").write_bytes(("\n".join(mapping) + "\n").encode("utf-8"))

    # ── E4 InvokeTestHook 跨 TU 单一定义 ─────────────────────────────
    check(count_pattern(internal_h, r"(?m)^template <typename Hook, typename\.\.\. Args>$") == 1,
          "E4a 内部头恰有 1 个 InvokeTestHook 模板定义")
    check(count_pattern(internal_h, r"(?m)^inline void InvokeTestHook\(") == 1,
          "E4b 内部头恰有 1 行 inline void InvokeTestHook( 定义")
    check("namespace raft_internal {" in internal_h and "}  // namespace raft_internal" in internal_h,
          "E4c 内部头使用 bustub::replication::raft_internal 命名空间")
    check(all("crash_point.h" not in line for line in internal_h.splitlines() if line.lstrip().startswith("#include")),
          "E4d 内部头无任何 #include test/support/crash_point.h（doc33 §1.3 硬边界；注释提及不算）")
    check(count_pattern(internal_h, r"(?m)^namespace \{") == 0, "E4e 内部头无匿名命名空间")
    repo_code: list[tuple[str, int, str]] = []
    for p in sorted((ROOT / "src").rglob("*.cpp")) + sorted((ROOT / "src").rglob("*.h")):
        rel = p.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(p.read_bytes().decode("utf-8", errors="replace").splitlines(), 1):
            if "InvokeTestHook" not in line:
                continue
            stripped = line.strip()
            if stripped.startswith(("//", "*", "/*")):
                continue
            repo_code.append((rel, lineno, stripped))
    def_count = sum(1 for _, _, l in repo_code if l.startswith("inline void InvokeTestHook("))
    using_count = sum(1 for _, _, l in repo_code if l == "using raft_internal::InvokeTestHook;")
    call_count = sum(1 for _, _, l in repo_code if re.search(r"InvokeTestHook\(deps_\.", l))
    check(def_count == 1, "E4f 全仓 InvokeTestHook 定义恰 1 处（内部头）", str(def_count))
    check(using_count == 2, "E4g 恰 2 处 using raft_internal::InvokeTestHook;（raft_node.cpp + raft_apply.cpp）",
          str(using_count))
    check(call_count == 14, "E4h 钩子调用点恰 14 处（raft_node.cpp 12 + raft_apply.cpp 2，与拆分前相同）",
          str(call_count))
    raft_calls = count_pattern(after_raft, r"InvokeTestHook\(deps_\.")
    apply_calls = count_pattern(apply_cpp, r"InvokeTestHook\(deps_\.")
    check((raft_calls, apply_calls) == (12, 2), "E4i 调用点分布 12（raft_node.cpp）+ 2（raft_apply.cpp）",
          f"{raft_calls}/{apply_calls}")
    check(count_pattern(recovery_cpp, r"InvokeTestHook\(") == 0, "E4j recovery 文件不调用钩子（与拆分前一致）")
    check(count_pattern(before_text, r"InvokeTestHook\(deps_\.") == 14, "E4k before 钩子调用点 14 处（基线口径）")

    # ── E5 CMakeLists.txt = before + 恰 4 行 ─────────────────────────
    cmake_before_lines = before_cmake.splitlines(keepends=True)
    insert = (
        "  # P1-S4（49b §3.6）：RaftNode 的持久化 / 启动恢复 / apply 从 raft_node.cpp 拆出两个 TU；\n"
        "  # InvokeTestHook 模板移入 raft_node_internal.h（namespace raft_internal），raft_node.h 零改动。\n"
        "  raft_recovery.cpp\n"
        "  raft_apply.cpp\n"
    )
    cmake_expected = "".join(cmake_before_lines[:CMAKE_AFTER_LINE]) + insert + "".join(cmake_before_lines[CMAKE_AFTER_LINE:])
    check(cmake_expected == after_cmake, "E5a CMakeLists.txt == before + 恰 4 行（逐字节重建）")
    check(after_cmake.count("  raft_recovery.cpp\n") == 1 and after_cmake.count("  raft_apply.cpp\n") == 1,
          "E5b 两个新源各出现 1 次")
    check(after_cmake.count("  raft_node.cpp\n") == 1, "E5c raft_node.cpp 仍在 bustub_replication 源列表")
    cmake_diff = [op for op in difflib.SequenceMatcher(a=cmake_before_lines,
                                                       b=after_cmake.splitlines(keepends=True)).get_opcodes()
                  if op[0] != "equal"]
    check(len(cmake_diff) == 1 and cmake_diff[0][0] == "insert" and cmake_diff[0][4] - cmake_diff[0][3] == 4,
          "E5d CMake diff 只有 1 处 insert（4 行）", str([(o[0], o[4] - o[3]) for o in cmake_diff]))

    # ── E6 冻结面 ────────────────────────────────────────────────────
    check(sha(VERIFY.read_bytes()) == EXPECTED_VERIFY_SHA, "E6a scripts/linux/verify_dir1.sh 未改")
    check(sha(TCP_CPP.read_bytes()) == EXPECTED_TCP_SHA, "E6b tcp_transport.cpp 未改（P1-S3 after）")
    check(sha(WIRE_CPP.read_bytes()) == EXPECTED_WIRE_CPP_SHA and sha(WIRE_H.read_bytes()) == EXPECTED_WIRE_H_SHA,
          "E6c wire_codec.cpp / wire_codec_internal.h 未改（S2 产物原样）")
    check(sha(SOCK_H.read_bytes()) == EXPECTED_SOCK_H_SHA and sha(SOCK_POSIX.read_bytes()) == EXPECTED_SOCK_POSIX_SHA,
          "E6d socket_internal.h / socket_posix.cpp 未改（S1 产物原样）")
    check(sha(RS_CPP.read_bytes()) == EXPECTED_RS_CPP_SHA and sha(RS_SERVE.read_bytes()) == EXPECTED_RS_SERVE_SHA
          and sha(RS_INTERNAL.read_bytes()) == EXPECTED_RS_INTERNAL_SHA,
          "E6e ReplicaServer 拆分产物未改（S3 产物原样）")
    check(sha(after_h_bytes) == EXPECTED_H_SHA, "E6f raft_node.h 零 diff → 61 条兼容 API 门禁自动保持")

    # ── E7 token / 行数账 ───────────────────────────────────────────
    before_tokens = len(toks(before_text))
    after_raft_tokens = len(toks(after_raft))
    recovery_tokens = len(toks(recovery_block))
    apply_tokens = len(toks(apply_block))
    template_tokens = len(toks(template_text))
    inserted_tokens = len(toks(INCLUDE_LINE + USING_LINE))
    ns_dropped_tokens = len(toks("".join(before_lines[NS_DELETE[0] - 1 : NS_DELETE[1]]))) - template_tokens
    check(ns_dropped_tokens == 3, "E7a 匿名空间包裹 token = 3（namespace { }），已随定义删除",
          str(ns_dropped_tokens))
    check(before_tokens + inserted_tokens == after_raft_tokens + template_tokens + recovery_tokens + apply_tokens
          + ns_dropped_tokens,
          f"E7b token 守恒：{before_tokens} + {inserted_tokens} = {after_raft_tokens} + {template_tokens} + "
          f"{recovery_tokens} + {apply_tokens} + {ns_dropped_tokens}")
    moved_body_tokens = sum(len(toks(before_moved[n]["body"])) for n in MOVED)
    check(moved_body_tokens <= recovery_tokens + apply_tokens,
          "E7c 被搬块 token ⊇ 10 个函数体 token", f"{moved_body_tokens} vs {recovery_tokens + apply_tokens}")
    check(before_tokens == len(toks(before_text)), "E7d before 全文 token 数稳定（确定性词法）")
    notes.append(f"before raft_node.cpp: {before_tokens} tokens / {len(before_text.splitlines())} 行 / "
                 f"{len(before_raw)} B")
    notes.append(f"after  raft_node.cpp: {after_raft_tokens} tokens / {len(after_raft.splitlines())} 行 / "
                 f"{len(after_raft.encode())} B")
    notes.append(f"被搬块 token: recovery {recovery_tokens} + apply {apply_tokens} + template {template_tokens} = "
                 f"{recovery_tokens + apply_tokens + template_tokens}")
    notes.append(f"10 个函数体 token = {moved_body_tokens}；块内注释/空行/说明 token = "
                 f"{recovery_tokens + apply_tokens - moved_body_tokens}")

    # ── E8 未做 S5/S6/S7 ────────────────────────────────────────────
    future_files = ["raft_election.cpp", "raft_replication.cpp", "raft_read.cpp", "raft_snapshot.cpp"]
    existing = [f for f in future_files if (ROOT / "src/replication" / f).exists()]
    check(not existing, "E8a 未做 S5-S7：raft_election/raft_replication/raft_read/raft_snapshot 都不存在",
          str(existing))
    stay = ["AppendEntries", "Propose", "StartElection", "InstallSnapshot", "ReplicateOnce", "AdvanceCommitLocked",
            "Query", "Vote"]
    missing = [n for n in stay if f"RaftNode::{n}(" not in after_raft]
    check(not missing, "E8b 选举/复制/读/快照定义仍留在 raft_node.cpp（S5-S7 范围未动）", str(missing))
    check("static thread_local std::mt19937 rng" in after_raft
          and "RaftNode::ResetElectionDeadline(" in after_raft,
          "E8c S5 明确不搬的 ResetElectionDeadline 纯函数（含 thread_local rng）仍在 raft_node.cpp")
    check(count_pattern(after_raft, r"(?m)^(?:(?:auto|void) )?RaftNode::") == 86,
          "E8d raft_node.cpp 剩余定义数 86（96 − 10）")

    # ── 写证据文件 ──────────────────────────────────────────────────
    state = [
        "== P1-S4 after 状态 ==",
        f"src/replication/raft_node.cpp\t{len(after_raft.splitlines())}\t{len(after_raft.encode())}\t"
        f"{sha(after_raft.encode())}",
        f"src/replication/raft_recovery.cpp\t{len(recovery_cpp.splitlines())}\t{len(recovery_cpp.encode())}\t"
        f"{sha(recovery_cpp.encode())}",
        f"src/replication/raft_apply.cpp\t{len(apply_cpp.splitlines())}\t{len(apply_cpp.encode())}\t"
        f"{sha(apply_cpp.encode())}",
        f"src/replication/raft_node_internal.h\t{len(internal_h.splitlines())}\t{len(internal_h.encode())}\t"
        f"{sha(internal_h.encode())}",
        f"src/replication/CMakeLists.txt\t{len(after_cmake.splitlines())}\t{len(after_cmake.encode())}\t"
        f"{sha(after_cmake.encode())}",
        f"src/include/replication/raft_node.h\t{len(after_h_bytes.splitlines())}\t{len(after_h_bytes)}\t"
        f"{sha(after_h_bytes)}（零 diff）",
        "",
        f"tokens(before raft)     = {before_tokens}",
        f"tokens(after raft)      = {after_raft_tokens}",
        f"tokens(recovery block)  = {recovery_tokens}",
        f"tokens(apply block)     = {apply_tokens}",
        f"tokens(template)        = {template_tokens}",
        f"tokens(recovery file)   = {len(toks(recovery_cpp))}",
        f"tokens(apply file)      = {len(toks(apply_cpp))}",
        f"tokens(internal header) = {len(toks(internal_h))}",
        f"defs(before) = {len(before_defs)} / defs(after raft) = {len(after_raft_defs)} / "
        f"recovery = {len(recovery_defs)} / apply = {len(apply_defs)}",
    ]
    (evid / "state_after.txt").write_bytes(("\n".join(state) + "\n").encode("utf-8"))
    after_sha = ["# P1-S4 after 文件 sha256"]
    for p in (AFTER_RAFT, RECOVERY_CPP, APPLY_CPP, INTERNAL_H, AFTER_CMAKE, AFTER_H):
        after_sha.append(f"{sha(p.read_bytes())}  {p.relative_to(ROOT).as_posix()}")
    (ROLL / "_meta/after_files.sha256").write_bytes(("\n".join(after_sha) + "\n").encode("utf-8"))

    raft_diff = "".join(difflib.unified_diff(before_lines, after_raft.splitlines(keepends=True),
                                             fromfile="a/src/replication/raft_node.cpp",
                                             tofile="b/src/replication/raft_node.cpp", n=3))
    cmake_diff_text = "".join(difflib.unified_diff(before_cmake.splitlines(keepends=True),
                                                   after_cmake.splitlines(keepends=True),
                                                   fromfile="a/src/replication/CMakeLists.txt",
                                                   tofile="b/src/replication/CMakeLists.txt", n=3))
    (ROLL / "_meta/raft_node.diff").write_bytes((raft_diff + "\n").encode("utf-8"))
    (ROLL / "_meta/cmake.diff").write_bytes((cmake_diff_text + "\n").encode("utf-8"))
    (ROLL / "_meta/changed_files.diff").write_bytes((raft_diff + "\n" + cmake_diff_text + "\n").encode("utf-8"))

    # ── 汇总 ────────────────────────────────────────────────────────
    print()
    for n in notes:
        print("      " + n)
    print()
    print(f"== RESULT: {'PASS' if not failures else 'FAIL'}（PASS={len(passes)}, FAIL={len(failures)}） ==")
    if failures:
        for f in failures:
            print("  FAILED: " + f)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
