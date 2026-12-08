#!/usr/bin/env python3
"""T13 / S5d 纯移动校验：迁移前后方法体做 token 序列比较。

归一化规则（把"迁移动作"映射回原写法，其余必须逐 token 一致）：
  raft_core_. -> core_.；wal_writer_ -> deps_.wal_writer；state_machine_host_ -> deps_.state_machine_host；
  snapshot_store_ -> deps_.snapshot_store；id_ -> node_id_；
  stopping_.load() / (deps_.stopping != nullptr && deps_.stopping->load()) -> STOPPING()；
  tls_server_thread 归属检查 / 标记 -> OWN_THREAD / MARK_THREAD；
  lifecycle_latch_ 加锁 / lifecycle 准入 -> LIFECYCLE_LOCK / LIFECYCLE_STOPPED；
  ReplicateOnce 的 3 个钩子（fill_append_entries / snapshot_service->SendToPeer / snapshot_send_latency）
  还原成迁移前的 FillAppendEntries / SendSnapshotToPeer / snapshot_send_latency_.Observe。
"""

import re
import sys

ROOT = "/mnt/c/Users/Administrator/Desktop/bustub-master"
BK = "/mnt/c/Users/Administrator/AppData/Local/Temp/t13_backup"


def read(p):
    with open(p, encoding="utf-8") as f:
        return f.read()


def extract(text, start, end):
    i = text.index(start)
    j = text.index(end, i)
    return text[i:j]


def toks(s):
    s = re.sub(r"//[^\n]*", "", s)
    s = re.sub(r"/\*.*?\*/", "", s, flags=re.S)
    return re.sub(r"\s+", "", s)


def canon_common(s):
    s = s.replace("ReplicaServer::", "X::").replace("RaftNode::", "X::")
    s = s.replace("raft_core_.", "core_.")
    s = s.replace("wal_writer_", "deps_.wal_writer")
    s = s.replace("state_machine_host_", "deps_.state_machine_host")
    s = s.replace("snapshot_store_", "deps_.snapshot_store")
    s = re.sub(r"(?<![A-Za-z0-9_])id_", "node_id_", s)
    # stopping 快速失败：先换带外层括号的 while(!(...)) 形态，再换 if(...) 的无括号形态
    # stopping 快速失败：按出现形态精确归一（if 入口 / while 条件 / 其余带括号表达式）
    s = s.replace("if(deps_.stopping!=nullptr&&deps_.stopping->load()){", "if(STOPPING()){")
    s = s.replace("if((deps_.stopping!=nullptr&&deps_.stopping->load())){", "if(STOPPING()){")
    s = s.replace("!(deps_.stopping!=nullptr&&deps_.stopping->load())", "!STOPPING()")
    s = s.replace("(deps_.stopping!=nullptr&&deps_.stopping->load())", "STOPPING()")
    s = s.replace("stopping_.load()", "STOPPING()")
    # B6/T05 线程归属 + 生命周期锁
    s = s.replace("if(deps_.is_server_thread&&deps_.is_server_thread()){", "if(OWN_THREAD){")
    s = s.replace("if(tls_server_thread==this){", "if(OWN_THREAD){")
    s = s.replace("std::scoped_locklifecycle_lock(lifecycle_latch_);", "LIFECYCLE_LOCK;")
    s = s.replace(
        "std::unique_lock<std::mutex>lifecycle_lock;"
        "if(deps_.lifecycle_latch!=nullptr){"
        "lifecycle_lock=std::unique_lock<std::mutex>(*deps_.lifecycle_latch);}", "LIFECYCLE_LOCK;")
    s = s.replace("lifecycle_==Lifecycle::kStopping||lifecycle_==Lifecycle::kTerminated||shutdown_done_.load()",
                  "LIFECYCLE_STOPPED")
    s = s.replace("(deps_.raft_start_allowed&&!deps_.raft_start_allowed())", "LIFECYCLE_STOPPED")
    return s


def canon_old(s, name):
    s = canon_common(s)
    if name == "RaftLoop":
        s = s.replace("tls_server_thread=this;", "MARK_THREAD;")
    return s


def unwrap(s, head, inner_call):
    """把 `if (cond) { (void)call(...); }` / `if (cond) { call(...); }` 还原成 call 的 token 形式。"""
    pos = s.find(head)
    while pos != -1:
        # head 里最后一个 '(' 就是被包住调用的参数起点
        start = pos + head.rindex("(")
        depth = 0
        i = start
        while i < len(s):
            if s[i] == "(":
                depth += 1
            elif s[i] == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        inner = s[start + 1:i]
        tail = s[i + 1:]
        assert tail.startswith(";}"), f"unexpected wrapper tail: {tail[:20]}"
        s = s[:pos] + inner_call + "(" + inner + ");" + tail[2:]
        pos = s.find(head, pos + len(inner_call))
    return s


def canon_new(s, name):
    s = canon_common(s)
    if name == "RaftLoop":
        s = s.replace("if(deps_.mark_server_thread){deps_.mark_server_thread();}", "MARK_THREAD;")
    if name == "ReplicateOnce":
        s = s.replace("if(deps_.snapshot_service!=nullptr){(void)deps_.snapshot_service->SendToPeer(peer);}",
                      "SendSnapshotToPeer(peer);")
        s = s.replace(
            "if(deps_.fill_append_entries!=nullptr){deps_.fill_append_entries(core_.log_,next,&request);}",
            "FillAppendEntries(core_.log_,next,&request);")
        s = unwrap(s, "if(deps_.snapshot_send_latency!=nullptr){deps_.snapshot_send_latency->Observe(",
                   "snapshot_send_latency_.Observe")
    return s


OLD_BLOCKS = {
    "StartRaft": ("void ReplicaServer::StartRaft() {", "void ReplicaServer::StopRaft() {"),
    "StopRaft": ("void ReplicaServer::StopRaft() {", "void ReplicaServer::Shutdown() {"),
    "RaftLoop": ("void ReplicaServer::RaftLoop() {", "auto ReplicaServer::StartElection() -> bool {"),
    "StartElection": ("auto ReplicaServer::StartElection() -> bool {", "void ReplicaServer::ReplicateOnce() {"),
    "ReplicateOnce": ("void ReplicaServer::ReplicateOnce() {", "auto ReplicaServer::Propose("),
    "Propose": ("auto ReplicaServer::Propose(", "auto ReplicaServer::Query("),
    "Query": ("auto ReplicaServer::Query(",
              "// S5b：hard state 落盘方法体已迁到 RaftNode（锁内 fsync 的 E1 例外不变），Facade 只保留一行转发。"),
}
NEW_BLOCKS = {
    "StartRaft": ("void RaftNode::StartRaft() {", "void RaftNode::StopRaft()"),
    "StopRaft": ("void RaftNode::StopRaft() {", "void RaftNode::RaftLoop()"),
    "RaftLoop": ("void RaftNode::RaftLoop() {", "auto RaftNode::StartElection()"),
    "StartElection": ("auto RaftNode::StartElection() -> bool {", "void RaftNode::ReplicateOnce()"),
    "ReplicateOnce": ("void RaftNode::ReplicateOnce() {", "auto RaftNode::Propose("),
    "Propose": ("auto RaftNode::Propose(", "auto RaftNode::Query("),
    "Query": ("auto RaftNode::Query(",
              "//===----------------------------------------------------------------------===//\n// 纯函数"),
}

bak_tcp = read(f"{BK}/tcp_transport.cpp")
new_raft = read(f"{ROOT}/src/replication/raft_node.cpp")

ok = True
for name in OLD_BLOCKS:
    old_raw = extract(bak_tcp, *OLD_BLOCKS[name])
    new_raw = extract(new_raft, *NEW_BLOCKS[name])
    tb = canon_old(toks(old_raw), name)
    tn = canon_new(toks(new_raw), name)
    same = tb == tn
    ok = ok and same
    print(f"{name:14s} identical tokens: {same}  len {len(tb)} -> {len(tn)}")
    if not same:
        import difflib
        sm = difflib.SequenceMatcher(None, tb, tn)
        for tag, i1, i2, j1, j2 in sm.get_opcodes():
            if tag != "equal":
                print("   ", tag, repr(tb[max(0, i1 - 50):i2 + 50]), "=>", repr(tn[max(0, j1 - 50):j2 + 50]))

print("VERIFY_MOVE_OK" if ok else "VERIFY_MOVE_FAIL")
sys.exit(0 if ok else 1)
