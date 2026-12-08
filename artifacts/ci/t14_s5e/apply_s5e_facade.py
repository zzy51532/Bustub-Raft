#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""T14 / S5e（part 2）：删除 ReplicaServer 的 `RaftCore &raft_core_` 引用别名，
把 tcp_transport.h/.cpp 里剩余的 raft_core_ 访问全部改为 RaftNode 访问器 / 命令。

- 不移动任何已有方法体；只替换原内联临界区为等价访问器 / 命令调用。
- 所有替换都是"原文必须恰好命中 N 次"的断言式替换；任何断言失败就不写文件。
- 不改语义 / 格式 / CMake；不碰 build/ 与 snapshot_service。
"""
import io
import sys

ROOT = "C:/Users/Administrator/Desktop/bustub-master/"
H = ROOT + "src/include/replication/tcp_transport.h"
C = ROOT + "src/replication/tcp_transport.cpp"

REPLACEMENTS = []
GLOBAL = []


def rep(path, old, new, count=1):
    REPLACEMENTS.append((path, old, new, count))


def global_rep(path, old, new, count):
    GLOBAL.append((path, old, new, count))


# ================================================================ tcp_transport.h
# 文件头契约段：说明 S5e 已删除引用别名，并统一记号（下文 core_. 指 RaftNode 内部 RaftCore）。
rep(
    H,
    """// 本文件仍把网络服务（socket/accept/worker）与 Facade 装配放在 ReplicaServer 里；S4a/S4b 已把
// Raft 状态 / 唯一 Raft 锁 / Raft 指标对象搬进 RaftNode（ReplicaServer 只持引用别名
// raft_core_），S5d 又把 leader 循环 / 客户端路径的方法体与 Raft 线程启停迁进 RaftNode
// （线程对象 core_.raft_thread_ 仍由 RaftNode 拥有）；下面几条契约在后续搬运时仍必须逐条保持（doc15 §7）。
""",
    """// 本文件仍把网络服务（socket/accept/worker）与 Facade 装配放在 ReplicaServer 里；S4a/S4b 已把
// Raft 状态 / 唯一 Raft 锁 / Raft 指标对象搬进 RaftNode，S5d 又把 leader 循环 / 客户端路径的
// 方法体与 Raft 线程启停迁进 RaftNode（线程对象 core_.raft_thread_ 仍由 RaftNode 拥有），
// S5e 删除 ReplicaServer 的 RaftCore 引用别名（Facade 只经 RaftNode 的访问器 / 命令触达同一份
// 状态与锁）；下面几条契约在后续搬运时仍必须逐条保持（doc15 §7）。
//
// 记号：S5e 起 ReplicaServer 不再直接读写 RaftNode::core_，下文 `core_.` 均指 RaftNode 内部的
// RaftCore 成员（同一份状态 / 同一把 mutex；ReplicaServer 侧统一经 RaftNode::Latch() 等借用）。
""",
)

rep(
    H,
    """// 全仓只有一把保护 RaftState 的锁（raft_core_.latch_ 是 RaftNode::core_.latch_ 的引用别名，69 处获取）；字段与锁必须"同一 commit
""",
    """// 全仓只有一把保护 RaftState 的锁（RaftNode::core_.latch_；ReplicaServer 侧经 RaftNode::Latch() 借用）；字段与锁必须"同一 commit
""",
)

rep(
    H,
    """// 方法体迁移在 S5（S5a–S5d 已完成方法体 + 一行转发）；S6 才允许把 Facade 访问前缀改成 raft_node_->。
""",
    """// 方法体迁移在 S5（S5a–S5d 已完成方法体 + 一行转发）；S5e 已删除引用别名（Facade 剩余 core_ 访问
// 全部收敛为 RaftNode 访问器 / 命令）；S6 再做 Facade 定型（删私有转发声明、加 Raft() 访问器）。
""",
)

# 公有内联观测器：改走 RaftNode 同名访问器（原子 load，临界区与迁移前一致）。
rep(
    H,
    """  /** 落盘失败次数（>0 说明磁盘路径不健康）。 */
  auto PersistErrors() const -> int { return raft_core_.persist_errors_.load(); }
""",
    """  /** 落盘失败次数（>0 说明磁盘路径不健康）。S5e：取值来自 RaftNode 访问器。 */
  auto PersistErrors() const -> int { return raft_node_.PersistErrors(); }
""",
)

rep(
    H,
    """  auto LeaseReads() -> std::uint64_t { return raft_core_.lease_reads_total_.Value(); }
  auto LeaseFallbacks() -> std::uint64_t { return raft_core_.readindex_fallbacks_total_.Value(); }
""",
    """  auto LeaseReads() -> std::uint64_t { return raft_node_.LeaseReads(); }
  auto LeaseFallbacks() -> std::uint64_t { return raft_node_.LeaseFallbacks(); }
""",
)

# 字段区：删除引用别名成员（唯一实例仍在 RaftNode）；同段注释同步。
rep(
    H,
    """  /**
   * S4b 所有权迁移：RaftCore（Raft 状态 + 唯一 Raft 锁 + Raft 指标对象）的唯一实例在
   * RaftNode（`RaftNode::core_`）。本类只持 `RaftCore &raft_core_` 引用别名——同一份内存、
   * 同一把 mutex（doc15 C15-1），不存在第二份状态或第二把 Raft 锁。
   * 声明顺序：raft_node_ 必须先于 raft_core_，绑定由 NSDMI 在构造期完成；RaftNode 常驻
   * 不重建（指标注册保存的是 core_ 成员的地址）。S5d 后 leader 循环 / 客户端路径方法体也在
   * RaftNode，本类只保留生命周期 / 网络 / SQL / 装配方法体与一行转发；剩余 raft_core_. 引用属 S5e 范围。
   * 该引用别名是 S4b–S5d 的过渡态，S5e 删除（doc12 §4-R1）。
   */
  RaftNode raft_node_;
  RaftCore &raft_core_{raft_node_.MutableCore()};
""",
    """  /**
   * S4b 所有权迁移：RaftCore（Raft 状态 + 唯一 Raft 锁 + Raft 指标对象）的唯一实例在
   * RaftNode（`RaftNode::core_`）。S4b–S5d 期间本类用 `RaftCore &` 引用别名保持原访问面；
   * S5e 删除该别名（doc12 §4-R1）：本类只经 RaftNode 的访问器 / 命令访问同一份内存、同一把
   * mutex（doc15 C15-1），不存在第二份状态或第二把 Raft 锁；RaftNode 常驻不重建（指标注册
   * 保存的是 core_ 成员的地址）。本类只保留生命周期 / 网络 / SQL / 装配方法体与一行转发。
   */
  RaftNode raft_node_;
""",
)

# 已无调用者的私有 lease 辅助（其函数体是 raft_core_ 直写）：S5e 删除，等价能力由 RaftNode 负责。
rep(
    H,
    """  std::string auth_token_;
  bool fault_injection_enabled_{false};

  auto InvalidateLeaseLocked() -> void { raft_core_.lease_term_ = -1; }

  // ---- metrics ----
""",
    """  std::string auth_token_;
  bool fault_injection_enabled_{false};

  // ---- metrics ----
""",
)

# ============================================================== tcp_transport.cpp
# ---- 构造期 SnapshotContext 回调：全部收敛为 RaftNode 访问器 / 命令 ----
rep(
    C,
    """  context.last_applied = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.last_applied_;
  };
  context.term_at = [this](int index) {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.log_.BaseIndex() == index ? 0 : raft_core_.log_.TermAt(index);
  };
  context.base_index = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.log_.BaseIndex();
  };
  context.compact_raft_log = [this](int index) {
    std::scoped_lock lock(raft_core_.latch_);
    raft_core_.log_.CompactTo(index);
    return true;
  };
  context.compact_wal = [this](int index) { return CompactWal(index); };
  context.current_term = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.raft_state_.CurrentTerm();
  };
  context.node_id = [this] { return id_; };
  context.peer_count = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return static_cast<int>(raft_core_.cluster_ports_.size());
  };
  context.on_higher_term = [this](int term) -> bool {
    std::scoped_lock lock(raft_core_.latch_);
    if (term <= raft_core_.raft_state_.CurrentTerm()) {
      // 并发的另一条路径已经把 term 抬到 >= reply.term：无需重复降级，视为已处理。
      return true;
    }
    // P0-1 / B4（C4）：快照块回复里的更高 term 同样必须"抬 term = 降级"，并把 hard state
    // 的落盘结果返回给调用方；false 表示降级没落盘，发送方必须计 persist_errors 并让本轮失败。
    return StepDownLocked(term, -1);
  };
  context.on_snapshot_sent = [this](int peer, int index) {
    std::scoped_lock lock(raft_core_.latch_);
    if (peer >= 0 && peer < static_cast<int>(raft_core_.match_index_.size())) {
      raft_core_.match_index_[peer] = std::max(raft_core_.match_index_[peer], index);
      raft_core_.next_index_[peer] = std::max(raft_core_.next_index_[peer], index + 1);
      raft_core_.last_ack_[peer] = std::chrono::steady_clock::now();
    }
  };
  context.adopt_leader = [this](int term, int leader_id) {
    std::scoped_lock lock(raft_core_.latch_);
    if (term < raft_core_.raft_state_.CurrentTerm()) {
      return false;
    }
    if (term > raft_core_.raft_state_.CurrentTerm()) {
      // P0-1：更高任期统一降级（含清票、失效 lease、清 raft_core_.current_term_committed_、落盘）。
      return StepDownLocked(term, leader_id);
    }
    // 同任期认 leader：不能清票——本任期可能已经投过别人，清票会破坏 §5.2 一任期一票。
    // 但 leader 易失状态（raft_core_.current_term_committed_ / lease）必须清（R-INV-04）：
    // 否则被同 term 快照 adopt 收编后仍对外报告"本任期已提交"。
    BecomeFollowerLocked(leader_id);
    // R-SNAP-02：SnapshotService 只在 stage 起点或 term 变化时调用本回调，因此这里的
    // hard-state fsync 从"每块一次"降到"每个安装 stage ≤1 次（term 变化时再 +1）"。
    return PersistHardStateLocked();
  };
  context.last_log_index = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.log_.LastIndex();
  };
  context.install_base = [this](int index, int term) -> bool {
    // R-SNAP-03：这是安装路径里唯一可能失败的落盘步骤（LogStore::ResetToBase 是纯内存操作，
    // 不会失败）。先 Reset WAL（可能阻塞，必须在 raft_core_.latch_ 之外），成功之后才推进内存 base；
    // 失败时 raft_core_.log_/commit/persisted/last_applied/wal_base 全部保持原值（等价于回滚内存 base），
    // 由 SnapshotService 报 reply.success=false 并让上层重试。
    if (wal_writer_ != nullptr && !wal_writer_->ResetAtBase(index, {}, nullptr)) {
      raft_core_.persist_errors_++;
      Logger::Event(LogLevel::kError, "install_fail",
                    {{"stage", "wal_reset"}, {"index", std::to_string(index)}});
      return false;
    }
    std::scoped_lock lock(raft_core_.latch_);
    // 安装快照：base 必须推进到快照下标（能走到这里说明快照比本地日志新，见 InstallChunk 的前置检查）。
    raft_core_.log_.ResetToBase(index, term);
    // R-SNAP-01：提交点/应用点只允许前进。调用方（ReplicaServer::InstallSnapshotChunk）已持
    // raft_core_.apply_latch_，正常不会有更旧的 ACK 在途；这里仍按"只在 index > 当前值时设置"收口，
    // 杜绝任何路径把 raft_core_.commit_index_/raft_core_.last_applied_ 写回退（回退会让 ApplyCommitted 重复 apply）。
    raft_core_.commit_index_ = std::max(raft_core_.commit_index_, index);
    raft_core_.persisted_index_ = std::max(raft_core_.persisted_index_, index);
    raft_core_.last_applied_ = std::max(raft_core_.last_applied_, index);
    raft_core_.wal_base_index_ = std::max(raft_core_.wal_base_index_.load(), index);
    return true;
  };
""",
    """  context.last_applied = [this] { return raft_node_.LastApplied(); };
  context.term_at = [this](int index) { return raft_node_.SnapshotTermAt(index); };
  context.base_index = [this] { return raft_node_.SnapshotBaseIndex(); };
  context.compact_raft_log = [this](int index) {
    // 回调契约恒返回 true（与迁移前一致）；真正的 CompactTo 在 RaftNode 的锁内完成。
    raft_node_.CompactRaftLog(index);
    return true;
  };
  context.compact_wal = [this](int index) { return CompactWal(index); };
  context.current_term = [this] { return raft_node_.Term(); };
  context.node_id = [this] { return id_; };
  context.peer_count = [this] { return raft_node_.ClusterSize(); };
  context.on_higher_term = [this](int term) -> bool { return raft_node_.OnHigherTerm(term); };
  context.on_snapshot_sent = [this](int peer, int index) { raft_node_.OnSnapshotSent(peer, index); };
  context.adopt_leader = [this](int term, int leader_id) { return raft_node_.AdoptLeader(term, leader_id); };
  context.last_log_index = [this] { return raft_node_.LogSize(); };
  context.install_base = [this](int index, int term) -> bool { return raft_node_.InstallBase(index, term); };
""",
)

# SnapshotMetrics 借用同一份 persist_errors 原子计数（地址稳定）。
rep(
    C,
    """  snapshot_metrics.persist_errors = &raft_core_.persist_errors_;
""",
    """  snapshot_metrics.persist_errors = raft_node_.MetricRefs().persist_errors;
""",
)

# ---- 装配 setter：锁对象改借 RaftNode::Latch()（临界区范围不变，deps 同步仍在锁内）----
rep(
    C,
    """  std::scoped_lock lock(raft_core_.latch_);
  snapshot_store_ = snapshot_store;
""",
    """  std::scoped_lock lock(raft_node_.Latch());
  snapshot_store_ = snapshot_store;
""",
)

rep(
    C,
    """  std::scoped_lock lock(raft_core_.latch_);
  state_machine_host_ = std::make_unique<StateMachineHost>(state_machine);
""",
    """  std::scoped_lock lock(raft_node_.Latch());
  state_machine_host_ = std::make_unique<StateMachineHost>(state_machine);
""",
)

# ---- SQL 准入：同一次临界区内读 (term, leaderId, role)（原组合的原子性不变）----
rep(
    C,
    """  {
    std::scoped_lock lock(raft_core_.latch_);
    reply.term = raft_core_.raft_state_.CurrentTerm();
    reply.leader_id = raft_core_.raft_state_.LeaderId();
    if (raft_core_.raft_state_.RoleValue() != Role::LEADER && !request.allow_follower_read) {
      reply.not_leader = true;
      return reply;
    }
  }
""",
    """  {
    std::scoped_lock lock(raft_node_.Latch());
    const auto &state = raft_node_.State();
    reply.term = state.CurrentTerm();
    reply.leader_id = state.LeaderId();
    if (state.RoleValue() != Role::LEADER && !request.allow_follower_read) {
      reply.not_leader = true;
      return reply;
    }
  }
""",
)

# ---- 分块安装：全程持 apply_latch_（R-SNAP-01 锁序逐字保留）----
rep(
    C,
    """  std::scoped_lock apply_lock(raft_core_.apply_latch_);
  return snapshot_service_->InstallChunk(request);
""",
    """  std::scoped_lock apply_lock(raft_node_.ApplyLatch());
  return snapshot_service_->InstallChunk(request);
""",
)

# ---- SetMetrics：指标指针改走 MetricRefs()（注册的仍是同一对象、同一地址）----
rep(
    C,
    """  const std::string node_label = "node=\\"" + std::to_string(id_) + "\\"";
  metrics_->RegisterGauge("raft_term", node_label, [this] { return static_cast<double>(Term()); });
""",
    """  const std::string node_label = "node=\\"" + std::to_string(id_) + "\\"";
  // S5e：Raft 指标对象的借用视图（地址与迁移前 `&raft_core_.xxx_` 相同；RaftCore 常驻不重建）。
  const auto raft_metrics = raft_node_.MetricRefs();
  metrics_->RegisterGauge("raft_term", node_label, [this] { return static_cast<double>(Term()); });
""",
)

for field in (
    "appends_total",
    "append_rejects_total",
    "elections_total",
    "leader_changes_total",
    "propose_latency",
    "wal_compactions_total",
    "propose_failures_total",
    "wal_append_latency",
    "lease_renewals_total",
    "lease_reads_total",
    "readindex_fallbacks_total",
):
    rep(C, "&raft_core_.%s_" % field, "raft_metrics.%s" % field, 1)

rep(
    C,
    """  metrics_->RegisterGauge("raft_wal_base_index", node_label,
                          [this] { return static_cast<double>(raft_core_.wal_base_index_.load()); });
""",
    """  metrics_->RegisterGauge("raft_wal_base_index", node_label,
                          [this] { return static_cast<double>(raft_node_.WalBaseIndex()); });
""",
)

rep(
    C,
    """  metrics_->RegisterGauge("raft_persist_errors", node_label,
                          [this] { return static_cast<double>(raft_core_.persist_errors_.load()); });
""",
    """  metrics_->RegisterGauge("raft_persist_errors", node_label,
                          [this] { return static_cast<double>(raft_node_.PersistErrors()); });
""",
)

rep(
    C,
    """  // 出站 RPC：按类型统计 calls/errors/latency（Prometheus label type）。
  if (auto *rpc_metrics = raft_core_.transport_ == nullptr ? nullptr : raft_core_.transport_->RpcMetrics(); rpc_metrics != nullptr) {
""",
    """  // 出站 RPC：按类型统计 calls/errors/latency（Prometheus label type）。
  RaftTransport *raft_transport = raft_node_.Transport();
  if (auto *rpc_metrics = raft_transport == nullptr ? nullptr : raft_transport->RpcMetrics();
      rpc_metrics != nullptr) {
""",
)

rep(
    C,
    """  std::vector<int> cluster_ports;
  {
    std::scoped_lock lock(raft_core_.latch_);
    cluster_ports = raft_core_.cluster_ports_;
  }
""",
    """  const std::vector<int> cluster_ports = raft_node_.ClusterPorts();
""",
)

rep(
    C,
    """    metrics_->RegisterGauge("raft_follower_lag_entries", labels, [this, peer] {
      std::scoped_lock lock(raft_core_.latch_);
      if (peer < 0 || peer >= static_cast<int>(raft_core_.match_index_.size())) {
        return 0.0;
      }
      return static_cast<double>(raft_core_.log_.LastIndex() - raft_core_.match_index_[peer]);
    });
""",
    """    metrics_->RegisterGauge("raft_follower_lag_entries", labels,
                            [this, peer] { return raft_node_.FollowerLagEntries(peer); });
""",
)

# ---- SetTransport / SetAuthToken：同一临界区，锁对象改借 RaftNode::Latch() ----
rep(
    C,
    """  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.transport_ = transport;
""",
    """  std::scoped_lock lock(raft_node_.Latch());
  raft_node_.SetTransportLocked(transport);  // 调用方持 Latch（与原临界区一致）
""",
)

rep(
    C,
    """  std::scoped_lock lock(raft_core_.latch_);
  auth_token_ = std::move(token);
""",
    """  std::scoped_lock lock(raft_node_.Latch());
  auth_token_ = std::move(token);
""",
)

# ---- SetPeerFaults：transport 改走 RaftNode::Transport() ----
rep(
    C,
    """  PeerFaultsReply reply;
  if (raft_core_.transport_ == nullptr || !fault_injection_enabled_) {
    return reply;  // 默认关闭：远程故障注入必须显式 --allow-fault-rpc
  }
  NetworkFaults faults;
  faults.partition = request.partition;
  faults.drop_every_nth = request.drop_every_nth;
  faults.delay_ms = request.delay_ms;
  raft_core_.transport_->SetNetworkFaults(request.peer, faults);
  reply.success = true;
  reply.dropped = raft_core_.transport_->DroppedCount();
""",
    """  PeerFaultsReply reply;
  auto *transport = raft_node_.Transport();
  if (transport == nullptr || !fault_injection_enabled_) {
    return reply;  // 默认关闭：远程故障注入必须显式 --allow-fault-rpc
  }
  NetworkFaults faults;
  faults.partition = request.partition;
  faults.drop_every_nth = request.drop_every_nth;
  faults.delay_ms = request.delay_ms;
  transport->SetNetworkFaults(request.peer, faults);
  reply.success = true;
  reply.dropped = transport->DroppedCount();
""",
)

# ---- Stats：同一次临界区内读 (leaderId, role) ----
rep(
    C,
    """  {
    std::scoped_lock lock(raft_core_.latch_);
    stats.leader_id = raft_core_.raft_state_.LeaderId();
    stats.role = static_cast<int>(raft_core_.raft_state_.RoleValue());
  }
""",
    """  {
    std::scoped_lock lock(raft_node_.Latch());
    const auto &state = raft_node_.State();
    stats.leader_id = state.LeaderId();
    stats.role = static_cast<int>(state.RoleValue());
  }
""",
)

# ---- ServeConnection：auth token 复制仍在同一把锁内 ----
rep(
    C,
    """    std::scoped_lock lock(raft_core_.latch_);
    required_token = auth_token_;
""",
    """    std::scoped_lock lock(raft_node_.Latch());
    required_token = auth_token_;
""",
)

# ===== 收尾：剩余 raft_core_ 只可能是注释里的历史记号，统一替换为 core_ =====
# （代码访问已全部改为访问器 / 命令；此处只做注释记号归一，保持文本行结构不变）
global_rep(H, "raft_core_", "core_", 59)
global_rep(C, "raft_core_", "core_", 25)


def main():
    data = {}
    for path in (H, C):
        with io.open(path, "r", encoding="utf-8", newline="") as f:
            data[path] = f.read()
    for path, old, new, count in REPLACEMENTS:
        hits = data[path].count(old)
        if hits != count:
            sys.stderr.write("FAIL %s: expected %d hits, got %d for anchor:\n%s\n" % (path, count, hits, old[:500]))
            return 1
        data[path] = data[path].replace(old, new, count)
    for path, old, new, count in GLOBAL:
        hits = data[path].count(old)
        if hits != count:
            sys.stderr.write("FAIL(global) %s: expected %d hits, got %d for %r\n" % (path, count, hits, old))
            return 1
        data[path] = data[path].replace(old, new, count)
    for path in (H, C):
        with io.open(path, "w", encoding="utf-8", newline="") as f:
            f.write(data[path])
        sys.stderr.write("WROTE %s\n" % path)
    sys.stderr.write("APPLY_S5E_FACADE_OK\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
