#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S3 等价性证据脚本（只读）：ReplicaServer 服务端拆分前后 token / 函数体 / 调用点等价。

before  = P1-S2 after 工作区（P1-S3 备份副本，1712 行，sha256 84d3ae29…）
          artifacts/rollback/P1_S3_20261202/files/src/replication/tcp_transport.cpp
after   = 拆分后：
          src/replication/tcp_transport.cpp        （只删 2 块：匿名空间 tls_server_thread、
                                                    ReplicaServer 全部定义；= 纯删除）
          src/replication/replica_server.cpp       （ReplicaServer 装配/生命周期/Facade，50 个定义）
          src/replication/replica_server_serve.cpp （ReplicaServer 服务线程/入站 RPC，3 个定义）
          src/replication/replica_server_internal.h（inline thread_local tls_server_thread）

证明链（逐条 PASS/FAIL）：
  E1  before 副本 sha256 = 登记基线；冻结头 tcp_transport.h 零 diff；新文件存在；
  E2  tcp_transport.cpp after == before 删 2 个块（第 108-122、151-1054 行）**逐字节重建**，
      diff 只有 delete 操作（无 insert/replace）→ 其余代码（SocketHandle/TcpTransport/using）零改动；
  E3  53 个 ReplicaServer 定义：50 个落 replica_server.cpp + 3 个落 replica_server_serve.cpp，
      每个定义**逐字节 + 逐 token 相等**；块 token 总量 == 53 个定义 token 之和（无代码丢失）；
  E4  tls_server_thread 跨 TU 单一定义（inline thread_local）：全仓 1 处定义、6 处使用、2 处 using；
  E5  定义不重复：ReplicaServer 53 个定义只在 2 个新文件；SocketHandle/TcpTransport 定义数不变；
  E6  CMakeLists.txt == before + 恰 4 行（2 注释 + 2 源），diff 只有 1 处 insert；
  E7  新文件 using 集合 == 实际使用 tcp_internal 符号集合（两文件各自核对）；
  E8  冻结头 sha256 不变；verify_dir1.sh 未改（S2 重指状态保持）→ 61 API / wire 门禁不受影响；
  E9  token 账：before = after_tcp + 删除块 token；新文件 token 明细；
  E10 未做 S4：raft_node.cpp/raft_node.h/wire_codec/socket 层文件 sha256 未变，
      raft_node_internal.h / raft_recovery.cpp / raft_apply.cpp 等 S4 新文件不存在。
"""
from __future__ import annotations

import difflib
import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[4]  # repo root
ROLL = ROOT / "artifacts/rollback/P1_S3_20261202"
BEFORE_TCP = ROLL / "files/src/replication/tcp_transport.cpp"
BEFORE_CMAKE = ROLL / "files/src/replication/CMakeLists.txt"
BEFORE_H = ROLL / "files/src/include/replication/tcp_transport.h"
AFTER_TCP = ROOT / "src/replication/tcp_transport.cpp"
AFTER_CMAKE = ROOT / "src/replication/CMakeLists.txt"
AFTER_H = ROOT / "src/include/replication/tcp_transport.h"
SERVER_CPP = ROOT / "src/replication/replica_server.cpp"
SERVE_CPP = ROOT / "src/replication/replica_server_serve.cpp"
INTERNAL_H = ROOT / "src/replication/replica_server_internal.h"
SOCK_H = ROOT / "src/replication/socket_internal.h"
WIRE_H = ROOT / "src/replication/wire_codec_internal.h"
WIRE_CPP = ROOT / "src/replication/wire_codec.cpp"
VERIFY = ROOT / "scripts/linux/verify_dir1.sh"
RAFT_CPP = ROOT / "src/replication/raft_node.cpp"
RAFT_H = ROOT / "src/include/replication/raft_node.h"
SOCK_POSIX = ROOT / "src/replication/socket_posix.cpp"

EXPECTED_BEFORE_SHA = "84d3ae294b88d733da866e1373ce3c81ecb3fbcc847d31cb2db88d24179bf7c8"
EXPECTED_H_SHA = "83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb"
EXPECTED_CMAKE_BEFORE_SHA = "348c52ac3443c0bd51c351b329b05657545b5ab6649d892dfc5255c3e87e6d5a"
EXPECTED_VERIFY_SHA = "2ffd42bcd2aca9b03b8b39f45bedaea9ceb60743406c83696a3ac7191ff22421"
EXPECTED_RAFT_SHA = "48f83422ca3593e20f7ea7ae816a689eb1fdf0c5bf88ef736b03af2bbb020303"
EXPECTED_RAFT_H_SHA = "5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e"
EXPECTED_WIRE_CPP_SHA = "be69690bf4ee5460cc1182022491784c92f7b879223b30e606821023284e7041"
EXPECTED_WIRE_H_SHA = "3e0d57c5eed51b695aa45e5b2c136951ee2c82dee77e28b916a8bed68674f584"
EXPECTED_SOCK_H_SHA = "e4cb6bd122e46b2f5524e4c230b74becbf3263872c2a58036e7197a8a64e1fe9"
EXPECTED_SOCK_POSIX_SHA = "607289f6cb1041110854c73a7eb5b1cbbb81af748cc40ef3c170b91473b8408e"

# before 行号（1-based，含端点）
NS_RANGE = (108, 122)
RS_RANGE = (151, 1054)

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


# ───────────────────────────── token 词法（与 P1-S0/S1/S2 同源） ─────────────────────────────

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


DEF_RE = re.compile(r"(?m)^(?:(?:auto|void) )?ReplicaServer::(~?[A-Za-z_]\w*)\(")


def replica_defs(text: str) -> dict[str, dict]:
    out: dict[str, dict] = {}
    for m in DEF_RE.finditer(text):
        start = m.start()
        open_idx = text.find("{", start)
        if open_idx < 0:
            raise AssertionError(f"定义无函数体：{text[start:start + 80]!r}")
        _, close = brace_block(text, open_idx)
        body = text[start : close + 1]
        name = m.group(1)
        if name in out:
            raise AssertionError(f"重名定义：{name}")
        out[name] = {"body": body, "start": start, "line": line_of(text, start), "end_line": line_of(text, close)}
    return out


def count_pattern(text: str, pattern: str) -> int:
    return len(re.findall(pattern, text))


def main() -> int:
    print("== P1-S3 等价性校验（ReplicaServer 服务端拆分） ==")
    before_text = read(BEFORE_TCP)
    before_raw = before_text.encode("utf-8")
    before_lines = before_text.splitlines(keepends=True)
    after_tcp = read(AFTER_TCP)
    server_cpp = read(SERVER_CPP)
    serve_cpp = read(SERVE_CPP)
    internal_h = read(INTERNAL_H)
    before_cmake = read(BEFORE_CMAKE)
    after_cmake = read(AFTER_CMAKE)
    before_verify = read(VERIFY)
    sock_h = read(SOCK_H)
    wire_h = read(WIRE_H)

    # ── E1 基线 / 冻结面 ──────────────────────────────────────────────
    check(sha(before_raw) == EXPECTED_BEFORE_SHA, "E1a before 副本 == P1-S2 after 基线（sha256）")
    check(sha(AFTER_H.read_bytes()) == EXPECTED_H_SHA and AFTER_H.read_bytes() == BEFORE_H.read_bytes(),
          "E1b 冻结头 src/include/replication/tcp_transport.h 零 diff（sha256 相等）")
    check(SERVER_CPP.is_file() and SERVE_CPP.is_file() and INTERNAL_H.is_file(),
          "E1c 新增文件存在（replica_server.cpp / replica_server_serve.cpp / replica_server_internal.h）")
    check(internal_h.count("#pragma once") == 1, "E1d replica_server_internal.h 恰有 1 个 #pragma once")
    check(sha(BEFORE_CMAKE.read_bytes()) == EXPECTED_CMAKE_BEFORE_SHA, "E1e before CMakeLists.txt == 登记基线")
    check(sha(AFTER_TCP.read_bytes()) != EXPECTED_BEFORE_SHA, "E1f tcp_transport.cpp 已改动（sha256 变化）")

    # ── E2 tcp_transport.cpp == before 纯删除 2 块 ─────────────────────
    expected_after = (
        "".join(before_lines[: NS_RANGE[0] - 1])
        + "".join(before_lines[NS_RANGE[1] : RS_RANGE[0] - 1])
        + "".join(before_lines[RS_RANGE[1] :])
    )
    check(expected_after == after_tcp, "E2a after == before 删第 108-122、151-1054 行（逐字节重建）",
          f"len {len(expected_after)} vs {len(after_tcp)}" if expected_after != after_tcp else "")
    deleted = (NS_RANGE[1] - NS_RANGE[0] + 1) + (RS_RANGE[1] - RS_RANGE[0] + 1)
    check(len(after_tcp.splitlines()) == 1712 - deleted,
          f"E2b 行数 1712 - {deleted} = {1712 - deleted} 行（实测 {len(after_tcp.splitlines())} 行）")
    diff_ops = [op for op in difflib.SequenceMatcher(a=before_lines, b=after_tcp.splitlines(keepends=True)).get_opcodes()
                if op[0] != "equal"]
    check(all(op[0] == "delete" for op in diff_ops) and len(diff_ops) == 2,
          "E2c diff 只有 2 处 delete（无 insert / replace）",
          str([(op[0], op[2] - op[1]) for op in diff_ops]))
    check("ReplicaServer::" not in after_tcp and "tls_server_thread" not in after_tcp,
          "E2d after 无任何 ReplicaServer:: 定义残留、无 tls_server_thread")
    ns_removed = count_pattern(before_text, r"(?m)^namespace \{") - count_pattern(after_tcp, r"(?m)^namespace \{")
    check(ns_removed == 1, "E2e 匿名空间（namespace {）已删除（before 1 处 → after 0 处）", str(ns_removed))
    for marker in ["// SocketHandle", "// TcpTransport"]:
        check(marker in after_tcp, f"E2f 保留段仍在：{marker}")

    # ── E3 53 个定义逐字节 / 逐 token 相等 ────────────────────────────
    before_defs = replica_defs(before_text)
    server_defs = replica_defs(server_cpp)
    serve_defs = replica_defs(serve_cpp)
    check(len(before_defs) == 53, "E3a before ReplicaServer 定义恰好 53 个（ctor/dtor + 51 方法）",
          str(len(before_defs)))
    check(len(server_defs) == 50, "E3b replica_server.cpp 恰好 50 个定义", str(len(server_defs)))
    check(len(serve_defs) == 3 and set(serve_defs) == {"Apply", "ServeLoop", "ServeConnection"},
          "E3c replica_server_serve.cpp 恰好 3 个定义（Apply/ServeLoop/ServeConnection）", str(sorted(serve_defs)))
    after_defs = {**server_defs, **serve_defs}
    check(set(after_defs) == set(before_defs), "E3d 53 个定义名字集合与 before 完全一致（无丢失/无新增）",
          f"缺失={sorted(set(before_defs) - set(after_defs))} 多余={sorted(set(after_defs) - set(before_defs))}")
    byte_ok = [n for n in before_defs if n in after_defs and before_defs[n]["body"] == after_defs[n]["body"]]
    tok_ok = [n for n in before_defs if n in after_defs and toks(before_defs[n]["body"]) == toks(after_defs[n]["body"])]
    check(len(byte_ok) == 53, "E3e 53/53 定义函数体逐字节相等", f"{len(byte_ok)}/53")
    check(len(tok_ok) == 53, "E3f 53/53 定义函数体逐 token 相等", f"{len(tok_ok)}/53")

    rs_tokens = len(toks("".join(before_lines[RS_RANGE[0] - 1 : RS_RANGE[1]])))
    def_tokens = sum(len(toks(d["body"])) for d in before_defs.values())
    server_block = "".join(before_lines[RS_RANGE[0] - 1 : 734])
    serve_block = "".join(before_lines[734 : RS_RANGE[1]])
    check(server_block in server_cpp and serve_block in serve_cpp,
          "E3g 两个新文件逐字节包含被搬块原文（before 151-734 / 735-1054，含预处理器行与注释）", 
          f"server={server_block in server_cpp}, serve={serve_block in serve_cpp}")
    pp_tokens = rs_tokens - def_tokens
    check(pp_tokens >= 0 and pp_tokens == 68,
          f"E3h 被搬块中预处理器行（SetWalStorage/SetWalFile 的 deprecation 抑制）token = {pp_tokens}（预期 68）")
    moved_bytes = sum(len(d["body"].encode("utf-8")) for d in before_defs.values())
    notes.append(f"53 个定义合计 {sum(d['body'].count(chr(10)) + 1 for d in before_defs.values())} 行 / "
                 f"{moved_bytes} B / {def_tokens} tokens；块内另有预处理器行 {pp_tokens} tokens")

    # 逐函数 TSV + 行号映射
    tsv = ["name\tfile\tafter_start_line\tverbatim\tbody_tokens\tbefore_lines\tafter_lines\tsha256"]
    mapping = ["name\tbefore_lines\tafter_file\tafter_lines"]
    for name in before_defs:
        b = before_defs[name]
        a = after_defs[name]
        a_file = "replica_server.cpp" if name in server_defs else "replica_server_serve.cpp"
        b_lines = f"{b['line']}-{b['end_line']}"
        a_lines = f"{a['line']}-{a['end_line']}"
        verbatim = "byte+token" if (b["body"] == a["body"] and toks(b["body"]) == toks(a["body"])) else "DIFF"
        tsv.append(f"{name}\t{a_file}\t{a['line']}\t{verbatim}\t{len(toks(b['body']))}\t{b_lines}\t{a_lines}\t"
                   f"{sha(b['body'].encode('utf-8'))}")
        mapping.append(f"{name}\t{b_lines}\t{a_file}\t{a_lines}")
    (ROLL / "_meta/evidence").mkdir(parents=True, exist_ok=True)
    (ROLL / "_meta/evidence/function_equivalence.tsv").write_bytes(("\n".join(tsv) + "\n").encode("utf-8"))
    (ROLL / "_meta/moved_functions.tsv").write_bytes(("\n".join(mapping) + "\n").encode("utf-8"))

    # ── E4 tls_server_thread 跨 TU 单一定义 ───────────────────────────
    decl = "inline thread_local const ReplicaServer *tls_server_thread = nullptr;"
    check(internal_h.count(decl) == 1, "E4a replica_server_internal.h 恰有 1 行 inline thread_local 定义")
    check("class ReplicaServer;" in internal_h, "E4b 内部头只有前向声明（class ReplicaServer;）")
    check('#include "replication/tcp_transport.h"' not in internal_h, "E4c 内部头不 include tcp_transport.h（前向声明足够）")
    for label, text in (("replica_server.cpp", server_cpp), ("replica_server_serve.cpp", serve_cpp)):
        check(text.count('using tcp_internal::tls_server_thread;') == 1,
              f"E4d {label} 恰有 1 行 using tcp_internal::tls_server_thread;")
        check(text.count('#include "replica_server_internal.h"') == 1,
              f"E4e {label} 恰有 1 行 include replica_server_internal.h")
    repo_occurrences = 0
    definition_count = 0
    code_lines: list[tuple[str, int, str]] = []
    for p in sorted(list((ROOT / "src").rglob("*.cpp")) + list((ROOT / "src").rglob("*.h"))):
        rel = p.relative_to(ROOT).as_posix()
        for lineno, line in enumerate(p.read_bytes().decode("utf-8", errors="replace").splitlines(), 1):
            if "tls_server_thread" not in line:
                continue
            repo_occurrences += 1
            if line.lstrip().startswith(("//", "*", "/*")):
                continue  # 注释行不计入代码出现
            code_lines.append((rel, lineno, line.strip()))
    definition_count = sum(1 for _, _, line in code_lines
                           if line.startswith("inline thread_local const ReplicaServer *tls_server_thread = nullptr;"))
    using_count = sum(1 for _, _, line in code_lines if line == "using tcp_internal::tls_server_thread;")
    use_count = sum(1 for _, _, line in code_lines if "tls_server_thread == this" in line
                    or "tls_server_thread = this" in line)
    check(definition_count == 1, "E4f 全仓 tls_server_thread 定义恰好 1 处（inline 变量全树一份）", str(definition_count))
    check(using_count == 2, "E4g 两个新 TU 各有 1 行 using tcp_internal::tls_server_thread;", str(using_count))
    check(use_count == 6 and len(code_lines) == 9,
          "E4h 代码行 9 处（1 定义 + 2 using + 6 调用点），其余 3 处只出现在注释里",
          f"code_lines={len(code_lines)}, def={definition_count}, using={using_count}, use={use_count}")
    check(repo_occurrences == 12, "E4i 全仓 tls_server_thread 出现 12 次 = 9 代码行 + 3 注释提及",
          str(repo_occurrences))
    uses = server_cpp.count("tls_server_thread") + serve_cpp.count("tls_server_thread")
    check(uses == 8, "E4j 两个新 TU 内 tls_server_thread 出现 8 次（2 using + 6 调用点）", str(uses))

    # ── E5 定义不重复 ────────────────────────────────────────────────
    all_cpp_text = {}
    for p in sorted((ROOT / "src").rglob("*.cpp")):
        all_cpp_text[p.relative_to(ROOT).as_posix()] = p.read_bytes().decode("utf-8", errors="replace")
    total_rs_defs = sum(len(replica_defs(t)) for t in all_cpp_text.values())
    check(total_rs_defs == 53, "E5a 全仓 ReplicaServer 定义恰好 53 个（无重复定义）", str(total_rs_defs))
    socket_defs = {k: count_pattern(t, r"(?m)^(?:(?:auto|void) )?SocketHandle::") for k, t in all_cpp_text.items()}
    socket_total = sum(socket_defs.values())
    check(socket_total == 5 and socket_defs.get("src/replication/tcp_transport.cpp") == 5,
          "E5b SocketHandle 的 5 个定义仍全部在 tcp_transport.cpp（未搬）", str(socket_defs))
    tcp_before = count_pattern(before_text, r"(?m)^(?:(?:auto|void) )?TcpTransport::")
    tcp_after = count_pattern(after_tcp, r"(?m)^(?:(?:auto|void) )?TcpTransport::")
    check(tcp_before == tcp_after and tcp_before > 0,
          f"E5c TcpTransport 定义数不变（before {tcp_before} == after {tcp_after}，客户端留在 tcp_transport.cpp）")
    check(count_pattern(after_tcp, r"(?m)^(?:(?:auto|void) )?ReplicaServer::") == 0,
          "E5d tcp_transport.cpp 中 ReplicaServer:: 定义数 = 0")

    # ── E6 CMakeLists.txt = before + 恰 4 行 ─────────────────────────
    cmake_before_lines = before_cmake.splitlines(keepends=True)
    insert = (
        "  # P1-S3（49b §3.5）：ReplicaServer 服务端从 tcp_transport.cpp 拆出（装配/生命周期 +\n"
        "  # 入站 RPC 分发两个 TU）；线程归属标记在 replica_server_internal.h（inline thread_local）。\n"
        "  replica_server.cpp\n"
        "  replica_server_serve.cpp\n"
    )
    cmake_expected = "".join(cmake_before_lines[:45]) + insert + "".join(cmake_before_lines[45:])
    check(cmake_expected == after_cmake, "E6a CMakeLists.txt == before + 恰 4 行（逐字节重建）")
    check(after_cmake.count("  replica_server.cpp\n") == 1 and after_cmake.count("  replica_server_serve.cpp\n") == 1,
          "E6b 两个新源各出现 1 次")
    check(after_cmake.count("  tcp_transport.cpp\n") == 1, "E6c tcp_transport.cpp 仍在 bustub_replication 源列表")
    cmake_diff = [op for op in difflib.SequenceMatcher(a=cmake_before_lines,
                                                       b=after_cmake.splitlines(keepends=True)).get_opcodes()
                  if op[0] != "equal"]
    check(len(cmake_diff) == 1 and cmake_diff[0][0] == "insert" and cmake_diff[0][4] - cmake_diff[0][3] == 4,
          "E6d CMake diff 只有 1 处 insert（4 行）", str([(o[0], o[4] - o[3]) for o in cmake_diff]))

    # ── E7 新文件 using 集合 == 实际使用集合 ──────────────────────────
    sock_syms = set(re.findall(r"(?m)^(?:(?:inline )?(?:auto|void)) (\w+)\(", sock_h))
    sock_syms |= set(re.findall(r"(?m)^constexpr (?:int|Socket) (\w+) =", sock_h))
    sock_syms |= {"Socket", "SocketTimeoutScope"}
    sock_syms |= set(re.findall(r"(?m)^struct (\w+)", sock_h))
    wire_syms = (set(re.findall(r"(?m)^auto (\w+)\(", wire_h))
                 | set(re.findall(r"(?m)^enum class (\w+)", wire_h))
                 | set(re.findall(r"(?m)^class (\w+)", wire_h)))
    universe = sock_syms | wire_syms | {"tls_server_thread"}
    for label, text in (("replica_server.cpp", server_cpp), ("replica_server_serve.cpp", serve_cpp)):
        declared = set(re.findall(r"(?m)^using tcp_internal::(\w+);", text))
        ids = {t for t in toks(text) if t.isidentifier()}
        used = ids & universe
        check(declared == used, f"E7 {label} using 集合 == 实际使用集合（{len(declared)} 个）",
              f"declared-only={sorted(declared - used)} used-only={sorted(used - declared)}")

    # ── E8 冻结面 ────────────────────────────────────────────────────
    check(sha(VERIFY.read_bytes()) == EXPECTED_VERIFY_SHA,
          "E8a scripts/linux/verify_dir1.sh 未改（保持 P1-S2 重指后的 sha256）")
    check('local transport="src/replication/wire_codec.cpp"' in before_verify,
          "E8b verify_dir1.sh S5 仍指向 wire_codec.cpp（wire 门禁不变）")
    check(sha(AFTER_H.read_bytes()) == EXPECTED_H_SHA,
          "E8c tcp_transport.h 零 diff → 61 条兼容 API 门禁（verify_dir1 S3/S4）自动保持")

    # ── E9 token 账 ─────────────────────────────────────────────────
    before_tokens = len(toks(before_text))
    after_tcp_tokens = len(toks(after_tcp))
    ns_tokens = len(toks("".join(before_lines[NS_RANGE[0] - 1 : NS_RANGE[1]])))
    removed_tokens = ns_tokens + rs_tokens
    check(before_tokens == after_tcp_tokens + removed_tokens,
          f"E9a token 守恒：before {before_tokens} == after_tcp {after_tcp_tokens} + 删除块 {removed_tokens}")
    notes.append(f"删除块 token 明细：匿名空间 {ns_tokens} + ReplicaServer 块 {rs_tokens} = {removed_tokens}")
    server_tokens = len(toks(server_cpp))
    serve_tokens = len(toks(serve_cpp))
    internal_tokens = len(toks(internal_h))
    new_tokens = server_tokens + serve_tokens + internal_tokens
    block_a_tokens = len(toks(server_block))
    block_b_tokens = len(toks(serve_block))
    def_a_tokens = sum(len(toks(d["body"])) for d in server_defs.values())
    def_b_tokens = sum(len(toks(d["body"])) for d in serve_defs.values())
    check(block_a_tokens + block_b_tokens == rs_tokens,
          f"E9b 被搬块 token 拆分：151-734 块 {block_a_tokens} + 735-1054 块 {block_b_tokens} = {rs_tokens}")
    check(block_a_tokens == def_a_tokens + 68,
          f"E9c replica_server.cpp 块 = 50 定义 {def_a_tokens} + 预处理器行 68 tokens（{block_a_tokens}）")
    check(block_b_tokens == def_b_tokens,
          f"E9d serve 块 = 3 定义 {def_b_tokens} tokens（{block_b_tokens}）")
    notes.append(f"新文件 token：replica_server.cpp {server_tokens} + replica_server_serve.cpp {serve_tokens} + "
                 f"replica_server_internal.h {internal_tokens} = {new_tokens}")

    # ── E10 未做 S4 ─────────────────────────────────────────────────
    s4_files = ["raft_node_internal.h", "raft_recovery.cpp", "raft_apply.cpp", "raft_election.cpp",
                "raft_replication.cpp", "raft_read.cpp", "raft_snapshot.cpp"]
    s4_existing = [f for f in s4_files if (ROOT / "src/replication" / f).exists()]
    check(not s4_existing, "E10a 未做 S4：raft_node_internal.h / raft_recovery.cpp 等 S4 新文件都不存在",
          str(s4_existing))
    check(sha(RAFT_CPP.read_bytes()) == EXPECTED_RAFT_SHA, "E10b raft_node.cpp 未改（sha256 == S3 before）")
    check(sha(RAFT_H.read_bytes()) == EXPECTED_RAFT_H_SHA, "E10c raft_node.h 未改")
    check(sha(WIRE_CPP.read_bytes()) == EXPECTED_WIRE_CPP_SHA and sha(WIRE_H.read_bytes()) == EXPECTED_WIRE_H_SHA,
          "E10d wire_codec.cpp / wire_codec_internal.h 未改（S2 产物原样）")
    check(sha(SOCK_H.read_bytes()) == EXPECTED_SOCK_H_SHA and sha(SOCK_POSIX.read_bytes()) == EXPECTED_SOCK_POSIX_SHA,
          "E10e socket_internal.h / socket_posix.cpp 未改（S1 产物原样）")
    check(len(list((ROOT / "src/replication").glob("replica_server*"))) == 3,
          "E10f 新增文件恰 3 个（replica_server.cpp / _serve.cpp / _internal.h）")

    # ── 写证据文件 ──────────────────────────────────────────────────
    state = [
        "== P1-S3 after 状态 ==",
        f"src/replication/tcp_transport.cpp\t{len(after_tcp.splitlines())}\t{len(after_tcp.encode())}\t"
        f"{sha(after_tcp.encode())}",
        f"src/replication/replica_server.cpp\t{len(server_cpp.splitlines())}\t{len(server_cpp.encode())}\t"
        f"{sha(server_cpp.encode())}",
        f"src/replication/replica_server_serve.cpp\t{len(serve_cpp.splitlines())}\t{len(serve_cpp.encode())}\t"
        f"{sha(serve_cpp.encode())}",
        f"src/replication/replica_server_internal.h\t{len(internal_h.splitlines())}\t{len(internal_h.encode())}\t"
        f"{sha(internal_h.encode())}",
        f"src/replication/CMakeLists.txt\t{len(after_cmake.splitlines())}\t{len(after_cmake.encode())}\t"
        f"{sha(after_cmake.encode())}",
        f"src/include/replication/tcp_transport.h\t{len(AFTER_H.read_bytes().splitlines())}\t"
        f"{len(AFTER_H.read_bytes())}\t{sha(AFTER_H.read_bytes())}",
        "",
        f"tokens(before tcp) = {before_tokens}",
        f"tokens(after tcp)  = {after_tcp_tokens}",
        f"tokens(removed ns) = {ns_tokens}",
        f"tokens(removed RS) = {rs_tokens} / 53 defs = {def_tokens}",
        f"tokens(server cpp) = {server_tokens}",
        f"tokens(serve cpp)  = {serve_tokens}",
        f"tokens(internal h) = {internal_tokens}",
    ]
    (ROLL / "_meta/evidence/state_after.txt").write_bytes(("\n".join(state) + "\n").encode("utf-8"))
    after_sha = ["# P1-S3 after 文件 sha256"]
    for p in (AFTER_TCP, SERVER_CPP, SERVE_CPP, INTERNAL_H, AFTER_CMAKE, AFTER_H):
        after_sha.append(f"{sha(p.read_bytes())}  {p.relative_to(ROOT).as_posix()}")
    (ROLL / "_meta/after_files.sha256").write_bytes(("\n".join(after_sha) + "\n").encode("utf-8"))

    before_diff = "".join(before_lines)
    after_diff = after_tcp.splitlines(keepends=True)
    diff_text = "".join(difflib.unified_diff(before_diff.splitlines(keepends=True), after_diff,
                                             fromfile="a/src/replication/tcp_transport.cpp",
                                             tofile="b/src/replication/tcp_transport.cpp", n=3))
    diff_text += "".join(difflib.unified_diff(before_cmake.splitlines(keepends=True),
                                              after_cmake.splitlines(keepends=True),
                                              fromfile="a/src/replication/CMakeLists.txt",
                                              tofile="b/src/replication/CMakeLists.txt", n=3))
    (ROLL / "_meta/changed_files.diff").write_bytes((diff_text + "\n").encode("utf-8"))
    (ROLL / "_meta/tcp_transport.diff").write_bytes(
        ("".join(difflib.unified_diff(before_diff.splitlines(keepends=True), after_diff,
                                      fromfile="a/src/replication/tcp_transport.cpp",
                                      tofile="b/src/replication/tcp_transport.cpp", n=3)) + "\n").encode("utf-8"))
    (ROLL / "_meta/cmake.diff").write_bytes(
        ("".join(difflib.unified_diff(before_cmake.splitlines(keepends=True), after_cmake.splitlines(keepends=True),
                                      fromfile="a/src/replication/CMakeLists.txt",
                                      tofile="b/src/replication/CMakeLists.txt", n=3)) + "\n").encode("utf-8"))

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
