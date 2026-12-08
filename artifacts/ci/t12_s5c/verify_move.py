import re, sys, difflib

root = "/mnt/c/Users/Administrator/Desktop/bustub-master"
temp = "/mnt/c/Users/Administrator/AppData/Local/Temp/t12_verify_move.py"

def read(p):
    with open(p, encoding="utf-8") as f:
        return f.read()

bak_tcp = read("/mnt/c/Users/Administrator/AppData/Local/Temp/t12_backup/tcp_transport.cpp")
new_raft = read(root + "/src/replication/raft_node.cpp")

def extract(text, start_marker, end_marker, include_start=False):
    i = text.index(start_marker)
    j = text.index(end_marker, i)
    return text[i:j]

# ---- Apply -> AppendEntries ----
bak_apply = extract(bak_tcp, "auto ReplicaServer::Apply(const AppendEntriesRequest &request) -> AppendEntriesReply {",
                    "void ReplicaServer::ServeLoop()")
new_ae = extract(new_raft, "auto RaftNode::AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply {",
                 "//===----------------------------------------------------------------------===//\n// 纯函数：不依赖 ReplicaServer")
# drop trailing helper comment marker
bak_apply = bak_apply.replace("auto ReplicaServer::Apply", "auto FN")
new_ae = new_ae.replace("auto RaftNode::AppendEntries", "auto FN")
bak_apply = bak_apply.replace("raft_core_.", "core_.")
bak_apply = bak_apply.replace("wal_writer_", "deps_.wal_writer")
bak_apply = bak_apply.replace("stopping_.load()", "STOPPING()")
new_ae = new_ae.replace("deps_.stopping != nullptr && deps_.stopping->load()", "STOPPING()")
# The moved version has no trailing pure-function marker; trim trailing blank lines / comments.
new_ae = new_ae.rstrip()

def toks(s):
    # strip comments and normalize whitespace
    s = re.sub(r"//[^\n]*", "", s)
    s = re.sub(r"/\*.*?\*/", "", s, flags=re.S)
    return re.sub(r"\s+", "", s)

tb, tn = toks(bak_apply), toks(new_ae)
print("Apply -> AppendEntries identical tokens:", tb == tn, "len", len(tb), len(tn))
if tb != tn:
    sm = difflib.SequenceMatcher(None, tb, tn)
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag != "equal":
            print(tag, repr(tb[max(0,i1-40):i2+40]), "=>", repr(tn[max(0,j1-40):j2+40]))

# ---- Vote ----
bak_vote = extract(bak_tcp, "auto ReplicaServer::Vote(const RequestVoteRequest &request) -> RequestVoteReply {",
                   "auto ReplicaServer::SetPeerFaults")
new_vote = extract(new_raft, "auto RaftNode::Vote(const RequestVoteRequest &request) -> RequestVoteReply {",
                   "/** Apply one AppendEntries request")
bak_vote = bak_vote.replace("auto ReplicaServer::Vote", "auto FN").replace("raft_core_.", "core_.")
new_vote = new_vote.replace("auto RaftNode::Vote", "auto FN").rstrip()
tb, tn = toks(bak_vote), toks(new_vote)
print("Vote identical tokens:", tb == tn, "len", len(tb), len(tn))
if tb != tn:
    sm = difflib.SequenceMatcher(None, tb, tn)
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag != "equal":
            print(tag, repr(tb[max(0,i1-40):i2+40]), "=>", repr(tn[max(0,j1-40):j2+40]))

# ---- BecomeFollowerLocked / StepDownLocked ----
bak_bf = extract(bak_tcp, "auto ReplicaServer::BecomeFollowerLocked(int leader_id) -> void {",
                 "auto ReplicaServer::Vote(const RequestVoteRequest")
new_bf = extract(new_raft, "void RaftNode::BecomeFollowerLocked(int leader_id) {",
                 "auto RaftNode::Vote(const RequestVoteRequest")
bak_bf = bak_bf.replace("auto ReplicaServer::BecomeFollowerLocked(int leader_id) -> void", "void FN(int leader_id)")
bak_bf = bak_bf.replace("auto ReplicaServer::StepDownLocked", "auto FN2")
new_bf = new_bf.replace("void RaftNode::BecomeFollowerLocked(int leader_id)", "void FN(int leader_id)")
new_bf = new_bf.replace("auto RaftNode::StepDownLocked", "auto FN2")
bak_bf = bak_bf.replace("raft_core_.", "core_.")
tb, tn = toks(bak_bf), toks(new_bf)
print("BecomeFollower/StepDown identical tokens:", tb == tn, "len", len(tb), len(tn))
if tb != tn:
    sm = difflib.SequenceMatcher(None, tb, tn)
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag != "equal":
            print(tag, repr(tb[max(0,i1-40):i2+40]), "=>", repr(tn[max(0,j1-40):j2+40]))
