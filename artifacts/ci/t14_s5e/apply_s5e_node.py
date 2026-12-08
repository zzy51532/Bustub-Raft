#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""T14 / S5e（part 1）：RaftNode 新增"访问器 / 命令"、删除 MutableCore。

所有替换都是"原文必须恰好命中 N 次"的断言式替换；任何断言失败就不写文件。
不移动任何已有方法体、不改 CMake、不碰 build/ 与 snapshot_service。
"""
import io
import sys

ROOT = "C:/Users/Administrator/Desktop/bustub-master/"
H = ROOT + "src/include/replication/raft_node.h"
C = ROOT + "src/replication/raft_node.cpp"

REPLACEMENTS = []


def rep(path, old, new, count=1):
    REPLACEMENTS.append((path, old, new, count))


# ---------------------------------------------------------------- raft_node.h
rep(
    H,
    """struct CommitAdvance {
  int commit_index{0};
  bool current_term_committed{false};
};

/**
 * Raft 状态集合：Raft 状态 / 唯一 Raft 锁 / Raft 指标对象的唯一宿主。
""",
    """struct CommitAdvance {
  int commit_index{0};
  bool current_term_committed{false};
};

/**
 * S5e：Raft 指标对象的借用视图。
 *
 * RaftCore 常驻 RaftNode（不重建），这些 Counter / Histogram 的地址稳定；ReplicaServer::SetMetrics
 * 与构造期的 SnapshotMetrics 直接用这里的指针注册，注册的仍是原来 `&raft_core_.xxx_` 的同一对象。
 */
struct RaftMetricRefs {
  Counter *appends_total{nullptr};
  Counter *append_rejects_total{nullptr};
  Counter *elections_total{nullptr};
  Counter *leader_changes_total{nullptr};
  Histogram *propose_latency{nullptr};
  Counter *wal_compactions_total{nullptr};
  Counter *propose_failures_total{nullptr};
  Histogram *wal_append_latency{nullptr};
  Counter *lease_renewals_total{nullptr};
  Counter *lease_reads_total{nullptr};
  Counter *readindex_fallbacks_total{nullptr};
  std::atomic<int> *persist_errors{nullptr};
};

/**
 * Raft 状态集合：Raft 状态 / 唯一 Raft 锁 / Raft 指标对象的唯一宿主。
""",
)

rep(
    H,
    """ *   - S4b：定义与实例都搬进 RaftNode（`RaftNode::core_`），ReplicaServer 只持
 *     `RaftCore &raft_core_` 引用别名绑定它——全仓仍然只有一份状态、一支互斥量对象。
""",
    """ *   - S4b：定义与实例都搬进 RaftNode（`RaftNode::core_`），ReplicaServer 以引用别名保持原访问面
 *     ——全仓仍然只有一份状态、一支互斥量对象；
 *   - S5e：删除 ReplicaServer 的引用别名，Facade 只经 RaftNode 的访问器 / 命令访问同一份状态与锁。
""",
)

rep(
    H,
    """ * S4b 起本类拥有 `RaftCore core_`：Raft 状态集合、唯一 Raft 锁（core_.latch_）与 Raft
 * 指标对象都在这里。ReplicaServer 以 `RaftNode raft_node_;` 持有本类，并通过
 * `RaftCore &raft_core_` 引用别名访问同一份内存与同一把 mutex——不存在第二份状态、
 * 第二把 Raft 锁（doc15 C15-1）。
""",
    """ * S4b 起本类拥有 `RaftCore core_`：Raft 状态集合、唯一 Raft 锁（core_.latch_）与 Raft
 * 指标对象都在这里。ReplicaServer 以 `RaftNode raft_node_;` 持有本类；S5e 起 Facade 不再
 * 持有引用别名，只经本类的访问器 / 命令访问同一份内存与同一把 mutex——不存在第二份状态、
 * 第二把 Raft 锁（doc15 C15-1）。
""",
)

rep(
    H,
    """ * 以及 Raft 线程启停（StartRaft / StopRaft）方法体迁移：线程对象 core_.raft_thread_ 仍在本类，
 * ReplicaServer 只保留一行转发；纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）
 * 不依赖成员状态，可独立单测。
""",
    """ * 以及 Raft 线程启停（StartRaft / StopRaft）方法体迁移：线程对象 core_.raft_thread_ 仍在本类，
 * ReplicaServer 只保留一行转发；S5e 删除 ReplicaServer 的 `RaftCore &raft_core_` 引用别名，
 * Facade 侧剩余的 core_ 访问全部收敛为本类的访问器 / 命令（不移动任何方法体）。
 * 纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）不依赖成员状态，可独立单测。
""",
)

rep(
    H,
    """ *   - core_ 里除 atomic 外的字段由 core_.latch_ 保护；S5d 之后 leader 循环 / 客户端路径 /
 *     follower 入站的获取点都在本类方法里，ReplicaServer 只剩装配、网络与一行转发；
""",
    """ *   - core_ 里除 atomic 外的字段由 core_.latch_ 保护；S5d 之后 leader 循环 / 客户端路径 /
 *     follower 入站的获取点都在本类方法里，S5e 之后 Facade 也只在装配 / SQL / 指标路径经
 *     访问器 / 命令进入同一把锁；ReplicaServer 只剩装配、网络与一行转发；
""",
)

rep(
    H,
    """  auto Query(const QueryRequest &request) -> QueryReply;

 private:
  /** S4b 装配点：ReplicaServer 通过引用别名绑定这里返回的同一份 RaftCore（S4b–S5d 过渡态）。 */
  friend class ReplicaServer;

  /** 返回本节点唯一的 RaftCore；仅供 ReplicaServer 在构造期绑定 `RaftCore &raft_core_`。 */
  auto MutableCore() -> RaftCore &;

  /** lease 失效（调用方必须持有 core_.latch_）：lease_term_ = -1，与 ReplicaServer 原实现同义。 */
""",
    """  auto Query(const QueryRequest &request) -> QueryReply;

  // ===== S5e：Facade 去别名后的访问器 / 命令（不移动方法体，只封装原有临界区）=====
  //
  // 背景：S4b–S5d 期间 ReplicaServer 用 `RaftCore &raft_core_` 引用别名直接读写 core_；
  // S5e 删除该别名后，Facade 只允许经下列方法触达同一份状态 / 同一把锁。所有方法都是原
  // 内联代码的等价封装：访问器自取 core_.latch_（临界区范围与原实现一致，调用方不得持锁），
  // 命令自取对应锁并完成一次状态变更；带 *Locked 后缀的命令要求调用方已持 Latch() / ApplyLatch()。
  // 禁止借这些方法改写锁序、合并临界区，或绕过命令直接访问 core_ 私有字段。

  /** 唯一 Raft 锁借用访问器（原 raft_core_.latch_ 的临界区）。 */
  auto Latch() -> std::mutex &;
  /** apply_latch_ 借用访问器（原 raft_core_.apply_latch_ 的临界区；分块安装全程持锁）。 */
  auto ApplyLatch() -> std::mutex &;

  /** 原 SnapshotContext::term_at 回调：base 下标返回 0，否则返回该下标日志 term（锁内）。 */
  auto SnapshotTermAt(int index) -> int;
  /** 原 SnapshotContext::base_index 回调（锁内）。 */
  auto SnapshotBaseIndex() -> int;
  /** 原 SnapshotContext::compact_raft_log 回调：锁内 CompactTo（回调本身恒返回 true）。 */
  void CompactRaftLog(int index);
  /** 原 SnapshotContext::peer_count 回调（锁内读 cluster_ports_ 大小）。 */
  auto ClusterSize() -> int;
  /** 原 SnapshotContext::on_higher_term 回调：锁内比较 term，更高则统一降级并落盘。 */
  auto OnHigherTerm(int term) -> bool;
  /** 原 SnapshotContext::on_snapshot_sent 回调：锁内推进 peer 的 match/next/last_ack。 */
  void OnSnapshotSent(int peer, int index);
  /** 原 SnapshotContext::adopt_leader 回调：锁内按 term 关系降级 / 认 leader 并落盘 hard state。 */
  auto AdoptLeader(int term, int leader_id) -> bool;
  /** 原 SnapshotContext::install_base 回调：WAL reset（锁外）成功后锁内推进 base/commit/applied。 */
  auto InstallBase(int index, int term) -> bool;

  /** 落盘失败次数（原 `raft_core_.persist_errors_.load()`；原子 load，不加锁）。 */
  auto PersistErrors() const -> int;
  /** WAL 已回收到下标（原 `raft_core_.wal_base_index_.load()`；原子 load，不加锁）。 */
  auto WalBaseIndex() const -> int;
  /** lease 读次数（原 `raft_core_.lease_reads_total_.Value()`；原子 load，不加锁）。 */
  auto LeaseReads() const -> std::uint64_t;
  /** ReadIndex 回退次数（原 `raft_core_.readindex_fallbacks_total_.Value()`；不加锁）。 */
  auto LeaseFallbacks() const -> std::uint64_t;
  /** 指标对象借用视图（地址稳定；SetMetrics / SnapshotMetrics 注册用）。 */
  auto MetricRefs() -> RaftMetricRefs;
  /** 集群端口表副本（原 SetMetrics 在锁内复制 cluster_ports_；锁内拷贝后返回）。 */
  auto ClusterPorts() -> std::vector<int>;
  /** peer 落后条目数（原 raft_follower_lag_entries gauge 的临界区；越界返回 0）。 */
  auto FollowerLagEntries(int peer) -> double;
  /** 出站 transport（装配期读取；与原 raft_core_.transport_ 读取一样不加锁）。 */
  auto Transport() -> RaftTransport *;
  /** 装配命令：写入出站 transport（调用方必须持有 Latch()；原 SetTransport 的临界区不变）。 */
  void SetTransportLocked(RaftTransport *transport);

 private:
  /**
   * S5e：ReplicaServer 仍通过一行转发调用本类的 private 方法（RaftLoop / StartElection /
   * ReplicateOnce / *Locked 辅助等，S6 才删这些转发声明），因此保留 friend；但 Facade 不再
   * 允许借 friend 直接读写 core_ 字段（访问一律走上面的访问器 / 命令）。
   */
  friend class ReplicaServer;

  /** lease 失效（调用方必须持有 core_.latch_）：lease_term_ = -1，与 ReplicaServer 原实现同义。 */
""",
)

# -------------------------------------------------------------- raft_node.cpp
rep(
    C,
    """auto RaftNode::MutableCore() -> RaftCore & { return core_; }

auto RaftNode::State() -> RaftState & { return core_.raft_state_; }
""",
    """auto RaftNode::State() -> RaftState & { return core_.raft_state_; }
""",
)

rep(
    C,
    """  reply.found = deps_.state_machine_host->Query(request.key, &reply.value);
  reply.success = true;
  return reply;
}

//===----------------------------------------------------------------------===//
// 纯函数：不依赖 ReplicaServer / 网络 / 线程
""",
    """  reply.found = deps_.state_machine_host->Query(request.key, &reply.value);
  reply.success = true;
  return reply;
}

//===----------------------------------------------------------------------===//
// S5e：Facade 去别名后的访问器 / 命令
// （ReplicaServer 删除 `RaftCore &raft_core_` 后，原先直接读写 core_ 的内联代码与快照回调
//   收敛到本段；每个方法都是原临界区的等价封装，不引入新锁、不改变临界区范围）
//===----------------------------------------------------------------------===//

auto RaftNode::Latch() -> std::mutex & { return core_.latch_; }

auto RaftNode::ApplyLatch() -> std::mutex & { return core_.apply_latch_; }

auto RaftNode::SnapshotTermAt(int index) -> int {
  std::scoped_lock lock(core_.latch_);
  // 快照 base 下标没有对应的日志条目，按原 SnapshotContext::term_at 回调约定返回 0。
  return core_.log_.BaseIndex() == index ? 0 : core_.log_.TermAt(index);
}

auto RaftNode::SnapshotBaseIndex() -> int {
  std::scoped_lock lock(core_.latch_);
  return core_.log_.BaseIndex();
}

void RaftNode::CompactRaftLog(int index) {
  std::scoped_lock lock(core_.latch_);
  core_.log_.CompactTo(index);
}

auto RaftNode::ClusterSize() -> int {
  std::scoped_lock lock(core_.latch_);
  return static_cast<int>(core_.cluster_ports_.size());
}

auto RaftNode::OnHigherTerm(int term) -> bool {
  std::scoped_lock lock(core_.latch_);
  if (term <= core_.raft_state_.CurrentTerm()) {
    // 并发的另一条路径已经把 term 抬到 >= reply.term：无需重复降级，视为已处理。
    return true;
  }
  // P0-1 / B4（C4）：快照块回复里的更高 term 同样必须"抬 term = 降级"，并把 hard state
  // 的落盘结果返回给调用方；false 表示降级没落盘，发送方必须计 persist_errors 并让本轮失败。
  return StepDownLocked(term, -1);
}

void RaftNode::OnSnapshotSent(int peer, int index) {
  std::scoped_lock lock(core_.latch_);
  if (peer >= 0 && peer < static_cast<int>(core_.match_index_.size())) {
    core_.match_index_[peer] = std::max(core_.match_index_[peer], index);
    core_.next_index_[peer] = std::max(core_.next_index_[peer], index + 1);
    core_.last_ack_[peer] = std::chrono::steady_clock::now();
  }
}

auto RaftNode::AdoptLeader(int term, int leader_id) -> bool {
  std::scoped_lock lock(core_.latch_);
  if (term < core_.raft_state_.CurrentTerm()) {
    return false;
  }
  if (term > core_.raft_state_.CurrentTerm()) {
    // P0-1：更高任期统一降级（含清票、失效 lease、清 current_term_committed_、落盘）。
    return StepDownLocked(term, leader_id);
  }
  // 同任期认 leader：不能清票——本任期可能已经投过别人，清票会破坏 §5.2 一任期一票。
  // 但 leader 易失状态（current_term_committed_ / lease）必须清（R-INV-04）：
  // 否则被同 term 快照 adopt 收编后仍对外报告"本任期已提交"。
  BecomeFollowerLocked(leader_id);
  // R-SNAP-02：SnapshotService 只在 stage 起点或 term 变化时调用本回调，因此这里的
  // hard-state fsync 从"每块一次"降到"每个安装 stage ≤1 次（term 变化时再 +1）"。
  return PersistHardStateLocked();
}

auto RaftNode::InstallBase(int index, int term) -> bool {
  // R-SNAP-03：这是安装路径里唯一可能失败的落盘步骤（LogStore::ResetToBase 是纯内存操作，
  // 不会失败）。先 Reset WAL（可能阻塞，必须在 core_.latch_ 之外），成功之后才推进内存 base；
  // 失败时 core_.log_/commit/persisted/last_applied/wal_base 全部保持原值（等价于回滚内存 base），
  // 由 SnapshotService 报 reply.success=false 并让上层重试。
  if (deps_.wal_writer != nullptr && !deps_.wal_writer->ResetAtBase(index, {}, nullptr)) {
    core_.persist_errors_++;
    Logger::Event(LogLevel::kError, "install_fail", {{"stage", "wal_reset"}, {"index", std::to_string(index)}});
    return false;
  }
  std::scoped_lock lock(core_.latch_);
  // 安装快照：base 必须推进到快照下标（能走到这里说明快照比本地日志新，见 InstallChunk 的前置检查）。
  core_.log_.ResetToBase(index, term);
  // R-SNAP-01：提交点/应用点只允许前进。调用方（ReplicaServer::InstallSnapshotChunk）已持
  // core_.apply_latch_，正常不会有更旧的 ACK 在途；这里仍按"只在 index > 当前值时设置"收口，
  // 杜绝任何路径把 core_.commit_index_/core_.last_applied_ 写回退（回退会让 ApplyCommitted 重复 apply）。
  core_.commit_index_ = std::max(core_.commit_index_, index);
  core_.persisted_index_ = std::max(core_.persisted_index_, index);
  core_.last_applied_ = std::max(core_.last_applied_, index);
  core_.wal_base_index_ = std::max(core_.wal_base_index_.load(), index);
  return true;
}

auto RaftNode::PersistErrors() const -> int { return core_.persist_errors_.load(); }

auto RaftNode::WalBaseIndex() const -> int { return core_.wal_base_index_.load(); }

auto RaftNode::LeaseReads() const -> std::uint64_t { return core_.lease_reads_total_.Value(); }

auto RaftNode::LeaseFallbacks() const -> std::uint64_t { return core_.readindex_fallbacks_total_.Value(); }

auto RaftNode::MetricRefs() -> RaftMetricRefs {
  // RaftCore 常驻，指标对象地址稳定；与迁移前 `&raft_core_.xxx_` 注册的是同一对象、同一地址。
  RaftMetricRefs refs;
  refs.appends_total = &core_.appends_total_;
  refs.append_rejects_total = &core_.append_rejects_total_;
  refs.elections_total = &core_.elections_total_;
  refs.leader_changes_total = &core_.leader_changes_total_;
  refs.propose_latency = &core_.propose_latency_;
  refs.wal_compactions_total = &core_.wal_compactions_total_;
  refs.propose_failures_total = &core_.propose_failures_total_;
  refs.wal_append_latency = &core_.wal_append_latency_;
  refs.lease_renewals_total = &core_.lease_renewals_total_;
  refs.lease_reads_total = &core_.lease_reads_total_;
  refs.readindex_fallbacks_total = &core_.readindex_fallbacks_total_;
  refs.persist_errors = &core_.persist_errors_;
  return refs;
}

auto RaftNode::ClusterPorts() -> std::vector<int> {
  std::scoped_lock lock(core_.latch_);
  // 与原 SetMetrics 一致：先在锁内把 peer 表复制成局部量，释放锁后再注册（B6/LK15-01 ABBA 规避）。
  return core_.cluster_ports_;
}

auto RaftNode::FollowerLagEntries(int peer) -> double {
  std::scoped_lock lock(core_.latch_);
  if (peer < 0 || peer >= static_cast<int>(core_.match_index_.size())) {
    return 0.0;
  }
  return static_cast<double>(core_.log_.LastIndex() - core_.match_index_[peer]);
}

auto RaftNode::Transport() -> RaftTransport * { return core_.transport_; }

void RaftNode::SetTransportLocked(RaftTransport *transport) { core_.transport_ = transport; }

//===----------------------------------------------------------------------===//
// 纯函数：不依赖 ReplicaServer / 网络 / 线程
""",
)


def main():
    data = {}
    for path in (H, C):
        with io.open(path, "r", encoding="utf-8", newline="") as f:
            data[path] = f.read()
    for path, old, new, count in REPLACEMENTS:
        hits = data[path].count(old)
        if hits != count:
            sys.stderr.write("FAIL %s: expected %d hits, got %d for anchor:\n%s\n" % (path, count, hits, old[:400]))
            return 1
        data[path] = data[path].replace(old, new, count)
    for path in (H, C):
        with io.open(path, "w", encoding="utf-8", newline="") as f:
            f.write(data[path])
        sys.stderr.write("WROTE %s\n" % path)
    sys.stderr.write("APPLY_S5E_NODE_OK\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
