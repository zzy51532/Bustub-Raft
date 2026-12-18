//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_node.cpp
//
// Identification: src/replication/raft_node.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "replication/client_messages.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

namespace bustub::replication {

//===----------------------------------------------------------------------===//
// 构造 / 装配
//===----------------------------------------------------------------------===//

/** 默认构造：RaftNode 拥有日志 log_、全部 Raft 状态与唯一 Raft 锁 latch_。 */
RaftNode::RaftNode() : bound_log_(&log_) {}

/** S4b：借用外部日志（S2 单测 / 显式装配）；其余 Raft 状态仍是本类直接成员。 */
RaftNode::RaftNode(LogStore &log, RaftDeps deps) : bound_log_(&log), deps_(deps) {}

auto RaftNode::State() -> RaftState & { return raft_state_; }

auto RaftNode::State() const -> const RaftState & { return raft_state_; }

auto RaftNode::Log() -> LogStore & { return *bound_log_; }

auto RaftNode::Log() const -> const LogStore & { return *bound_log_; }

auto RaftNode::Deps() -> RaftDeps & { return deps_; }

auto RaftNode::Deps() const -> const RaftDeps & { return deps_; }

auto RaftNode::CommitIndex() -> int {
  std::scoped_lock lock(latch_);
  return commit_index_;
}

auto RaftNode::LastApplied() -> int {
  std::scoped_lock lock(latch_);
  return last_applied_;
}

auto RaftNode::NextIndex() const -> const std::vector<int> & { return next_index_; }

auto RaftNode::MatchIndex() const -> const std::vector<int> & { return match_index_; }

auto RaftNode::LastAck() const -> const std::vector<std::chrono::steady_clock::time_point> & { return last_ack_; }

void RaftNode::SetCommitIndex(int index) { commit_index_ = index; }

void RaftNode::SetLastApplied(int index) { last_applied_ = index; }

void RaftNode::SetClusterSize(int size) {
  const auto n = static_cast<std::size_t>(std::max(0, size));
  const auto now = MonotonicNow();
  next_index_.assign(n, Log().LastIndex() + 1);
  match_index_.assign(n, 0);
  last_ack_.assign(n, now);
}

//===----------------------------------------------------------------------===//
// 观测 / 配置 / lease（S5a：方法体自 ReplicaServer 迁入；临界区范围逐字保留）
//===----------------------------------------------------------------------===//

auto RaftNode::QuorumSize(int node_count) -> int {
  // R-INV-15：n 个节点（含自己）的多数派阈值。非正输入按"只有自己"处理，避免除零/负数。
  const int n = node_count <= 0 ? 1 : node_count;
  return n / 2 + 1;
}

auto RaftNode::HasQuorum(int acked_nodes, int node_count) -> bool { return acked_nodes >= QuorumSize(node_count); }

auto RaftNode::QuorumAckedInCurrentTermLocked(int term, const std::vector<int> &acked_ids) -> bool {
  if (raft_state_.RoleValue() != Role::LEADER || raft_state_.CurrentTerm() != term) {
    return false;
  }
  return ElectionQuorumLocked(acked_ids);
}

auto RaftNode::LeaseConfigSafeLocked() const -> bool {
  // R-INV-14：lease 的时钟安全边界。RTT 上界取心跳周期：一轮多数派心跳必须在
  // heartbeat_ms_ 内完成，否则 lease 窗口内可能已经产生新 leader。
  // 最大时钟漂移必须参与计算（否则 max_clock_drift_ms_ 是死配置）。
  if (lease_duration_ms_ < 1 || max_clock_drift_ms_ < 0 || heartbeat_ms_ < 1 || election_timeout_ms_ < 1) {
    return false;
  }
  const long long lease_budget =
      static_cast<long long>(lease_duration_ms_) + static_cast<long long>(max_clock_drift_ms_) + heartbeat_ms_;
  return lease_budget < election_timeout_ms_;
}

void RaftNode::RevalidateLeaseLocked() {
  if (lease_read_enabled_ && !LeaseConfigSafeLocked()) {
    lease_read_enabled_ = false;
    InvalidateLeaseLocked();
    Logger::Event(LogLevel::kError, "lease_reject",
                  {{"reason", "unsafe_config"},
                   {"lease_duration_ms", std::to_string(lease_duration_ms_)},
                   {"max_clock_drift_ms", std::to_string(max_clock_drift_ms_)},
                   {"heartbeat_ms", std::to_string(heartbeat_ms_)},
                   {"election_timeout_ms", std::to_string(election_timeout_ms_)}});
  }
}

void RaftNode::InvalidateLeaseLocked() {
  lease_term_ = -1;
  lease_config_revision_ = -1;
}

auto RaftNode::GetRole() -> Role {
  std::scoped_lock lock(latch_);
  return raft_state_.RoleValue();
}

auto RaftNode::LeaderId() -> int {
  std::scoped_lock lock(latch_);
  return raft_state_.LeaderId();
}

auto RaftNode::Term() -> int {
  std::scoped_lock lock(latch_);
  return raft_state_.CurrentTerm();
}

auto RaftNode::LogSize() -> int {
  std::scoped_lock lock(latch_);
  return Log().LastIndex();
}

auto RaftNode::InMemoryLogSize() -> std::size_t {
  std::scoped_lock lock(latch_);
  return Log().Size();
}

auto RaftNode::CurrentTermCommitted() -> bool {
  std::scoped_lock lock(latch_);
  // R-INV-04：该标记只对"本任期的 leader"有意义。降级后即使清理路径有遗漏，
  // getter 也不能把 follower 上的过期 true 暴露给测试/调用方（它被当作读点契约）。
  return raft_state_.RoleValue() == Role::LEADER && current_term_committed_;
}

void RaftNode::SetClusterPorts(std::vector<int> ports) {
  std::scoped_lock lock(latch_);
  if (membership_enabled_) {
    return;  // M1：成员模式的拓扑由日志/快照配置驱动，忽略静态 peers 覆盖
  }
  cluster_ports_ = std::move(ports);
  const auto now = MonotonicNow();
  last_ack_.assign(cluster_ports_.size(), now);
  next_index_.assign(cluster_ports_.size(), Log().LastIndex() + 1);
  match_index_.assign(cluster_ports_.size(), 0);
  InvalidateLeaseLocked();
  election_deadline_ = now + std::chrono::milliseconds(election_timeout_ms_);
}

void RaftNode::SetHeartbeatMs(int ms) {
  std::scoped_lock lock(latch_);
  heartbeat_ms_ = ms;
  RevalidateLeaseLocked();  // R-INV-14：心跳周期是 lease 安全边界里的 RTT 上界
}

void RaftNode::SetElectionTimeoutMs(int ms) {
  std::scoped_lock lock(latch_);
  election_timeout_ms_ = ms;
  RevalidateLeaseLocked();  // R-INV-14：选举超时变小可能让 lease 边界失效
}

void RaftNode::SetLeaseReadEnabled(bool enabled) {
  std::scoped_lock lock(latch_);
  // R-INV-14：非法 lease 配置必须拒绝开启，而不是先把开关打开再指望调用方自觉。
  // void 签名是 61 API 兼容要求；调用方用 LeaseValid() 判断是否真的生效。
  if (enabled && !LeaseConfigSafeLocked()) {
    lease_read_enabled_ = false;
    InvalidateLeaseLocked();
    Logger::Event(LogLevel::kError, "lease_reject",
                  {{"reason", "unsafe_config"},
                   {"lease_duration_ms", std::to_string(lease_duration_ms_)},
                   {"max_clock_drift_ms", std::to_string(max_clock_drift_ms_)},
                   {"heartbeat_ms", std::to_string(heartbeat_ms_)},
                   {"election_timeout_ms", std::to_string(election_timeout_ms_)}});
    return;
  }
  lease_read_enabled_ = enabled;
  if (!enabled) {
    InvalidateLeaseLocked();
  }
}

void RaftNode::SetLeaseDurationMs(int ms) {
  std::scoped_lock lock(latch_);
  lease_duration_ms_ = std::max(1, ms);
  RevalidateLeaseLocked();
}

void RaftNode::SetMaxClockDriftMs(int ms) {
  std::scoped_lock lock(latch_);
  max_clock_drift_ms_ = std::max(0, ms);
  RevalidateLeaseLocked();
}

auto RaftNode::LeaseValid() -> bool {
  std::scoped_lock lock(latch_);
  // R-INV-14：运行时再校验一次安全边界——即使装配期顺序/运行期改配置让边界失效，
  // lease 也绝不能对外报告"有效"。判定统一收敛到 LeaseValidLocked（含漂移余量）。
  return LeaseValidLocked();
}

auto RaftNode::LeaseValidLocked() const -> bool {
  // R-INV-14 + 方向一 C5：lease 到期判定必须含 max_clock_drift 安全余量。
  //
  // lease_expiry_ 是本节点单调钟口径；对端可能在真实时间 `L + drift` 后才判本 lease 结束。
  // 本节点时钟若偏慢，真实时间会比自己的读数晚 drift；把漂移加在"已用时间"上
  // （now + drift < expiry）等价于提前 drift 到期，保证真实时间内也先于任何新 leader。
  // 单调钟只会向前走（注入时钟同理），因此漂移/跳变只可能缩短 lease、不可能延长。
  if (!lease_read_enabled_ || !LeaseConfigSafeLocked()) {
    return false;
  }
  if (raft_state_.RoleValue() != Role::LEADER || !current_term_committed_) {
    return false;
  }
  if (lease_term_ != raft_state_.CurrentTerm()) {
    return false;
  }
  if (membership_enabled_) {
    // M2: reads/lease are only served in a stable simple configuration; a config
    // append/truncate or term change invalidates the lease (revision check +
    // explicit InvalidateLeaseLocked on every latest-config change).
    if (latest_config_.joint || committed_config_.joint || HasPendingConfigLocked() ||
        latest_config_.revision != lease_config_revision_ || !current_term_committed_ ||
        !latest_config_.IsVoter(node_id_)) {
      return false;
    }
  }
  const auto now = MonotonicNow();
  const auto drift = std::chrono::milliseconds(std::max(0, max_clock_drift_ms_));
  return now + drift < lease_expiry_;
}

auto RaftNode::PeerMatchIndex(int peer) -> int {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(match_index_.size())) {
    return 0;
  }
  return match_index_[static_cast<std::size_t>(peer)];
}

auto RaftNode::PeerNextIndex(int peer) -> int {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(next_index_.size())) {
    return 0;
  }
  return next_index_[static_cast<std::size_t>(peer)];
}

auto RaftNode::PeerLastAckSeconds(int peer) -> double {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(last_ack_.size())) {
    return -1;
  }
  const auto &last_ack = last_ack_[static_cast<std::size_t>(peer)];
  return std::chrono::duration<double>(MonotonicNow() - last_ack).count();
}

//===----------------------------------------------------------------------===//
// 持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复
// （S5b：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 / 错误路径逐字保留，
//   只把状态前缀换成 RaftNode 直接成员、ReplicaServer 成员依赖换成 deps_ 借来的指针）
//===----------------------------------------------------------------------===//

void RaftNode::SetNodeId(int node_id) {
  std::scoped_lock lock(latch_);
  node_id_ = node_id;
}

auto RaftNode::NodeId() -> int {
  std::scoped_lock lock(latch_);
  return node_id_;
}

auto RaftNode::MonotonicNow() const -> std::chrono::steady_clock::time_point {
  // 方向一 C5：lease / 选举 deadline / 心跳节流统一走可注入单调钟（生产 = steady_clock）。
  const auto &hooks = deps_.test_hooks;
  if (hooks.monotonic_now != nullptr) {
    return hooks.monotonic_now(hooks.monotonic_now_ctx);
  }
  return std::chrono::steady_clock::now();
}

//===----------------------------------------------------------------------===//
// S5e：Facade 去别名后的访问器 / 命令
// （ReplicaServer 删除引用别名、S6 解散过渡聚合结构后，原先直接读写 Raft 状态的内联代码与
//   快照回调收敛到本段；每个方法都是原临界区的等价封装，不引入新锁、不改变临界区范围）
//===----------------------------------------------------------------------===//

auto RaftNode::Latch() -> std::mutex & { return latch_; }

auto RaftNode::ApplyLatch() -> std::mutex & { return apply_latch_; }

auto RaftNode::ApplyMutex() -> std::mutex & { return apply_mutex_; }

auto RaftNode::ClusterSize() -> int {
  std::scoped_lock lock(latch_);
  return static_cast<int>(cluster_ports_.size());
}

auto RaftNode::PersistErrors() const -> int { return persist_errors_.load(); }

auto RaftNode::ApplyErrors() const -> int { return apply_errors_.load(); }

auto RaftNode::WalBaseIndex() const -> int { return wal_base_index_.load(); }

auto RaftNode::LeaseReads() const -> std::uint64_t { return lease_reads_total_.Value(); }

auto RaftNode::LeaseFallbacks() const -> std::uint64_t { return readindex_fallbacks_total_.Value(); }

auto RaftNode::MetricRefs() -> RaftMetricRefs {
  // Raft 指标对象常驻 RaftNode，地址稳定；注册后句柄在节点生命周期内始终有效。
  RaftMetricRefs refs;
  refs.appends_total = &appends_total_;
  refs.append_rejects_total = &append_rejects_total_;
  refs.elections_total = &elections_total_;
  refs.leader_changes_total = &leader_changes_total_;
  refs.propose_latency = &propose_latency_;
  refs.wal_compactions_total = &wal_compactions_total_;
  refs.propose_failures_total = &propose_failures_total_;
  refs.wal_append_latency = &wal_append_latency_;
  refs.lease_renewals_total = &lease_renewals_total_;
  refs.lease_reads_total = &lease_reads_total_;
  refs.readindex_fallbacks_total = &readindex_fallbacks_total_;
  refs.membership_changes_total = &membership_changes_total_;
  refs.membership_change_failures_total = &membership_change_failures_total_;
  refs.membership_capability_rejects_total = &membership_capability_rejects_total_;
  refs.persist_errors = &persist_errors_;
  return refs;
}

auto RaftNode::ClusterPorts() -> std::vector<int> {
  std::scoped_lock lock(latch_);
  // WHY 锁内复制：先复制 peer 表、释放锁后再注册，规避 registry 与 latch_ 的 ABBA（B6/LK15-01）。
  return cluster_ports_;
}

auto RaftNode::FollowerLagEntries(int peer) -> double {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(match_index_.size())) {
    return 0.0;
  }
  return static_cast<double>(log_.LastIndex() - match_index_[peer]);
}

auto RaftNode::Transport() -> RaftTransport * { return transport_; }

void RaftNode::SetTransportLocked(RaftTransport *transport) { transport_ = transport; }

//===----------------------------------------------------------------------===//
// 纯函数：不依赖 ReplicaServer / 网络 / 线程
//===----------------------------------------------------------------------===//

auto RaftNode::MajorityIndex(int node_id, int self_last_index, const std::vector<int> &match_index) -> int {
  const int n = static_cast<int>(match_index.size());
  if (n == 0) {
    // 没有 peer：自己一条日志就是多数派。
    return self_last_index;
  }
  std::vector<int> matches;
  matches.reserve(match_index.size());
  for (int peer = 0; peer < n; ++peer) {
    // 自己的进度以传入的 self_last_index 为准；match_index 里自身槽位不维护。
    matches.push_back(peer == node_id ? self_last_index : match_index[static_cast<std::size_t>(peer)]);
  }
  std::sort(matches.begin(), matches.end(), std::greater<>());
  // 降序第 n/2 个：n 个节点里有 ceil(n/2) 个 >= 它，即多数派都已复制到该下标。
  return matches[static_cast<std::size_t>(n / 2)];
}

auto RaftNode::AdvanceCommitIndex(const LogStore &log, int current_term, int candidate, CommitAdvance progress)
    -> CommitAdvance {
  // 只能提交当前任期的条目（Raft §5.4.2）：从候选下标往下找第一条当前任期的条目。
  // candidate 可能因 follower 回包 match 虚高而超过本地日志末尾，先把扫描起点夹到 LastIndex，
  // 避免 TermAt() 越界；正常输入（candidate <= LastIndex）下与 ReplicaServer 的实现等价。
  const int scan_from = std::min(candidate, log.LastIndex());
  for (int index = scan_from; index > progress.commit_index; --index) {
    if (log.TermAt(index) == current_term) {
      progress.commit_index = index;
      break;
    }
  }
  if (progress.commit_index > log.BaseIndex() && log.TermAt(progress.commit_index) == current_term) {
    progress.current_term_committed = true;
  }
  return progress;
}

auto RaftNode::ResetElectionDeadline(std::chrono::steady_clock::time_point now, int node_id, int election_timeout_ms)
    -> std::chrono::steady_clock::time_point {
  // 每个节点用不同的随机区间：某些平台上 std::random_device 会退化成常量，
  // 如果两个节点拿到同一个超时，就会一直同票分裂（Windows 上踩过）。
  static thread_local std::mt19937 rng{[] {
    std::seed_seq seed{static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count()),
                       static_cast<std::uint32_t>(std::random_device{}())};
    return std::mt19937{seed};
  }()};
  const int timeout = std::max(1, election_timeout_ms);
  const int offset = std::max(0, node_id) * 47;
  std::uniform_int_distribution<int> dist(timeout + offset, timeout * 2 + offset);
  return now + std::chrono::milliseconds(dist(rng));
}

}  // namespace bustub::replication
