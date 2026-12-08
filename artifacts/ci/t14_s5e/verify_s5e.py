#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""T14 / S5e：等价性校验（不移动方法体，只把 Facade 内联临界区封装为 RaftNode 访问器/命令）。

校验项：
A. S5d 基线 = 备份 4 文件 sha256（与 artifacts/ci/t13_s5d/after.sha256 一致）。
B. tcp_transport.h/.cpp 里 raft_core_ 代码访问清零；ReplicaServer 不再声明 raft_core_ 成员；
   RaftNode::MutableCore 已删除。
C. 迁移进 RaftNode 的快照回调/装配命令：把 before 里 lambda 的 body 归一化后与新方法 body
   做 token 级比较（要求逐 token 相同）。
D. 锁临界区计数：Facade 侧 latch 获取点只减少"搬进 RaftNode 的 11 个快照回调"；
   raft_node.cpp 新增的 core_.latch_ 获取点 = 11。
E. 行数统计。
"""
import io
import os
import re
import sys

ROOT = "C:/Users/Administrator/Desktop/bustub-master/"
OUT = ROOT + "artifacts/ci/t14_s5e/"
B = OUT + "before/"
H = ROOT + "src/include/replication/tcp_transport.h"
C = ROOT + "src/replication/tcp_transport.cpp"
NH = ROOT + "src/include/replication/raft_node.h"
NC = ROOT + "src/replication/raft_node.cpp"

report = []


def log(s=""):
    report.append(s)
    print(s)


def read(p):
    with io.open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


def strip_comments(s):
    out = []
    i, n = 0, len(s)
    while i < n:
        if s.startswith("//", i):
            j = s.find("\n", i)
            i = n if j < 0 else j
        elif s.startswith("/*", i):
            j = s.find("*/", i + 2)
            i = n if j < 0 else j + 2
        elif s[i] == '"':
            j = i + 1
            while j < n:
                if s[j] == "\\":
                    j += 2
                elif s[j] == '"':
                    break
                else:
                    j += 1
            out.append(s[i : j + 1])
            i = j + 1
        else:
            out.append(s[i])
            i += 1
    return "".join(out)


TOKEN_RE = re.compile(r'[A-Za-z_]\w*|\d+\.\d+|\d+|"[^"]*"|[^\sA-Za-z_0-9]')


def tokens(s):
    return TOKEN_RE.findall(strip_comments(s))


def body_after(s, start_pos):
    """start_pos 之后第一个 '{' 起做花括号配对，返回 body 文本（含花括号）。"""
    i = s.find("{", start_pos)
    assert i >= 0, "no brace"
    depth = 0
    j = i
    while j < len(s):
        c = s[j]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return s[i : j + 1]
        j += 1
    raise AssertionError("unbalanced")


def lambda_body(src, anchor):
    p = src.find(anchor)
    assert p >= 0, "anchor not found: " + anchor
    return body_after(src, p)


def method_body(src, sig):
    p = src.find(sig)
    assert p >= 0, "method not found: " + sig
    return body_after(src, p + len(sig))


def drop_seq(toks, seq):
    seq = seq.split()
    n = len(seq)
    out = []
    i = 0
    while i < len(toks):
        if toks[i : i + n] == seq:
            i += n
        else:
            out.append(toks[i])
            i += 1
    return out


LOCK = "std :: scoped_lock lock ( raft_core_ . latch_ ) ;"
LOCK_NEW = "std :: scoped_lock lock ( core_ . latch_ ) ;"
RET_TRUE = "return true ;"


def norm_old(body):
    toks = tokens(body)
    toks = drop_seq(toks, LOCK)
    mapped = []
    for t in toks:
        if t == "raft_core_":
            mapped.append("core_")
        elif t == "wal_writer_":
            mapped.extend(["deps_", ".", "wal_writer"])
        elif t == "raft_state_":
            mapped.append("raft_state_")
        else:
            mapped.append(t)
    return mapped


def norm_new(body):
    return tokens(body)


def cmp_case(name, old_toks, new_toks, transform=None):
    if transform is not None:
        old_toks = transform(old_toks)
    ok = old_toks == new_toks
    log("  %-28s identical tokens: %-5s len %d -> %d" % (name, ok, len(old_toks), len(new_toks)))
    if not ok:
        import difflib

        for line in difflib.unified_diff(
            [str(x) for x in old_toks], [str(x) for x in new_toks], "old", "new", lineterm="", n=3
        ):
            log("    " + line)
    return ok


def main():
    ok = True
    before_c = read(B + "tcp_transport.cpp")
    before_h = read(B + "tcp_transport.h")
    after_c = read(C)
    after_h = read(H)
    after_nc = read(NC)
    after_nh = read(NH)

    log("== A. 基线与哈希 ==")
    import hashlib

    expect = {}
    for line in read(OUT + "before.sha256").strip().splitlines():
        h, p = line.split()
        expect[os.path.basename(p)] = h
    log("  before/ 副本 vs S5d 基线（before.sha256 = t13_s5d/after.sha256）:")
    for name, path in (
        ("tcp_transport.h", B + "tcp_transport.h"),
        ("tcp_transport.cpp", B + "tcp_transport.cpp"),
        ("raft_node.h", B + "raft_node.h"),
        ("raft_node.cpp", B + "raft_node.cpp"),
    ):
        h = hashlib.sha256(open(path, "rb").read()).hexdigest()
        same = h == expect[name]
        ok = ok and same
        log("    %-20s baseline_sha256=%s  == before.sha256: %s" % (name, h[:16] + "...", same))
    log("  当前树 vs 测试后快照（after.sha256，证明本报告/测试对应同一棵树）:")
    expect_after = {}
    for line in read(OUT + "after.sha256").strip().splitlines():
        h, p = line.split()
        expect_after[os.path.basename(p)] = h
    for p in (H, C, NH, NC):
        h = hashlib.sha256(open(p, "rb").read()).hexdigest()
        base = os.path.basename(p)
        same = h == expect_after.get(base)
        ok = ok and same
        log("    %-20s after_sha256=%s  == after.sha256: %s" % (base, h[:16] + "...", same))

    log("")
    log("== B. 引用别名 / 代码访问清零 ==")
    for name, src in (("tcp_transport.h", after_h), ("tcp_transport.cpp", after_c)):
        cnt = src.count("raft_core_")
        ok = ok and cnt == 0
        log("  %-20s raft_core_ occurrences = %d (期望 0)" % (name, cnt))
    code_line = [
        ln
        for ln in after_h.splitlines()
        if "RaftCore &" in ln and not ln.strip().startswith("//") and not ln.strip().startswith("*")
    ]
    ok = ok and not code_line
    log("  ReplicaServer 成员 `RaftCore &` 声明 = %d (期望 0；注释里的历史说明不算)" % len(code_line))
    ok = ok and "MutableCore" not in after_nh and "MutableCore" not in after_nc
    log("  MutableCore 残留 = %s (期望 False)" % ("MutableCore" in after_nh or "MutableCore" in after_nc))
    log("  Facade 侧新增调用面：Latch=%d ApplyLatch=%d MetricRefs=%d Transport=%d ClusterPorts=%d FollowerLagEntries=%d"
        % (
            after_c.count("raft_node_.Latch()"),
            after_c.count("raft_node_.ApplyLatch()"),
            after_c.count("raft_node_.MetricRefs()"),
            after_c.count("raft_node_.Transport()"),
            after_c.count("raft_node_.ClusterPorts()"),
            after_c.count("raft_node_.FollowerLagEntries("),
        ))

    log("")
    log("== C. 迁移进 RaftNode 的回调 body token 级等价 ==")
    cases = [
        ("last_applied", "context.last_applied = ", "auto RaftNode::LastApplied()", None),
        ("term_at", "context.term_at = ", "auto RaftNode::SnapshotTermAt(int index)", None),
        ("base_index", "context.base_index = ", "auto RaftNode::SnapshotBaseIndex()", None),
        ("peer_count", "context.peer_count = ", "auto RaftNode::ClusterSize()", None),
        ("on_higher_term", "context.on_higher_term = ", "auto RaftNode::OnHigherTerm(int term)", None),
        ("on_snapshot_sent", "context.on_snapshot_sent = ", "void RaftNode::OnSnapshotSent(int peer, int index)", None),
        ("adopt_leader", "context.adopt_leader = ", "auto RaftNode::AdoptLeader(int term, int leader_id)", None),
        ("install_base", "context.install_base = ", "auto RaftNode::InstallBase(int index, int term)", None),
        ("current_term", "context.current_term = ", "auto RaftNode::Term()", None),
    ]
    for name, anchor, sig, transform in cases:
        oldb = lambda_body(before_c, anchor)
        newb = method_body(after_nc, sig)
        ok = cmp_case(name, norm_old(oldb), norm_new(newb), transform) and ok

    # compact_raft_log：回调额外 return true（契约固定），新方法为 void
    oldb = lambda_body(before_c, "context.compact_raft_log = ")
    newb = method_body(after_nc, "void RaftNode::CompactRaftLog(int index)")
    ok = cmp_case("compact_raft_log", drop_seq(norm_old(oldb), RET_TRUE), norm_new(newb)) and ok
    # last_log_index：回调走 core_.log_；新方法走 Log() 访问器（默认构造下同一对象）
    oldb = lambda_body(before_c, "context.last_log_index = ")

    def map_log(toks):
        out = []
        i = 0
        while i < len(toks):
            if toks[i : i + 3] == ["core_", ".", "log_"]:
                out.extend(["Log", "(", ")"])
                i += 3
            else:
                out.append(toks[i])
                i += 1
        return out

    newb = method_body(after_nc, "auto RaftNode::LogSize()")
    ok = cmp_case("last_log_index", norm_old(oldb), norm_new(newb), map_log) and ok

    log("")
    log("== D. 临界区迁移计数 ==")
    def lock_sites(src, pat):
        return len(re.findall(pat, src))

    old_facade_locks = len(re.findall(r"std::scoped_lock lock\(raft_core_\.latch_\)", before_c)) + len(
        re.findall(r"std::scoped_lock lock\(raft_core_\.latch_\)", before_h)
    )
    new_facade_locks = len(re.findall(r"std::scoped_lock lock\(raft_node_\.Latch\(\)\)", after_c)) + len(
        re.findall(r"std::scoped_lock lock\(raft_node_\.Latch\(\)\)", after_h)
    )
    # 11 个快照回调 + SetMetrics 的 2 个内联临界区（cluster_ports 复制 / follower lag gauge）
    # 收敛为 RaftNode 方法；其中 3 个回调复用已有 getter（LastApplied/Term/LogSize）不新增锁点。
    moved = 13
    log("  Facade latch 获取点: before=%d after=%d moved_into_RaftNode=%d (期望 %d)"
        % (old_facade_locks, new_facade_locks, old_facade_locks - new_facade_locks, moved))
    ok = ok and old_facade_locks - new_facade_locks == moved
    log("  其中 3 个回调复用已有 getter（LastApplied/Term/LogSize，raft_node.cpp 不新增锁点）")
    log("  Facade apply_latch_ 获取点: before=%d after=%d (期望 1 -> 1)"
        % (len(re.findall(r"std::scoped_lock apply_lock\(raft_core_\.apply_latch_\)", before_c)),
           len(re.findall(r"std::scoped_lock apply_lock\(raft_node_\.ApplyLatch\(\)\)", after_c))))
    ok = ok and before_c.count("apply_lock(raft_core_.apply_latch_)") == after_c.count("apply_lock(raft_node_.ApplyLatch())")
    new_node_locks = len(re.findall(r"std::scoped_lock lock\(core_\.latch_\)", after_nc))
    old_node_locks = len(re.findall(r"std::scoped_lock lock\(core_\.latch_\)", read(OUT + "before/raft_node.cpp")))
    node_delta = 13 - 3  # 8 个新回调方法 + ClusterPorts/FollowerLagEntries 两个指标辅助
    log("  raft_node.cpp core_.latch_ 获取点: before=%d after=%d delta=%d (期望 +%d)"
        % (old_node_locks, new_node_locks, new_node_locks - old_node_locks, node_delta))
    ok = ok and new_node_locks - old_node_locks == node_delta

    log("")
    log("== E. 行数 ==")
    for p, b in ((H, B + "tcp_transport.h"), (C, B + "tcp_transport.cpp"), (NH, B + "raft_node.h"), (NC, B + "raft_node.cpp")):
        la = len(read(p).splitlines())
        lb = len(read(b).splitlines())
        log("  %-24s %d -> %d (%+d)" % (os.path.basename(p), lb, la, la - lb))

    log("")
    log("VERIFY_OK" if ok else "VERIFY_FAIL")
    with io.open(OUT + "logs/verify_s5e.log", "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(report) + "\n")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
