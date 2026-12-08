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
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <utility>
#include <vector>

namespace bustub::replication {

//===----------------------------------------------------------------------===//
// 构造 / 装配
//===----------------------------------------------------------------------===//

/** S4b：默认构造，RaftNode 拥有 RaftCore（含 core_.log_）。 */
RaftNode::RaftNode() : log_(&core_.log_) {}

/** S4b：借用外部日志（S2 单测 / 显式装配）；其余 Raft 状态仍在 core_ 里。 */
RaftNode::RaftNode(LogStore &log, RaftDeps deps) : log_(&log), deps_(deps) {}

auto RaftNode::MutableCore() -> RaftCore & { return core_; }

auto RaftNode::State() -> RaftState & { return core_.raft_state_; }

auto RaftNode::State() const -> const RaftState & { return core_.raft_state_; }

auto RaftNode::Log() -> LogStore & { return *log_; }

auto RaftNode::Log() const -> const LogStore & { return *log_; }

auto RaftNode::Deps() -> RaftDeps & { return deps_; }

auto RaftNode::Deps() const -> const RaftDeps & { return deps_; }

auto RaftNode::CommitIndex() -> int {
  std::scoped_lock lock(core_.latch_);
  return core_.commit_index_;
}

auto RaftNode::LastApplied() -> int {
  std::scoped_lock lock(core_.latch_);
  return core_.last_applied_;
}

auto RaftNode::NextIndex() const -> const std::vector<int> & { return core_.next_index_; }

auto RaftNode::MatchIndex() const -> const std::vector<int> & { return core_.match_index_; }

auto RaftNode::LastAck() const -> const std::vector<std::chrono::steady_clock::time_point> & {
  return core_.last_ack_;
}

void RaftNode::SetCommitIndex(int index) { core_.commit_index_ = index; }

void RaftNode::SetLastApplied(int index) { core_.last_applied_ = index; }

void RaftNode::SetClusterSize(int size) {
  const auto n = static_cast<std::size_t>(std::max(0, size));
  const auto now = std::chrono::steady_clock::now();
  core_.next_index_.assign(n, Log().LastIndex() + 1);
  core_.match_index_.assign(n, 0);
  core_.last_ack_.assign(n, now);
}

//===----------------------------------------------------------------------===//
// 观测 / 配置 / lease（S5a：方法体自 ReplicaServer 迁入；临界区范围逐字保留）
//===----------------------------------------------------------------------===//

void RaftNode::InvalidateLeaseLocked() { core_.lease_term_ = -1; }

auto RaftNode::GetRole() -> Role {
  std::scoped_lock lock(core_.latch_);
  return core_.raft_state_.RoleValue();
}

auto RaftNode::LeaderId() -> int {
  std::scoped_lock lock(core_.latch_);
  return core_.raft_state_.LeaderId();
}

auto RaftNode::Term() -> int {
  std::scoped_lock lock(core_.latch_);
  return core_.raft_state_.CurrentTerm();
}

auto RaftNode::LogSize() -> int {
  std::scoped_lock lock(core_.latch_);
  return Log().LastIndex();
}

auto RaftNode::InMemoryLogSize() -> std::size_t {
  std::scoped_lock lock(core_.latch_);
  return Log().Size();
}

auto RaftNode::CurrentTermCommitted() -> bool {
  std::scoped_lock lock(core_.latch_);
  // R-INV-04：该标记只对"本任期的 leader"有意义。降级后即使清理路径有遗漏，
  // getter 也不能把 follower 上的过期 true 暴露给测试/调用方（它被当作读点契约）。
  return core_.raft_state_.RoleValue() == Role::LEADER && core_.current_term_committed_;
}

void RaftNode::SetClusterPorts(std::vector<int> ports) {
  std::scoped_lock lock(core_.latch_);
  core_.cluster_ports_ = std::move(ports);
  const auto now = std::chrono::steady_clock::now();
  core_.last_ack_.assign(core_.cluster_ports_.size(), now);
  core_.next_index_.assign(core_.cluster_ports_.size(), Log().LastIndex() + 1);
  core_.match_index_.assign(core_.cluster_ports_.size(), 0);
  InvalidateLeaseLocked();
  core_.election_deadline_ = now + std::chrono::milliseconds(core_.election_timeout_ms_);
}

void RaftNode::SetHeartbeatMs(int ms) {
  std::scoped_lock lock(core_.latch_);
  core_.heartbeat_ms_ = ms;
}

void RaftNode::SetElectionTimeoutMs(int ms) {
  std::scoped_lock lock(core_.latch_);
  core_.election_timeout_ms_ = ms;
}

void RaftNode::SetLeaseReadEnabled(bool enabled) {
  std::scoped_lock lock(core_.latch_);
  core_.lease_read_enabled_ = enabled;
  if (!enabled) {
    InvalidateLeaseLocked();
  }
}

void RaftNode::SetLeaseDurationMs(int ms) {
  std::scoped_lock lock(core_.latch_);
  core_.lease_duration_ms_ = std::max(1, ms);
}

void RaftNode::SetMaxClockDriftMs(int ms) {
  std::scoped_lock lock(core_.latch_);
  core_.max_clock_drift_ms_ = std::max(0, ms);
}

auto RaftNode::LeaseValid() -> bool {
  std::scoped_lock lock(core_.latch_);
  return core_.lease_read_enabled_ && core_.raft_state_.RoleValue() == Role::LEADER && core_.current_term_committed_ &&
         core_.lease_term_ == core_.raft_state_.CurrentTerm() && std::chrono::steady_clock::now() < core_.lease_expiry_;
}

auto RaftNode::PeerMatchIndex(int peer) -> int {
  std::scoped_lock lock(core_.latch_);
  if (peer < 0 || peer >= static_cast<int>(core_.match_index_.size())) {
    return 0;
  }
  return core_.match_index_[static_cast<std::size_t>(peer)];
}

auto RaftNode::PeerNextIndex(int peer) -> int {
  std::scoped_lock lock(core_.latch_);
  if (peer < 0 || peer >= static_cast<int>(core_.next_index_.size())) {
    return 0;
  }
  return core_.next_index_[static_cast<std::size_t>(peer)];
}

auto RaftNode::PeerLastAckSeconds(int peer) -> double {
  std::scoped_lock lock(core_.latch_);
  if (peer < 0 || peer >= static_cast<int>(core_.last_ack_.size())) {
    return -1;
  }
  const auto &last_ack = core_.last_ack_[static_cast<std::size_t>(peer)];
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - last_ack).count();
}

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
