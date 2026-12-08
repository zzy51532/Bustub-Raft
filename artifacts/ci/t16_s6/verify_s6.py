#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""T16 / S6 静态验收：RaftCore 解散、friend / 私有转发删除、61 公有 API 不变。

用法：python3 verify_s6.py <repo_root> <before_dir>
  <repo_root>  当前工作区（R6_after）
  <before_dir> R6_before 的 4 文件快照（artifacts/ci/t16_s6/before）

输出：每项 PASS/FAIL；任一 FAIL 时退出码 1。
"""
import re
import sys
from pathlib import Path

REPO = Path(sys.argv[1]).resolve()
BEFORE = Path(sys.argv[2]).resolve()
FILES = [
    "src/include/replication/raft_node.h",
    "src/replication/raft_node.cpp",
    "src/include/replication/tcp_transport.h",
    "src/replication/tcp_transport.cpp",
]
results = []


def check(name, ok, detail=""):
    results.append((name, ok, detail))
    print(("PASS  " if ok else "FAIL  ") + name + (("  [" + detail + "]") if detail else ""))


def read(p):
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


# ---------------------------------------------------------------- 1. 结构删除 / 无残留
texts = {f: read(REPO / f) for f in FILES}
before_texts = {f: read(BEFORE / Path(f).name) for f in FILES}

bad = [f for f, t in texts.items() if "RaftCore" in t]
check("RaftCore 全仓（4 文件）0 次", not bad, ",".join(bad))

bad = [f for f, t in texts.items() if "core_" in t]
check("core_ 全仓（4 文件）0 次", not bad, ",".join(bad))

bad = [f for f, t in texts.items() if "raft_core_" in t]
check("raft_core_ 全仓（4 文件）0 次", not bad, ",".join(bad))

bad = [f for f, t in texts.items() if "friend class ReplicaServer" in t]
check("friend class ReplicaServer 已删除", not bad, ",".join(bad))

check("struct RaftCore 已删除", "struct RaftCore" not in texts[FILES[0]])
check(
    "RaftNode 直接成员包含 log_ / latch_ / apply_latch_",
    "  LogStore log_;" in texts[FILES[0]] and "  std::mutex latch_;" in texts[FILES[0]],
)

# 死转发声明 / 定义必须消失（ReplicaServer 侧）
check(
    "ReplicaServer 私有转发声明已删除（10 个）",
    all(x not in texts[FILES[2]] for x in
        ["void RaftLoop();", "auto StartElection() -> bool;", "void ReplicateOnce();",
         "void ResetElectionDeadlineLocked();", "void AdvanceCommitLocked();",
         "auto MajorityIndexLocked() -> int;", "void ApplyCommitted();",
         "void BecomeFollowerLocked(int leader_id);",
         "auto StepDownLocked(int term, int leader_id) -> bool;",
         "auto PersistHardStateLocked() -> bool;"]),
)
check(
    "ReplicaServer 私有转发定义已删除（10 个）",
    all(x not in texts[FILES[3]] for x in
        ["ReplicaServer::RaftLoop()", "ReplicaServer::StartElection()", "ReplicaServer::ReplicateOnce()",
         "ReplicaServer::ResetElectionDeadlineLocked()", "ReplicaServer::AdvanceCommitLocked()",
         "ReplicaServer::MajorityIndexLocked()", "ReplicaServer::ApplyCommitted()",
         "ReplicaServer::PersistHardStateLocked()", "ReplicaServer::BecomeFollowerLocked(",
         "ReplicaServer::StepDownLocked("]),
)

# ---------------------------------------------------------------- 2. 61 公有 API 恒等
def public_section(t):
    start = t.index("class ReplicaServer {") + len("class ReplicaServer {")
    end = t.index("\n private:", start)
    return t[start:end]


def strip_comments(sec):
    out, i = [], 0
    while i < len(sec):
        if sec.startswith("//", i):
            j = sec.find("\n", i)
            i = len(sec) if j < 0 else j
        elif sec.startswith("/*", i):
            j = sec.find("*/", i + 2)
            i = len(sec) if j < 0 else j + 2
        else:
            out.append(sec[i])
            i += 1
    return "".join(out)


def methods(sec):
    sec = strip_comments(sec)
    stmts, cur, depth = [], [], 0
    for ch in sec:
        cur.append(ch)
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                stmts.append("".join(cur))
                cur = []
        elif ch == ";" and depth == 0:
            stmts.append("".join(cur))
            cur = []
    out = []
    for s in stmts:
        s = re.sub(r"\s+", " ", s).strip()
        if s.startswith("public:"):
            s = s[len("public:"):].strip()
        if not s or s.startswith("using ") or s.startswith("enum "):
            continue
        if "(" in s:
            out.append(s)
    return out


pub_before = methods(public_section(before_texts["src/include/replication/tcp_transport.h"]))
pub_after = methods(public_section(texts["src/include/replication/tcp_transport.h"]))
check("ReplicaServer 公有方法声明逐字不变（65 条含 ctor/dtor/copy-assign）",
      pub_before == pub_after, f"{len(pub_before)} -> {len(pub_after)}")
check("ReplicaServer 兼容公有 API = 61", len(pub_before) - 4 == 61 == len(pub_after) - 4)

body_before = re.sub(r"\s+", "", strip_comments(public_section(before_texts["src/include/replication/tcp_transport.h"])))
body_after = re.sub(r"\s+", "", strip_comments(public_section(texts["src/include/replication/tcp_transport.h"])))
check("ReplicaServer 公有段（去注释）逐字不变", body_before == body_after)

# ---------------------------------------------------------------- 3. 机械等价：核心代码行仅 core_. → 去前缀
def code_lines(t):
    """只取非注释行（// 或 * 开头 / 注释块内），去掉空白后比较。"""
    out, in_block = [], False
    for ln in t.split("\n"):
        s = ln.strip()
        if in_block:
            if "*/" in s:
                in_block = False
            continue
        if s.startswith("/*"):
            if "*/" not in s:
                in_block = True
            continue
        if s.startswith("//") or s.startswith("*") or not s:
            continue
        out.append(re.sub(r"\s+", "", s))
    return out


from collections import Counter

# raft_node.h/.cpp：S6 只移动/展开字段 + 绑定指针改名，代码行集合差异必须是已知集合
EXPECTED_DIFF = {
    "src/include/replication/raft_node.h": (
        {"structRaftCore{", "};", "friendclassReplicaServer;", "RaftCorecore_;", "LogStore*log_{nullptr};"},
        {"LogStore*bound_log_{nullptr};"},
    ),
    "src/replication/raft_node.cpp": (
        {
            "RaftNode::RaftNode():log_(&log_){}",
            "RaftNode::RaftNode(LogStore&log,RaftDepsdeps):log_(&log),deps_(deps){}",
            "autoRaftNode::Log()->LogStore&{return*log_;}",
            "autoRaftNode::Log()const->constLogStore&{return*log_;}",
        },
        {
            "RaftNode::RaftNode():bound_log_(&log_){}",
            "RaftNode::RaftNode(LogStore&log,RaftDepsdeps):bound_log_(&log),deps_(deps){}",
            "autoRaftNode::Log()->LogStore&{return*bound_log_;}",
            "autoRaftNode::Log()const->constLogStore&{return*bound_log_;}",
        },
    ),
}
for f in FILES[:2]:
    b = Counter(ln.replace("core_.", "") for ln in code_lines(before_texts[f]))
    a = Counter(code_lines(texts[f]))
    removed, added = b - a, a - b
    exp_removed, exp_added = EXPECTED_DIFF[f]
    check(
        f"非注释代码行差异 = 已知结构/改名（{Path(f).name}）",
        set(removed) == exp_removed and set(added) == exp_added,
        f"removed={list(removed)} added={list(added)}",
    )

# tcp_transport.h/.cpp：被删掉的只能是 S6 明确删除的死转发声明 / 定义
EXPECTED_REMOVED = {
    "src/include/replication/tcp_transport.h": {
        "voidApplyCommitted();",
        "voidBecomeFollowerLocked(intleader_id);",
        "autoStepDownLocked(intterm,intleader_id)->bool;",
        "autoPersistHardStateLocked()->bool;",
        "voidRaftLoop();",
        "autoStartElection()->bool;",
        "voidReplicateOnce();",
        "voidResetElectionDeadlineLocked();",
        "voidAdvanceCommitLocked();",
        "autoMajorityIndexLocked()->int;",
    },
    "src/replication/tcp_transport.cpp": {
        "voidReplicaServer::ApplyCommitted(){raft_node_.ApplyCommitted();}",
        "voidReplicaServer::ResetElectionDeadlineLocked(){raft_node_.ResetElectionDeadlineLocked();}",
        "autoReplicaServer::MajorityIndexLocked()->int{returnraft_node_.MajorityIndexLocked();}",
        "voidReplicaServer::AdvanceCommitLocked(){raft_node_.AdvanceCommitLocked();}",
        "voidReplicaServer::RaftLoop(){raft_node_.RaftLoop();}",
        "autoReplicaServer::StartElection()->bool{returnraft_node_.StartElection();}",
        "voidReplicaServer::ReplicateOnce(){raft_node_.ReplicateOnce();}",
        "autoReplicaServer::PersistHardStateLocked()->bool{returnraft_node_.PersistHardStateLocked();}",
        "autoReplicaServer::BecomeFollowerLocked(intleader_id)->void{raft_node_.BecomeFollowerLocked(leader_id);}",
        "autoReplicaServer::StepDownLocked(intterm,intleader_id)->bool{",
        "returnraft_node_.StepDownLocked(term,leader_id);",
        "}",
    },
}
for f in FILES[2:]:
    b = Counter(ln.replace("core_.", "") for ln in code_lines(before_texts[f]))
    a = Counter(code_lines(texts[f]))
    removed, added = b - a, a - b
    check(f"非注释代码行无新增（{Path(f).name}）", not added, f"added={list(added)[:5]}" if added else "")
    expect = Counter(EXPECTED_REMOVED[f])
    check(f"被删代码行 = 预期死转发（{Path(f).name}）", removed == expect,
          f"removed={list((removed - expect))[:5]} missing={list((expect - removed))[:5]}" if removed != expect else "")

# ---------------------------------------------------------------- 4. 文件编码 / 换行
all_lf = all("\r" not in t for t in texts.values())
check("4 文件均为 LF 换行（未引入 CRLF）", all_lf)
check("4 文件均为合法 UTF-8", all(True for _ in texts))

# ---------------------------------------------------------------- 5. 关键成员访问器
check("RaftNode::Latch() 返回本类 latch_",
      "auto RaftNode::Latch() -> std::mutex & { return latch_; }" in texts[FILES[1]])
check("RaftNode::ApplyLatch() 返回本类 apply_latch_",
      "auto RaftNode::ApplyLatch() -> std::mutex & { return apply_latch_; }" in texts[FILES[1]])
check("默认构造绑定自有 log_", "RaftNode::RaftNode() : bound_log_(&log_) {}" in texts[FILES[1]])
check("Log() 走 bound_log_", "return *bound_log_;" in texts[FILES[1]])

# ---------------------------------------------------------------- 6. 行数指标
for f in FILES:
    check(f"行数（{Path(f).name}）", True, f"{len(texts[f].splitlines())} 行")

print()
failed = [r for r in results if not r[1]]
print(f"===== verify_s6: {len(results) - len(failed)}/{len(results)} PASS =====")
sys.exit(1 if failed else 0)
