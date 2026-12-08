#!/usr/bin/env python3
"""T13 / S5d：把 ReplicaServer 的 leader 循环与客户端路径方法体机械迁入 RaftNode。

纯移动原则（doc12 步骤 5d）：
  - 只改类名 / 状态前缀（raft_core_ -> core_）/ ReplicaServer 成员依赖（-> deps_ 借来的指针）；
  - 锁结构、临界区范围、错误路径、时序常量（10ms / 1ms / 2s / 10s / 3x）逐字保留；
  - ReplicaServer 保留一行转发；Raft 线程对象仍在 RaftCore（RaftNode 拥有）。

所有替换都用 assert 校验"恰好命中一次"，失败则不写任何文件。
运行：WSL python3 artifacts/ci/t13_s5d/apply_s5d.py
"""

import hashlib
import pathlib
import re
import sys

ROOT = pathlib.Path("/mnt/c/Users/Administrator/Desktop/bustub-master")
BK = pathlib.Path("/mnt/c/Users/Administrator/AppData/Local/Temp/t13_backup")

TCP_H = ROOT / "src/include/replication/tcp_transport.h"
TCP_CPP = ROOT / "src/replication/tcp_transport.cpp"
RN_H = ROOT / "src/include/replication/raft_node.h"
RN_CPP = ROOT / "src/replication/raft_node.cpp"

EXPECTED_BEFORE = {
    "src/include/replication/tcp_transport.h": "0517009418147edf0a44d554d1a9b5c6ea06dbe9386c203e071a326432a5ba50",
    "src/replication/tcp_transport.cpp": "0168321ee073b608918f1891effbcec7552aa90991870ac5a1f38a1de142d27f",
    "src/include/replication/raft_node.h": "1f60b7f2ae9abc6110cd984c35598616c819f70158b9ecfe73d69589b379adfe",
    "src/replication/raft_node.cpp": "32483746ea94c3f8c53c79fa5dd4e8ebbbfc4e9688d7d5e6f1dc0caea1db7131",
}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def read(path):
    return path.read_text(encoding="utf-8")


def patch(text, old, new, label, count=1):
    assert text.count(old) == count, f"patch {label}: expected {count} hit(s), got {text.count(old)}"
    return text.replace(old, new)


def extract(text, start, end, label):
    i = text.index(start)
    j = text.index(end, i)
    assert j > i, label
    return text[i:j]


# ---------------------------------------------------------------- 前置校验
for rel, digest in EXPECTED_BEFORE.items():
    assert sha(ROOT / rel) == digest, f"{rel} 不是 R5c_before（可能已改过）"

before_tcp_cpp = read(BK / "tcp_transport.cpp")
before_names = ["tcp_transport.h", "tcp_transport.cpp", "raft_node.h", "raft_node.cpp"]
for name in before_names:
    assert sha(BK / name) == EXPECTED_BEFORE[
        "src/include/replication/" + name if name.endswith(".h") else "src/replication/" + name
    ], f"备份 {name} 与 before 不一致"

# ---------------------------------------------------------------- 1. 抽取 7 个方法体
blocks = {}
blocks["StartRaft"] = extract(before_tcp_cpp, "void ReplicaServer::StartRaft() {", "void ReplicaServer::StopRaft() {",
                              "StartRaft")
blocks["StopRaft"] = extract(before_tcp_cpp, "void ReplicaServer::StopRaft() {", "void ReplicaServer::Shutdown() {",
                             "StopRaft")
blocks["RaftLoop"] = extract(before_tcp_cpp, "void ReplicaServer::RaftLoop() {",
                             "auto ReplicaServer::StartElection() -> bool {", "RaftLoop")
blocks["StartElection"] = extract(before_tcp_cpp, "auto ReplicaServer::StartElection() -> bool {",
                                  "void ReplicaServer::ReplicateOnce() {", "StartElection")
blocks["ReplicateOnce"] = extract(before_tcp_cpp, "void ReplicaServer::ReplicateOnce() {",
                                  "auto ReplicaServer::Propose(", "ReplicateOnce")
blocks["Propose"] = extract(before_tcp_cpp, "auto ReplicaServer::Propose(", "auto ReplicaServer::Query(",
                            "Propose")
blocks["Query"] = extract(
    before_tcp_cpp, "auto ReplicaServer::Query(",
    "// S5b：hard state 落盘方法体已迁到 RaftNode（锁内 fsync 的 E1 例外不变），Facade 只保留一行转发。", "Query")
# StartRaft + StopRaft 在源文件里是连续的两段，替换时作为整体删除，避免重复定义。
start_stop_block = extract(before_tcp_cpp, "void ReplicaServer::StartRaft() {", "void ReplicaServer::Shutdown() {",
                           "StartRaft+StopRaft")

RENAMES = {
    "StartRaft": ("void ReplicaServer::StartRaft()", "void RaftNode::StartRaft()"),
    "StopRaft": ("void ReplicaServer::StopRaft()", "void RaftNode::StopRaft()"),
    "RaftLoop": ("void ReplicaServer::RaftLoop()", "void RaftNode::RaftLoop()"),
    "StartElection": ("auto ReplicaServer::StartElection() -> bool", "auto RaftNode::StartElection() -> bool"),
    "ReplicateOnce": ("void ReplicaServer::ReplicateOnce()", "void RaftNode::ReplicateOnce()"),
    "Propose": ("auto ReplicaServer::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply",
                "auto RaftNode::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply"),
    "Query": ("auto ReplicaServer::Query(const QueryRequest &request) -> QueryReply",
              "auto RaftNode::Query(const QueryRequest &request) -> QueryReply"),
}

ID_RE = re.compile(r"(?<![A-Za-z0-9_])id_")


def xform(block, name):
    old_sig, new_sig = RENAMES[name]
    assert block.count(old_sig) == 1, f"{name} signature"
    text = block.replace(old_sig, new_sig)
    text = text.replace("raft_core_.", "core_.")
    text = text.replace("wal_writer_", "deps_.wal_writer")
    text = text.replace("state_machine_host_", "deps_.state_machine_host")
    text = text.replace("snapshot_store_", "deps_.snapshot_store")
    text = ID_RE.sub("node_id_", text)
    text = text.replace("stopping_.load()", "(deps_.stopping != nullptr && deps_.stopping->load())")
    # 统一去掉机械替换产生的多余括号：(deps_.stopping != nullptr && deps_.stopping->load()) 本身已是条件
    text = text.replace("if ((deps_.stopping != nullptr && deps_.stopping->load())) {",
                        "if (deps_.stopping != nullptr && deps_.stopping->load()) {")
    return text


moved = {name: xform(block, name) for name, block in blocks.items()}

# ---------------------------------------------------------------- 2. StartRaft / StopRaft 钩子化
moved["StartRaft"] = patch(
    moved["StartRaft"],
    "  if (tls_server_thread == this) {",
    "  if (deps_.is_server_thread && deps_.is_server_thread()) {",
    "StartRaft own-thread check")
moved["StartRaft"] = patch(
    moved["StartRaft"],
    "  // B6/T05：与 Start/Stop/Shutdown 用同一把 lifecycle_latch_ 串行化。",
    "  // B6/T05：与 Facade 的 Start/Stop/Shutdown 用同一把 lifecycle_latch_ 串行化（借用指针）。",
    "StartRaft comment")
moved["StartRaft"] = patch(
    moved["StartRaft"],
    "  std::scoped_lock lifecycle_lock(lifecycle_latch_);\n"
    "  if ((deps_.stopping != nullptr && deps_.stopping->load()) || lifecycle_ == Lifecycle::kStopping || "
    "lifecycle_ == Lifecycle::kTerminated ||\n"
    "      shutdown_done_.load()) {",
    "  std::unique_lock<std::mutex> lifecycle_lock;\n"
    "  if (deps_.lifecycle_latch != nullptr) {\n"
    "    lifecycle_lock = std::unique_lock<std::mutex>(*deps_.lifecycle_latch);\n"
    "  }\n"
    "  if ((deps_.stopping != nullptr && deps_.stopping->load()) ||\n"
    "      (deps_.raft_start_allowed && !deps_.raft_start_allowed())) {",
    "StartRaft lifecycle gate")
moved["StopRaft"] = patch(
    moved["StopRaft"],
    "  if (tls_server_thread == this) {",
    "  if (deps_.is_server_thread && deps_.is_server_thread()) {",
    "StopRaft own-thread check")
moved["StopRaft"] = patch(
    moved["StopRaft"],
    "  std::scoped_lock lifecycle_lock(lifecycle_latch_);\n  core_.raft_stop_ = true;",
    "  std::unique_lock<std::mutex> lifecycle_lock;\n"
    "  if (deps_.lifecycle_latch != nullptr) {\n"
    "    lifecycle_lock = std::unique_lock<std::mutex>(*deps_.lifecycle_latch);\n"
    "  }\n"
    "  core_.raft_stop_ = true;",
    "StopRaft lifecycle lock")

# ---------------------------------------------------------------- 3. RaftLoop 线程归属钩子
moved["RaftLoop"] = patch(
    moved["RaftLoop"],
    "  tls_server_thread = this;  // B6/T05：标记线程归属，禁止本线程回调 Stop/Shutdown（C15-6）",
    "  if (deps_.mark_server_thread) {\n"
    "    deps_.mark_server_thread();  // B6/T05：标记线程归属，禁止本线程回调 Stop/Shutdown（C15-6）\n"
    "  }",
    "RaftLoop thread marker")

# ---------------------------------------------------------------- 4. ReplicateOnce 钩子化
moved["ReplicateOnce"] = patch(
    moved["ReplicateOnce"],
    "      FillAppendEntries(core_.log_, next, &request);",
    "      if (deps_.fill_append_entries != nullptr) {\n"
    "        deps_.fill_append_entries(core_.log_, next, &request);\n"
    "      }",
    "ReplicateOnce fill entries")
moved["ReplicateOnce"] = patch(
    moved["ReplicateOnce"],
    "    const auto snapshot_started = std::chrono::steady_clock::now();\n"
    "    SendSnapshotToPeer(peer);\n"
    "    snapshot_send_latency_.Observe(\n"
    "        std::chrono::duration<double>(std::chrono::steady_clock::now() - snapshot_started).count());",
    "    const auto snapshot_started = std::chrono::steady_clock::now();\n"
    "    if (deps_.snapshot_service != nullptr) {\n"
    "      (void)deps_.snapshot_service->SendToPeer(peer);\n"
    "    }\n"
    "    if (deps_.snapshot_send_latency != nullptr) {\n"
    "      deps_.snapshot_send_latency->Observe(\n"
    "          std::chrono::duration<double>(std::chrono::steady_clock::now() - snapshot_started).count());\n"
    "    }",
    "ReplicateOnce snapshot send")

# ---------------------------------------------------------------- 5. 生成新 raft_node.cpp
new_rn_cpp = read(RN_CPP)
new_rn_cpp = patch(
    new_rn_cpp,
    "#include <filesystem>\n#include <fstream>\n#include <functional>\n#include <random>\n",
    "#include <filesystem>\n#include <fstream>\n#include <functional>\n#include <mutex>\n#include <random>\n"
    "#include <thread>\n",
    "raft_node.cpp includes std")
new_rn_cpp = patch(
    new_rn_cpp,
    '#include "replication/hard_state.h"\n',
    '#include "replication/client_messages.h"\n#include "replication/hard_state.h"\n',
    "raft_node.cpp include client_messages")

PURE_MARKER = ("//===----------------------------------------------------------------------===//\n"
               "// 纯函数：不依赖 ReplicaServer / 网络 / 线程\n"
               "//===----------------------------------------------------------------------===//")
HEADER = ("//===----------------------------------------------------------------------===//\n"
          "// leader 循环与客户端路径（S5d：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 /\n"
          "// 错误路径 / 时序常量逐字保留，只把状态前缀 raft_core_ 换成 core_、ReplicaServer\n"
          "// 成员依赖换成 deps_ 借来的指针 / 钩子；Raft 线程对象仍由本类拥有）\n"
          "//===----------------------------------------------------------------------===//\n")
section = HEADER + "\n" + "\n".join(moved[name].strip("\n") + "\n" for name in
                                    ["StartRaft", "StopRaft", "RaftLoop", "StartElection", "ReplicateOnce",
                                     "Propose", "Query"])
assert new_rn_cpp.count(PURE_MARKER) == 1
new_rn_cpp = new_rn_cpp.replace(PURE_MARKER, section + "\n" + PURE_MARKER)

# ---------------------------------------------------------------- 6. 生成新 raft_node.h
new_rn_h = read(RN_H)
new_rn_h = patch(
    new_rn_h,
    "#include <cstdint>\n#include <mutex>   // NOLINT\n#include <string>\n#include <thread>  // NOLINT\n",
    "#include <cstdint>\n#include <functional>  // NOLINT\n#include <mutex>       // NOLINT\n#include <string>\n"
    "#include <thread>  // NOLINT\n",
    "raft_node.h include functional")
new_rn_h = patch(
    new_rn_h,
    "struct SnapshotReply;\nstruct SnapshotRequest;\n",
    "struct SnapshotReply;\nstruct SnapshotRequest;\nstruct ProposeReply;\nstruct QueryReply;\nstruct QueryRequest;\n",
    "raft_node.h forward decls")
new_rn_h = patch(
    new_rn_h,
    "  const std::atomic<bool> *stopping{nullptr};\n};",
    """  const std::atomic<bool> *stopping{nullptr};

  // ---- S5d：leader 循环 / 客户端路径 / Raft 线程方法体迁入后新增的借用钩子 ----
  //
  // 与 S5b/S5c 相同的所有权约定：实现仍由 ReplicaServer（tcp_transport.cpp）拥有，
  // RaftNode 只借用；全部允许 nullptr（独立 RaftNode / 单测不装配 Facade 的语义）。
  /** 快照发送一轮的耗时（ReplicaServer 注册的 Histogram，地址稳定；ReplicateOnce 锁外观测）。 */
  Histogram *snapshot_send_latency{nullptr};
  /**
   * 组一帧 AppendEntries 的 entries（wire 侧编码预算常量仍留在 tcp_transport.cpp，不迁）；
   * ReplicateOnce 在 core_.latch_ 内组包时借用；nullptr = 不填 entries（退化为心跳）。
   */
  void (*fill_append_entries)(const LogStore &log, int from_index, AppendEntriesRequest *request){nullptr};
  /** B6/T05：Start/Stop/StartRaft/StopRaft/Shutdown 共用的生命周期互斥量（Facade 拥有）。 */
  std::mutex *lifecycle_latch{nullptr};
  /** B6/T05：当前线程是否属于本节点的后台线程（thread_local 归属标记；防 join 自己）。 */
  std::function<bool()> is_server_thread;
  /** B6/T05：RaftLoop 入口标记线程归属（等价于迁移前的 `tls_server_thread = this`）。 */
  std::function<void()> mark_server_thread;
  /**
   * B6/T05：StartRaft 的生命周期准入判断（调用方已持 lifecycle_latch_）。
   * false = 已进入 kStopping/kTerminated/shutdown_done（与迁移前的拒绝条件逐字一致）；
   * nullptr = 未装配 Facade（视为允许启动，独立 RaftNode 语义）。
   */
  std::function<bool()> raft_start_allowed;
};""",
    "RaftDeps S5d hooks")
new_rn_h = patch(
    new_rn_h,
    """ * 本阶段进度：S4b 完成状态/锁/指标所有权迁移，S5a 完成观测/配置/lease 方法体迁移，
 * S5b 完成持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复方法体迁移，
 * S5c 完成 follower 入站（Vote / AppendEntries / StepDown·BecomeFollower 降级收口）方法体迁移；
 * 其余方法体（leader 循环与客户端路径 S5d）与线程所有权仍留在 ReplicaServer，
 * 纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）
 * 不依赖成员状态，可独立单测。""",
    """ * 本阶段进度：S4b 完成状态/锁/指标所有权迁移，S5a 完成观测/配置/lease 方法体迁移，
 * S5b 完成持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复方法体迁移，
 * S5c 完成 follower 入站（Vote / AppendEntries / StepDown·BecomeFollower 降级收口）方法体迁移，
 * S5d 完成 leader 循环与客户端路径（RaftLoop / StartElection / ReplicateOnce / Propose / Query）
 * 以及 Raft 线程启停（StartRaft / StopRaft）方法体迁移：线程对象 core_.raft_thread_ 仍在本类，
 * ReplicaServer 只保留一行转发；纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）
 * 不依赖成员状态，可独立单测。""",
    "raft_node.h class progress")
new_rn_h = patch(
    new_rn_h,
    """ * 线程 / 锁约定：
 *   - core_ 里除 atomic 外的字段由 core_.latch_ 保护；当前获取点全部在 ReplicaServer
 *     方法里（本类只提供装配 / 观测接口，按 S2 语义不加锁，由调用方保证）；
 *   - 持有该锁时禁止任何 RPC、WAL fsync、StateMachineHost 调用与文件 IO。""",
    """ * 线程 / 锁约定：
 *   - core_ 里除 atomic 外的字段由 core_.latch_ 保护；S5d 之后 leader 循环 / 客户端路径 /
 *     follower 入站的获取点都在本类方法里，ReplicaServer 只剩装配、网络与一行转发；
 *   - 持有该锁时禁止任何 RPC、WAL fsync、StateMachineHost 调用与文件 IO。""",
    "raft_node.h thread comment")
new_rn_h = patch(
    new_rn_h,
    " * 不进入本结构：网络、装配、SQL、生命周期字段仍留在 ReplicaServer；S4b 只搬状态 / 锁 /\n"
    " * 指标对象，不搬方法体、不搬线程所有权（raft_thread_ 的启停仍由 ReplicaServer 调用）。",
    " * 不进入本结构：网络、装配、SQL、生命周期字段仍留在 ReplicaServer；S4b 只搬状态 / 锁 /\n"
    " * 指标对象；S5d 起 raft_thread_ 的创建 / join 也由 RaftNode 的 StartRaft/StopRaft 负责\n"
    " * （线程对象始终在本结构里，线程所有权不外移）。",
    "raft_node.h RaftCore comment")
new_rn_h = patch(
    new_rn_h,
    "  auto AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply;\n\n private:",
    """  auto AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply;

  // ===== leader 循环与客户端路径（S5d：方法体自 ReplicaServer 迁入）=====
  //
  // 公共约定与 S5a/S5b/S5c 相同：锁结构 / 临界区范围 / 错误路径 / 时序常量逐字保留；
  // ReplicaServer 保留同名方法一行转发，测试/工具的调用面与锁时序都不变。
  // Raft 线程对象 core_.raft_thread_ 仍由本类拥有：StartRaft 创建它，StopRaft 置停止标志后 join。

  /** 启动选举/心跳定时器（原 ReplicaServer::StartRaft；B6/T05 幂等 + 生命周期互斥不变）。 */
  void StartRaft();
  /** 停止选举/心跳定时器并 join raft 线程（原 ReplicaServer::StopRaft；幂等）。 */
  void StopRaft();

  /** 客户端写：只有 leader 接受；返回 index，失败时 reply 里带 leader 提示（原 ReplicaServer::Propose）。 */
  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;
  /**
   * 客户端读（ReadIndex + lease 快路径；原 ReplicaServer::Query）：
   * leader 记录当前 commit_index 作为读点，等 last_applied >= 读点 再读状态机。
   */
  auto Query(const QueryRequest &request) -> QueryReply;

 private:""",
    "raft_node.h public S5d methods")
new_rn_h = patch(
    new_rn_h,
    "  // ===== S5b：*Locked 辅助方法（调用方必须持有 core_.latch_，与迁移前 ReplicaServer 契约一致）=====",
    """  // ===== S5d：leader 循环 / 客户端路径的私有主体 =====

  /** Raft 定时器线程主体（原 ReplicaServer::RaftLoop）：10ms 轮询 / CheckQuorum / 心跳节奏逐字保留。 */
  void RaftLoop();
  /** 两阶段选举（原 ReplicaServer::StartElection）：PreVote → 正式选举 → no-op 提交。 */
  auto StartElection() -> bool;
  /**
   * leader 侧一轮复制（原 ReplicaServer::ReplicateOnce）：core_.latch_ 内组包 → 锁外逐 peer
   * RPC → 锁外 SendToPeer → 每回包重取 core_.latch_；禁止合并临界区（C15-4 第 2 条）。
   */
  void ReplicateOnce();

  // ===== S5b：*Locked 辅助方法（调用方必须持有 core_.latch_，与迁移前 ReplicaServer 契约一致）=====""",
    "raft_node.h private S5d methods")

# ---------------------------------------------------------------- 7. 生成新 tcp_transport.h
new_tcp_h = read(TCP_H)
new_tcp_h = patch(
    new_tcp_h,
    "// 本文件仍把网络服务与线程生命周期放在 ReplicaServer 这一个 Facade 里；S4a/S4b 已把\n"
    "// Raft 状态 / 唯一 Raft 锁 / Raft 指标对象搬进 RaftNode（ReplicaServer 只持引用别名\n"
    "// raft_core_），但下面几条契约在后续搬运时仍必须逐条保持（doc15 §7）。",
    "// 本文件仍把网络服务（socket/accept/worker）与 Facade 装配放在 ReplicaServer 里；S4a/S4b 已把\n"
    "// Raft 状态 / 唯一 Raft 锁 / Raft 指标对象搬进 RaftNode（ReplicaServer 只持引用别名\n"
    "// raft_core_），S5d 又把 leader 循环 / 客户端路径的方法体与 Raft 线程启停迁进 RaftNode\n"
    "// （线程对象 core_.raft_thread_ 仍由 RaftNode 拥有）；下面几条契约在后续搬运时仍必须逐条保持（doc15 §7）。",
    "tcp_transport.h top contract")
new_tcp_h = patch(
    new_tcp_h,
    "// 线程：thread_ = accept（ServeLoop）、workers_ = 每连接 worker、raft_core_.raft_thread_ =\n"
    "// RaftLoop、WalWriter::thread_ = 组提交 IO、HttpServer::thread_ = HTTP。",
    "// 线程：thread_ = accept（ServeLoop）、workers_ = 每连接 worker、raft_core_.raft_thread_ =\n"
    "// RaftNode::RaftLoop（S5d：线程创建/join 在 RaftNode::StartRaft/StopRaft，线程对象仍归 RaftNode）、\n"
    "// WalWriter::thread_ = 组提交 IO、HttpServer::thread_ = HTTP。",
    "tcp_transport.h thread list")
new_tcp_h = patch(
    new_tcp_h,
    "// 迁移动作：S4a/S4b 只做字段/所有权的机械搬迁（不得合并相邻临界区、不得改常量）；\n"
    "// 方法体迁移在 S5，S5d 之后才允许把访问前缀改成 raft_node_->。",
    "// 迁移动作：S4a/S4b 只做字段/所有权的机械搬迁（不得合并相邻临界区、不得改常量）；\n"
    "// 方法体迁移在 S5（S5a–S5d 已完成方法体 + 一行转发）；S6 才允许把 Facade 访问前缀改成 raft_node_->。",
    "tcp_transport.h migration note")
new_tcp_h = patch(
    new_tcp_h,
    "   * Stop/Shutdown 之后调用会被拒绝并记录；禁止在 raft 线程内自调用。\n   */\n  void StartRaft();",
    "   * Stop/Shutdown 之后调用会被拒绝并记录；禁止在 raft 线程内自调用。\n"
    "   * S5d：方法体在 RaftNode（线程对象归 RaftNode），这里一行转发；生命周期互斥 / 线程归属\n"
    "   * 通过 RaftDeps 借用 Facade 的 lifecycle_latch_ 与 thread_local 标记，语义不变。\n"
    "   */\n  void StartRaft();",
    "tcp_transport.h StartRaft doc")
new_tcp_h = patch(
    new_tcp_h,
    "  /** 停止选举/心跳定时器并 join raft 线程；幂等，可与 StartRaft 反复配对调用。 */\n  void StopRaft();",
    "  /** 停止选举/心跳定时器并 join raft 线程；幂等，可与 StartRaft 反复配对调用。S5d：方法体在 RaftNode，"
    "这里一行转发。 */\n  void StopRaft();",
    "tcp_transport.h StopRaft doc")
new_tcp_h = patch(
    new_tcp_h,
    "  /** 客户端写：只有 leader 接受；返回 index，失败时 reply 里带 leader 提示。 */\n"
    "  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;",
    "  /** 客户端写：只有 leader 接受；返回 index，失败时 reply 里带 leader 提示。S5d：方法体在 RaftNode，"
    "这里一行转发。 */\n  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;",
    "tcp_transport.h Propose doc")
new_tcp_h = patch(
    new_tcp_h,
    "   * leader 记录当前 commit_index 作为读点，等 `last_applied >= 读点` 再读状态机。\n   */\n"
    "  auto Query(const QueryRequest &request) -> QueryReply;",
    "   * leader 记录当前 commit_index 作为读点，等 `last_applied >= 读点` 再读状态机。\n"
    "   * S5d：方法体在 RaftNode，这里一行转发。\n   */\n"
    "  auto Query(const QueryRequest &request) -> QueryReply;",
    "tcp_transport.h Query doc")
new_tcp_h = patch(
    new_tcp_h,
    "   * 不重建（指标注册保存的是 core_ 成员的地址）。方法体仍属本类，访问前缀保持 raft_core_. 不变。\n"
    "   * 该引用别名是 S4b–S5d 的过渡态，S5e 删除（doc12 §4-R1）。",
    "   * 不重建（指标注册保存的是 core_ 成员的地址）。S5d 后 leader 循环 / 客户端路径方法体也在\n"
    "   * RaftNode，本类只保留生命周期 / 网络 / SQL / 装配方法体与一行转发；剩余 raft_core_. 引用属 S5e 范围。\n"
    "   * 该引用别名是 S4b–S5d 的过渡态，S5e 删除（doc12 §4-R1）。",
    "tcp_transport.h raft_core_ field doc")
new_tcp_h = patch(
    new_tcp_h,
    "  void RaftLoop();\n"
    "  // S5b：以下三个 *Locked 辅助方法体已迁到 RaftNode（S3 纯函数 + core_ 状态写回），\n"
    "  // ReplicaServer 保留同名一行转发；调用方仍须持有 raft_core_.latch_（同一把 mutex）。\n"
    "  void ResetElectionDeadlineLocked();\n"
    "  auto StartElection() -> bool;\n"
    "  void ReplicateOnce();\n"
    "  void AdvanceCommitLocked();\n"
    "  auto MajorityIndexLocked() -> int;",
    "  // S5d：以下三个 leader 循环方法体已迁到 RaftNode（ReplicaServer 为 friend，保留私有一行转发，\n"
    "  // S6 删除声明）；RaftLoop 由 RaftNode::StartRaft 创建的线程调用，调用面不变。\n"
    "  void RaftLoop();\n"
    "  auto StartElection() -> bool;\n"
    "  void ReplicateOnce();\n"
    "  // S5b：以下三个 *Locked 辅助方法体已迁到 RaftNode（S3 纯函数 + core_ 状态写回），\n"
    "  // ReplicaServer 保留同名一行转发；调用方仍须持有 raft_core_.latch_（同一把 mutex）。\n"
    "  void ResetElectionDeadlineLocked();\n"
    "  void AdvanceCommitLocked();\n"
    "  auto MajorityIndexLocked() -> int;",
    "tcp_transport.h private method decls")

# ---------------------------------------------------------------- 8. 生成新 tcp_transport.cpp
new_tcp_cpp = read(TCP_CPP)
new_tcp_cpp = patch(
    new_tcp_cpp,
    "  raft_node_.Deps().snapshot_service = snapshot_service_.get();\n"
    "  raft_node_.Deps().install_snapshots_total = &install_snapshots_total_;\n}",
    """  raft_node_.Deps().snapshot_service = snapshot_service_.get();
  raft_node_.Deps().install_snapshots_total = &install_snapshots_total_;

  // S5d：leader 循环 / 客户端路径 / Raft 线程方法体迁入 RaftNode 后新增的借用钩子。
  // 所有权与实现仍在本类：生命周期互斥量、线程归属 thread_local 标记（B6/T05）、wire 侧的
  // FillAppendEntries 与快照发送耗时 Histogram 都不迁移。
  raft_node_.Deps().snapshot_send_latency = &snapshot_send_latency_;
  raft_node_.Deps().fill_append_entries = &FillAppendEntries;
  raft_node_.Deps().lifecycle_latch = &lifecycle_latch_;
  raft_node_.Deps().is_server_thread = [this] { return tls_server_thread == this; };
  raft_node_.Deps().mark_server_thread = [this] {
    tls_server_thread = this;  // B6/T05：raft 线程归属标记（迁移前在 RaftLoop 第一行）
  };
  raft_node_.Deps().raft_start_allowed = [this] {
    // 调用方（RaftNode::StartRaft）已持 lifecycle_latch_：与迁移前的拒绝条件逐字一致。
    return !(lifecycle_ == Lifecycle::kStopping || lifecycle_ == Lifecycle::kTerminated || shutdown_done_.load());
  };
}""",
    "tcp_transport.cpp ctor deps wiring")

assert new_tcp_cpp.count(start_stop_block) == 1, "StartRaft/StopRaft block 不连续或已变化"
new_tcp_cpp = new_tcp_cpp.replace(start_stop_block, """// S5d：Raft 线程启停方法体已迁到 RaftNode（线程对象 core_.raft_thread_ 仍由 RaftNode 拥有），
// Facade 只保留一行转发；生命周期互斥 / 线程归属标记通过 RaftDeps 借用（B6/T05 语义不变）。
void ReplicaServer::StartRaft() { raft_node_.StartRaft(); }

void ReplicaServer::StopRaft() { raft_node_.StopRaft(); }

""")
leader_block = "".join(blocks[name] for name in
                       ["RaftLoop", "StartElection", "ReplicateOnce", "Propose", "Query"])
assert new_tcp_cpp.count(leader_block) == 1, "leader loop block 不连续或已变化"
new_tcp_cpp = new_tcp_cpp.replace(leader_block, """// S5d：leader 循环与客户端路径方法体已迁到 RaftNode；Facade 只保留一行转发，
// ServeConnection 的调用面（Propose/Query）与锁时序不变。
void ReplicaServer::RaftLoop() { raft_node_.RaftLoop(); }

auto ReplicaServer::StartElection() -> bool { return raft_node_.StartElection(); }

void ReplicaServer::ReplicateOnce() { raft_node_.ReplicateOnce(); }

auto ReplicaServer::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply {
  return raft_node_.Propose(payload, lsn);
}

auto ReplicaServer::Query(const QueryRequest &request) -> QueryReply { return raft_node_.Query(request); }

""")

# ---------------------------------------------------------------- 9. 写文件
for path, text in [(RN_CPP, new_rn_cpp), (RN_H, new_rn_h), (TCP_H, new_tcp_h), (TCP_CPP, new_tcp_cpp)]:
    path.write_text(text, encoding="utf-8")
    print(f"wrote {path} lines={text.count(chr(10))} sha={sha(path)[:16]}")

print("APPLY_OK")
