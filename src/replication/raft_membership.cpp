//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_membership.cpp
//
// Identification: src/replication/raft_membership.cpp
//
// M1 learner-only simple membership inside RaftNode:
//   - three config states: latest (on log append) / committed (commit_index) /
//     applied (last_applied); configuration truth lives only in the Raft log
//     (reserved payload prefix) and in the CONFIG file of v2 snapshots;
//   - quorum/elections use voters only; learners receive replication/snapshots
//     but never vote and never count toward a quorum;
//   - admin RPCs: Join (empty-disk learner), MembershipChange (add learner only),
//     MembershipStatus.
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "raft_node_internal.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/log.h"
#include "replication/membership_messages.h"
#include "replication/raft_messages.h"
#include "replication/snapshot_service.h"
#include "replication/state_machine_host.h"
#include "replication/wal_entry.h"
#include "replication/wal_writer.h"

namespace bustub::replication {
namespace raft_internal {

void ApplyEntriesToStateMachine(StateMachineHost *host, const std::vector<WalEntry> &entries) {
  if (host == nullptr) {
    return;
  }
  std::vector<WalEntry> applicable;
  applicable.reserve(entries.size());
  for (const auto &entry : entries) {
    if (!IsMembershipEntryPayload(entry.payload)) {
      applicable.push_back(entry);
    }
  }
  if (!applicable.empty()) {
    host->ApplyBatch(applicable);
  }
}

}  // namespace raft_internal

namespace {

auto BytesOf(const std::string &text) -> std::vector<char> { return std::vector<char>(text.begin(), text.end()); }

auto SetError(std::string *error, const std::string &message) -> bool {
  if (error != nullptr) {
    *error = message;
  }
  return false;
}

/** M3: an explicit --peers bootstrap must not contradict a config restored from CONFIG. */
auto ValidateBootstrapCompatibility(const MembershipConfig &bootstrap, const MembershipConfig &recovered,
                                    std::string *error) -> bool {
  for (const auto &member : bootstrap.members) {
    const auto *found = recovered.Find(member.id);
    if (found == nullptr) {
      return SetError(error, "bootstrap_conflict: bootstrap member " + std::to_string(member.id) +
                                 " is absent from the recovered config");
    }
    if (!(found->endpoint == member.endpoint)) {
      return SetError(error, "bootstrap_conflict: endpoint mismatch for bootstrap member " + std::to_string(member.id));
    }
    if (member.role == MemberRole::kVoter && !recovered.IsVoter(member.id)) {
      return SetError(error, "bootstrap_conflict: bootstrap voter " + std::to_string(member.id) +
                                 " is not a voter in the recovered config");
    }
  }
  return true;
}

}  // namespace

//===----------------------------------------------------------------------===//
// 装配 / 访问器
//===----------------------------------------------------------------------===//

void RaftNode::EnableMembership(const MembershipBootstrap &bootstrap, DynamicTcpTransport *dynamic_transport) {
  std::scoped_lock lock(latch_);
  membership_enabled_ = true;
  deps_.dynamic_transport = dynamic_transport;
  join_host_ = bootstrap.join_host;
  join_port_ = bootstrap.join_port;
  advertise_host_ = bootstrap.advertise_host.empty() ? "127.0.0.1" : bootstrap.advertise_host;
  advertise_port_ = bootstrap.advertise_port;
  bootstrap_config_ = MembershipConfig{};
  if (!bootstrap.members.empty()) {
    bootstrap_config_.revision = 1;
    bootstrap_config_.index = 0;
    bootstrap_config_.term = 0;
    bootstrap_config_.members = bootstrap.members;
    bootstrap_config_ = NormalizeMembershipConfig(std::move(bootstrap_config_));
    std::string error;
    if (!ValidateMembershipConfig(bootstrap_config_, &error)) {
      Logger::Event(LogLevel::kError, "membership_bootstrap_invalid", {{"error", error}});
      bootstrap_config_ = MembershipConfig{};
    }
  }
  bootstrap_explicit_ = bootstrap.explicit_bootstrap;
  bootstrap_implicit_single_ = !bootstrap_explicit_ && !bootstrap_config_.Empty() && join_host_.empty();
  ever_member_ = !bootstrap_config_.Empty() && bootstrap_config_.IsMember(node_id_);
  latest_config_ = bootstrap_config_;
  committed_config_ = bootstrap_config_;
  applied_config_ = bootstrap_config_;
  committed_scanned_ = 0;
  applied_scanned_ = 0;
  ConfigureMembershipSlotsLocked();
  SyncMembershipEndpointsLocked();
}

auto RaftNode::MembershipEnabled() -> bool {
  std::scoped_lock lock(latch_);
  return membership_enabled_;
}

auto RaftNode::IsRetired() -> bool {
  std::scoped_lock lock(latch_);
  return IsRetiredLocked();
}

auto RaftNode::IsMember() -> bool {
  std::scoped_lock lock(latch_);
  return membership_enabled_ && !latest_config_.Empty() && latest_config_.IsMember(node_id_);
}

auto RaftNode::IsJoining() -> bool {
  std::scoped_lock lock(latch_);
  if (!membership_enabled_ || join_host_.empty() || IsRetiredLocked()) {
    return false;
  }
  return latest_config_.Empty() || !latest_config_.IsMember(node_id_);
}

auto RaftNode::MembershipMetricSnapshot() -> MembershipMetrics {
  MembershipMetrics metrics;
  std::scoped_lock lock(latch_);
  if (!membership_enabled_) {
    return metrics;
  }
  metrics.enabled = true;
  metrics.retired = IsRetiredLocked();
  metrics.joiner =
      !join_host_.empty() && !metrics.retired && (latest_config_.Empty() || !latest_config_.IsMember(node_id_));
  metrics.joint = latest_config_.joint;
  metrics.joint_committed = committed_config_.joint && !committed_config_.Empty() &&
                            committed_config_.index == latest_config_.index &&
                            committed_config_.revision == latest_config_.revision;
  metrics.pending = HasPendingConfigLocked();
  metrics.config_revision = latest_config_.revision;
  metrics.committed_revision = committed_config_.revision;
  metrics.applied_revision = applied_config_.revision;
  metrics.config_index = latest_config_.index;
  metrics.voters = static_cast<int>(latest_config_.VoterIds().size());
  const auto learners = latest_config_.LearnerIds();
  metrics.learners = static_cast<int>(learners.size());
  const int last_index = log_.LastIndex();
  for (const int learner : learners) {
    if (learner == node_id_ || learner < 0) {
      continue;
    }
    const int matched =
        static_cast<std::size_t>(learner) < match_index_.size() ? match_index_[static_cast<std::size_t>(learner)] : 0;
    metrics.learner_lag_max = std::max(metrics.learner_lag_max, std::max(0, last_index - matched));
  }
  // Mirrors PeerCaughtUpLocked's snapshot-in-flight heuristic: a member whose next
  // index fell into the compacted prefix must be caught up by a snapshot stream.
  for (const auto &member : latest_config_.members) {
    if (member.id == node_id_ || member.id < 0) {
      continue;
    }
    const auto slot = static_cast<std::size_t>(member.id);
    const int next = slot < next_index_.size() ? next_index_[slot] : 0;
    if (log_.BaseIndex() > 0 && next <= log_.BaseIndex()) {
      metrics.snapshot_in_progress++;
    }
  }
  return metrics;
}

auto RaftNode::AppliedConfigBytes() -> std::vector<char> {
  std::scoped_lock lock(latch_);
  if (!membership_enabled_ || applied_config_.Empty()) {
    return {};
  }
  return BytesOf(EncodeMembershipConfig(applied_config_));
}

auto RaftNode::MembershipFenced() const -> bool {
  return membership_fenced_.load(std::memory_order_acquire);
}

auto RaftNode::MembershipFenceReason() -> std::string {
  std::scoped_lock lock(latch_);
  return membership_fence_reason_;
}

auto RaftNode::CommittedConfigScanned() -> int {
  std::scoped_lock lock(latch_);
  return committed_scanned_;
}

auto RaftNode::AppliedConfigScanned() -> int {
  std::scoped_lock lock(latch_);
  return applied_scanned_;
}

auto RaftNode::VoterIdsLocked() const -> std::vector<int> {
  if (!membership_enabled_) {
    std::vector<int> ids;
    ids.reserve(cluster_ports_.size());
    for (std::size_t i = 0; i < cluster_ports_.size(); ++i) {
      ids.push_back(static_cast<int>(i));
    }
    return ids;
  }
  return latest_config_.VoterIds();
}

auto RaftNode::ReplicaIdsLocked() const -> std::vector<int> {
  if (!membership_enabled_) {
    return VoterIdsLocked();
  }
  return latest_config_.ReplicaIds();
}

auto RaftNode::VoterCountLocked() const -> int {
  return membership_enabled_ ? latest_config_.VoterCount() : static_cast<int>(cluster_ports_.size());
}

auto RaftNode::IsVoterLocked(int id) const -> bool {
  if (!membership_enabled_) {
    return id >= 0 && id < static_cast<int>(cluster_ports_.size());
  }
  return latest_config_.IsVoter(id);
}

auto RaftNode::IsMemberLocked(int id) const -> bool {
  if (!membership_enabled_) {
    return id >= 0 && id < static_cast<int>(cluster_ports_.size());
  }
  return latest_config_.IsMember(id);
}

auto RaftNode::CanCampaignLocked() const -> bool {
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  if (!membership_enabled_) {
    return true;
  }
  return !latest_config_.Empty() && latest_config_.IsVoter(node_id_);
}

auto RaftNode::EligibleVoterForRequestLocked(int candidate_id) const -> bool {
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  if (!membership_enabled_) {
    return true;
  }
  return latest_config_.IsVoter(node_id_) && latest_config_.IsVoter(candidate_id);
}

auto RaftNode::RecentlyAckedIdsLocked(std::chrono::steady_clock::time_point now) const -> std::vector<int> {
  std::vector<int> acked;
  const auto window = std::chrono::milliseconds(election_timeout_ms_);
  if (membership_enabled_) {
    // M2: CheckQuorum counts only latest-config voters; the leader counts itself
    // only when it belongs to the side being counted (HasVoterMajority intersects
    // with the old/new voter sets separately).
    if (!latest_config_.IsVoter(node_id_)) {
      // leader is not an effective voter (e.g. after a C_new that removes it):
      // do not count self on either side.
    } else {
      acked.push_back(node_id_);
    }
    for (const int peer : latest_config_.VoterIds()) {
      if (peer == node_id_ || peer < 0 || peer >= static_cast<int>(last_ack_.size())) {
        continue;
      }
      if (now - last_ack_[static_cast<std::size_t>(peer)] <= window) {
        acked.push_back(peer);
      }
    }
    return acked;
  }
  acked.push_back(node_id_);
  for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
    if (peer == node_id_ || peer < 0 || peer >= static_cast<int>(last_ack_.size())) {
      continue;
    }
    if (now - last_ack_[static_cast<std::size_t>(peer)] <= window) {
      acked.push_back(peer);
    }
  }
  return acked;
}

auto RaftNode::ElectionQuorumLocked(const std::vector<int> &granted_ids) const -> bool {
  if (membership_enabled_) {
    return HasVoterMajority(latest_config_, granted_ids);
  }
  return HasQuorum(static_cast<int>(granted_ids.size()), static_cast<int>(cluster_ports_.size()));
}

auto RaftNode::HasStableSimpleConfigLocked() const -> bool {
  if (!membership_enabled_ || latest_config_.Empty() || committed_config_.Empty()) {
    return false;
  }
  return !latest_config_.joint && !committed_config_.joint && latest_config_.index == committed_config_.index &&
         latest_config_.revision == committed_config_.revision;
}

auto RaftNode::HasPendingConfigLocked() const -> bool {
  if (!membership_enabled_ || latest_config_.Empty()) {
    return false;
  }
  if (latest_config_.joint || committed_config_.joint) {
    return true;
  }
  return latest_config_.index != committed_config_.index || latest_config_.revision != committed_config_.revision;
}

auto RaftNode::IsRetiredLocked() const -> bool {
  if (!membership_enabled_ || latest_config_.Empty() || latest_config_.IsMember(node_id_)) {
    return false;
  }
  // A fresh joining learner may legitimately hold a base config/snapshot that
  // does not contain itself yet while its add-learner entry is being replicated.
  // Only nodes that were members before (or are not join-mode nodes at all) are retired.
  if (!ever_member_ && !join_host_.empty()) {
    return false;
  }
  // A leader that appended a C_new dropping itself stays active until C_new commits:
  // it still has to replicate/commit that entry and steps down in AdvanceCommitLocked.
  return raft_state_.RoleValue() != Role::LEADER;
}

auto RaftNode::PeerCaughtUpLocked(int id) const -> bool {
  if (id < 0 || static_cast<std::size_t>(id) >= match_index_.size()) {
    return false;
  }
  if (match_index_[static_cast<std::size_t>(id)] < log_.LastIndex()) {
    return false;
  }
  // A peer whose next index fell into a compacted prefix is waiting for a snapshot
  // send (snapshot in-flight): it is not caught up even if a stale match looks high.
  if (log_.BaseIndex() > 0) {
    if (static_cast<std::size_t>(id) >= next_index_.size() ||
        next_index_[static_cast<std::size_t>(id)] <= log_.BaseIndex()) {
      return false;
    }
  }
  return true;
}

auto RaftNode::LeaderEndpointLocked(std::string *host, int *port) const -> bool {
  const int leader_id = raft_state_.LeaderId();
  if (leader_id < 0) {
    return false;
  }
  const auto *member = latest_config_.Find(leader_id);
  if (member == nullptr && !bootstrap_config_.Empty()) {
    member = bootstrap_config_.Find(leader_id);
  }
  if (member != nullptr) {
    if (host != nullptr) {
      *host = member->endpoint.host;
    }
    if (port != nullptr) {
      *port = member->endpoint.port;
    }
    return true;
  }
  if (leader_id == node_id_ && advertise_port_ > 0) {
    if (host != nullptr) {
      *host = advertise_host_;
    }
    if (port != nullptr) {
      *port = advertise_port_;
    }
    return true;
  }
  return false;
}

void RaftNode::ConfigureMembershipSlotsLocked() {
  if (!membership_enabled_) {
    return;
  }
  int max_id = -1;
  for (const auto &member : latest_config_.members) {
    max_id = std::max(max_id, member.id);
  }
  const auto needed = static_cast<std::size_t>(max_id + 1);
  if (needed <= cluster_ports_.size()) {
    return;
  }
  const auto now = MonotonicNow();
  cluster_ports_.resize(needed, 0);
  last_ack_.resize(needed, now);
  next_index_.resize(needed, log_.LastIndex() + 1);
  match_index_.resize(needed, 0);
}

void RaftNode::SyncMembershipEndpointsLocked() {
  if (!membership_enabled_ || deps_.dynamic_transport == nullptr || latest_config_.Empty()) {
    return;
  }
  deps_.dynamic_transport->SyncEndpoints(latest_config_.members);
}

auto RaftNode::BuildPeerProgressLocked(const MembershipMember &member, std::chrono::steady_clock::time_point now) const
    -> PeerProgress {
  PeerProgress progress;
  progress.id = member.id;
  progress.role = (membership_enabled_ && latest_config_.IsVoter(member.id)) ? static_cast<int>(MemberRole::kVoter)
                                                                             : static_cast<int>(member.role);
  progress.host = member.endpoint.host;
  progress.port = member.endpoint.port;
  if (member.id < 0 || static_cast<std::size_t>(member.id) >= match_index_.size()) {
    return progress;
  }
  if (member.id == node_id_) {
    // 自己的进度按内存日志末尾展示（match_index_[self] 从不被复制回包更新）。
    progress.match_index = log_.LastIndex();
    progress.next_index = log_.LastIndex() + 1;
    progress.lag_entries = 0;
    progress.last_ack_seconds = 0.0;
    return progress;
  }
  const auto slot = static_cast<std::size_t>(member.id);
  progress.match_index = match_index_[slot];
  progress.next_index = slot < next_index_.size() ? next_index_[slot] : 0;
  progress.lag_entries = std::max(0, log_.LastIndex() - match_index_[slot]);
  if (slot < last_ack_.size()) {
    progress.last_ack_seconds = std::chrono::duration<double>(now - last_ack_[slot]).count();
  }
  return progress;
}

//===----------------------------------------------------------------------===//
// 三态配置推进（调用方持 latch_）
//===----------------------------------------------------------------------===//

void RaftNode::FenceMembershipLocked(const std::string &reason) {
  // 调用方持有 latch_：另一个写入者不可能在这里并发置位 / 改写原因。
  if (membership_fenced_.load(std::memory_order_relaxed)) {
    return;
  }
  membership_fence_reason_ = reason;
  membership_fenced_.store(true, std::memory_order_release);
  // 同时置位安装 fence：SQL 入口、快照服务与 v1 安装等既有拒绝路径只检查它。
  // 若安装 fence 已先置位，保留它的第一条原因（不覆盖）。
  if (!install_fenced_.load(std::memory_order_acquire)) {
    install_fence_reason_ = reason;
    install_fenced_.store(true, std::memory_order_release);
  }
  // 立即退出 leader / candidate；follower 保留已知 leader 供诊断，但已不能服务。
  if (raft_state_.RoleValue() == Role::LEADER || raft_state_.RoleValue() == Role::CANDIDATE) {
    BecomeFollowerLocked(-1);
  }
  InvalidateLeaseLocked();
  current_term_committed_ = false;
  Logger::Event(LogLevel::kError, "membership_fenced", {{"reason", reason}});
}

auto RaftNode::RebuildLatestConfigLocked() -> bool {
  if (!membership_enabled_) {
    return true;
  }
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  const MembershipConfig previous = latest_config_;
  MembershipConfig cursor = committed_config_;
  const int last = log_.LastIndex();
  for (int index = commit_index_ + 1; index <= last; ++index) {
    if (!log_.HasEntry(index)) {
      Logger::Event(LogLevel::kError, "membership_config_invalid",
                    {{"index", std::to_string(index)}, {"error", "log entry missing"}});
      FenceMembershipLocked("latest config invalid at index " + std::to_string(index) + ": log entry missing");
      return false;
    }
    const auto &entry = log_.EntryAt(index);
    if (!IsMembershipEntryPayload(entry.payload)) {
      continue;
    }
    MembershipConfig candidate;
    MembershipConfig next;
    std::string error;
    if (!DecodeMembershipEntry(entry.payload, &candidate, &error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, entry.term, &next, &error)) {
      Logger::Event(LogLevel::kError, "membership_config_invalid",
                    {{"index", std::to_string(index)}, {"error", error}});
      FenceMembershipLocked("latest config invalid at index " + std::to_string(index) + ": " + error);
      return false;
    }
    if (candidate.IsMember(node_id_)) {
      ever_member_ = true;
    }
    cursor = std::move(next);
  }
  latest_config_ = std::move(cursor);
  // M2/M3: any latest-config change (append, truncation, conflict rollback, snapshot
  // base move, remove/replace) invalidates an active leader lease immediately and
  // refreshes the dynamic outbound endpoint table (drops removed ids/connections).
  const bool changed = latest_config_.revision != previous.revision || latest_config_.index != previous.index ||
                       latest_config_.joint != previous.joint || latest_config_.term != previous.term ||
                       latest_config_.next_voters != previous.next_voters ||
                       latest_config_.next_learners != previous.next_learners ||
                       !(latest_config_.members == previous.members);
  if (changed) {
    InvalidateLeaseLocked();
    SyncMembershipEndpointsLocked();
  }
  ConfigureMembershipSlotsLocked();
  return true;
}

auto RaftNode::SyncCommittedConfigLocked() -> bool {
  if (!membership_enabled_) {
    return true;
  }
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  const MembershipConfig previous = committed_config_;
  MembershipConfig cursor = committed_config_;
  const int target = std::min(commit_index_, log_.LastIndex());
  for (int index = committed_scanned_ + 1; index <= target; ++index) {
    if (!log_.HasEntry(index)) {
      Logger::Event(LogLevel::kError, "membership_commit_invalid",
                    {{"index", std::to_string(index)}, {"error", "log entry missing"}});
      FenceMembershipLocked("committed config invalid at index " + std::to_string(index) + ": log entry missing");
      return false;
    }
    const auto &entry = log_.EntryAt(index);
    if (!IsMembershipEntryPayload(entry.payload)) {
      continue;
    }
    MembershipConfig candidate;
    MembershipConfig next;
    std::string error;
    if (!DecodeMembershipEntry(entry.payload, &candidate, &error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, entry.term, &next, &error)) {
      Logger::Event(LogLevel::kError, "membership_commit_invalid",
                    {{"index", std::to_string(index)}, {"error", error}});
      FenceMembershipLocked("committed config invalid at index " + std::to_string(index) + ": " + error);
      return false;
    }
    cursor = std::move(next);
  }
  // 只有整条 [committed_scanned_+1, target] 链都有效才提交进度；失败时上面已返回，
  // 不会把扫描水位推过非法条目（旧的 break + 无条件覆盖正是 fail-open 点）。
  committed_config_ = std::move(cursor);
  committed_scanned_ = std::max(committed_scanned_, target);
  if (committed_config_.revision != previous.revision || committed_config_.index != previous.index ||
      committed_config_.joint != previous.joint) {
    // Committed config changed (joint committed, C_new committed, ...): a leader
    // lease taken under the old configuration is no longer valid.
    InvalidateLeaseLocked();
    Logger::Event(LogLevel::kInfo, "membership_config_commit",
                  {{"revision", std::to_string(committed_config_.revision)},
                   {"index", std::to_string(committed_config_.index)},
                   {"joint", committed_config_.joint ? "true" : "false"}});
  }
  if (!previous.Empty() && previous.IsMember(node_id_) && !committed_config_.Empty() &&
      !committed_config_.IsMember(node_id_)) {
    Logger::Event(LogLevel::kInfo, "membership_retired",
                  {{"node_id", std::to_string(node_id_)}, {"revision", std::to_string(committed_config_.revision)}});
  }
  return true;
}

auto RaftNode::ComputeAppliedConfigLocked(int target, MembershipConfig *next_config, int *next_scanned,
                                          int *invalid_index, std::string *error) const -> bool {
  MembershipConfig cursor = applied_config_;
  const int end = std::min(target, log_.LastIndex());
  for (int index = applied_scanned_ + 1; index <= end; ++index) {
    if (!log_.HasEntry(index)) {
      if (invalid_index != nullptr) {
        *invalid_index = index;
      }
      if (error != nullptr) {
        *error = "log entry missing";
      }
      return false;
    }
    const auto &entry = log_.EntryAt(index);
    if (!IsMembershipEntryPayload(entry.payload)) {
      continue;
    }
    MembershipConfig candidate;
    MembershipConfig next;
    std::string advance_error;
    if (!DecodeMembershipEntry(entry.payload, &candidate, &advance_error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, entry.term, &next, &advance_error)) {
      if (invalid_index != nullptr) {
        *invalid_index = index;
      }
      if (error != nullptr) {
        *error = advance_error;
      }
      return false;
    }
    cursor = std::move(next);
  }
  if (next_config != nullptr) {
    *next_config = std::move(cursor);
  }
  if (next_scanned != nullptr) {
    *next_scanned = std::max(applied_scanned_, end);
  }
  return true;
}

auto RaftNode::SyncAppliedConfigLocked() -> bool {
  if (!membership_enabled_) {
    return true;
  }
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  const int target = std::min(last_applied_, log_.LastIndex());
  MembershipConfig cursor;
  int next_scanned = applied_scanned_;
  int invalid_index = 0;
  std::string error;
  if (!ComputeAppliedConfigLocked(target, &cursor, &next_scanned, &invalid_index, &error)) {
    Logger::Event(LogLevel::kError, "membership_apply_invalid",
                  {{"index", std::to_string(invalid_index)}, {"error", error}});
    FenceMembershipLocked("applied config invalid at index " + std::to_string(invalid_index) + ": " + error);
    return false;
  }
  const MembershipConfig previous = applied_config_;
  applied_config_ = std::move(cursor);
  applied_scanned_ = std::max(applied_scanned_, next_scanned);
  if (applied_config_.revision != previous.revision || applied_config_.index != previous.index ||
      applied_config_.joint != previous.joint) {
    Logger::Event(LogLevel::kInfo, "membership_config_apply",
                  {{"revision", std::to_string(applied_config_.revision)},
                   {"index", std::to_string(applied_config_.index)},
                   {"joint", applied_config_.joint ? "true" : "false"}});
    if (previous.joint && !applied_config_.joint) {
      Logger::Event(LogLevel::kInfo, "membership_joint_complete",
                    {{"revision", std::to_string(applied_config_.revision)}});
    }
  }
  return true;
}

void RaftNode::CollectApplyEntriesLocked(int from, int to, std::vector<WalEntry> *entries) const {
  entries->reserve(static_cast<std::size_t>(to - from + 1));
  for (int index = from; index <= to; ++index) {
    auto entry = log_.EntryAt(index);
    entry.index = index;
    if (membership_enabled_ && IsMembershipEntryPayload(entry.payload)) {
      continue;
    }
    entries->push_back(std::move(entry));
  }
}

auto RaftNode::ValidateIncomingConfigEntriesLocked(const AppendEntriesRequest &request) const -> bool {
  if (!membership_enabled_ || request.entries.empty()) {
    return true;
  }
  const int prev = request.prev_log_index;
  const int final_last = std::max(log_.LastIndex(), prev + static_cast<int>(request.entries.size()));
  const int effective_commit = std::max(commit_index_, std::min(request.leader_commit, final_last));
  MembershipConfig cursor = committed_config_;
  int pending_index = 0;
  bool pending_joint = false;
  // A node that recovered its config purely from the WAL (no bootstrap config,
  // commit_index still 0 as Raft does not persist commit) already holds a
  // multi-step config chain in its log.  Those recovered entries are history,
  // not a second pending change introduced by this AppendEntries; re-counting
  // them here rejected every replication round until leader_commit advanced,
  // which could never happen because the same followers rejected the no-op.
  const bool recovered_without_committed_base = committed_config_.Empty() && commit_index_ == 0;
  const int scan_end = std::min(prev, log_.LastIndex());
  for (int index = commit_index_ + 1; index <= scan_end; ++index) {
    if (!log_.HasEntry(index)) {
      break;
    }
    const auto &entry = log_.EntryAt(index);
    if (!IsMembershipEntryPayload(entry.payload)) {
      continue;
    }
    MembershipConfig candidate;
    MembershipConfig next;
    std::string error;
    if (!DecodeMembershipEntry(entry.payload, &candidate, &error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, entry.term, &next, &error)) {
      return false;
    }
    cursor = std::move(next);
    if (!recovered_without_committed_base && index > effective_commit) {
      // M5: one pending change may span a joint entry followed by its matching
      // simple C_new entry (a retired leader can persist C_new before it commits).
      if (pending_index != 0 && !(pending_joint && !candidate.joint)) {
        return false;
      }
      pending_index = index;
      pending_joint = candidate.joint;
    }
  }
  for (std::size_t i = 0; i < request.entries.size(); ++i) {
    const int index = prev + 1 + static_cast<int>(i);
    if (index <= 0 || index <= commit_index_) {
      continue;
    }
    const auto &entry = request.entries[i];
    if (!IsMembershipEntryPayload(entry.payload)) {
      continue;
    }
    MembershipConfig candidate;
    MembershipConfig next;
    std::string error;
    if (!DecodeMembershipEntry(entry.payload, &candidate, &error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, entry.term, &next, &error)) {
      return false;
    }
    cursor = std::move(next);
    if (index > effective_commit) {
      // M5: allow the uncommitted joint→C_new pair in one AppendEntries batch;
      // any second distinct pending change is still rejected.
      if (pending_index != 0 && pending_index != index && !(pending_joint && !candidate.joint)) {
        return false;
      }
      pending_index = index;
      pending_joint = candidate.joint;
    }
  }
  return true;
}

auto RaftNode::RebuildConfigsFromV1PrefixLocked(const std::vector<WalEntry> &entries, int last_index) -> bool {
  if (!membership_enabled_) {
    return true;
  }
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  bool saw_config = false;
  MembershipConfig cursor = bootstrap_implicit_single_ ? MembershipConfig{} : committed_config_;
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (!IsMembershipEntryPayload(entries[i].payload)) {
      continue;
    }
    const int index = static_cast<int>(i) + 1;
    MembershipConfig candidate;
    MembershipConfig next;
    std::string error;
    if (!DecodeMembershipEntry(entries[i].payload, &candidate, &error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, entries[i].term, &next, &error)) {
      Logger::Event(LogLevel::kError, "membership_v1_prefix_invalid",
                    {{"index", std::to_string(index)}, {"error", error}});
      FenceMembershipLocked("v1 snapshot config invalid at index " + std::to_string(index) + ": " + error);
      return false;
    }
    if (candidate.IsMember(node_id_)) {
      ever_member_ = true;
    }
    cursor = std::move(next);
    saw_config = true;
  }
  if (bootstrap_implicit_single_) {
    if (!saw_config && !entries.empty()) {
      Logger::Event(LogLevel::kError, "membership_v1_prefix_invalid",
                    {{"reason", "no config entries and only provisional bootstrap"}});
      FenceMembershipLocked("v1 snapshot config invalid: no config entries and only provisional bootstrap");
      return false;
    }
    if (saw_config) {
      bootstrap_config_ = cursor;
      bootstrap_implicit_single_ = false;
    }
  }
  if (cursor.Empty() && !entries.empty()) {
    Logger::Event(LogLevel::kError, "membership_v1_prefix_invalid",
                  {{"reason", "no membership config could be reconstructed"}});
    FenceMembershipLocked("v1 snapshot config invalid: no membership config could be reconstructed");
    return false;
  }
  latest_config_ = cursor;
  committed_config_ = cursor;
  applied_config_ = cursor;
  committed_scanned_ = last_index;
  applied_scanned_ = last_index;
  ConfigureMembershipSlotsLocked();
  SyncMembershipEndpointsLocked();
  return true;
}

auto RaftNode::AdvanceImplicitRecoveryMembershipLocked(const std::vector<WalEntry> &tail, int base_index) -> bool {
  std::size_t first = tail.size();
  for (std::size_t i = 0; i < tail.size(); ++i) {
    if (IsMembershipEntryPayload(tail[i].payload)) {
      first = i;
      break;
    }
  }
  if (first == tail.size()) {
    if (base_index > 0 || !tail.empty()) {
      Logger::Event(LogLevel::kError, "membership_recovery_fail",
                    {{"reason", "no membership config and no explicit bootstrap"}});
      return false;
    }
    latest_config_ = committed_config_ = applied_config_ = bootstrap_config_;
    ConfigureMembershipSlotsLocked();
    SyncMembershipEndpointsLocked();
    return true;
  }
  MembershipConfig cursor;
  MembershipConfig candidate;
  std::string error;
  const int first_index = base_index + 1 + static_cast<int>(first);
  if (!DecodeMembershipEntry(tail[first].payload, &candidate, &error) ||
      !AdvanceMembershipConfig(MembershipConfig{}, candidate, first_index, tail[first].term, &cursor, &error)) {
    Logger::Event(LogLevel::kError, "membership_recovery_fail",
                  {{"index", std::to_string(first_index)}, {"error", error}});
    return false;
  }
  if (candidate.IsMember(node_id_)) {
    ever_member_ = true;
  }
  // The first replayed config (parent_index==0) is self-contained and becomes the
  // recovery base cursor for the committed config; applied stays empty until the
  // entries are actually applied (SyncAppliedConfigLocked re-adopts the chain).
  const MembershipConfig base_config = cursor;
  committed_config_ = base_config;
  committed_scanned_ = first_index;
  applied_config_ = MembershipConfig{};
  applied_scanned_ = base_index;
  for (std::size_t i = first + 1; i < tail.size(); ++i) {
    if (!IsMembershipEntryPayload(tail[i].payload)) {
      continue;
    }
    const int index = base_index + 1 + static_cast<int>(i);
    MembershipConfig next;
    if (!DecodeMembershipEntry(tail[i].payload, &candidate, &error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, tail[i].term, &next, &error)) {
      Logger::Event(LogLevel::kError, "membership_recovery_fail", {{"index", std::to_string(index)}, {"error", error}});
      return false;
    }
    if (candidate.IsMember(node_id_)) {
      ever_member_ = true;
    }
    cursor = std::move(next);
  }
  latest_config_ = std::move(cursor);
  bootstrap_config_ = base_config;
  bootstrap_implicit_single_ = false;
  ConfigureMembershipSlotsLocked();
  SyncMembershipEndpointsLocked();
  return true;
}

auto RaftNode::AdvanceRecoveryMembershipLocked(const std::vector<WalEntry> &tail, int base_index) -> bool {
  if (!membership_enabled_) {
    return true;
  }
  committed_scanned_ = base_index;
  applied_scanned_ = base_index;
  if (bootstrap_implicit_single_) {
    return AdvanceImplicitRecoveryMembershipLocked(tail, base_index);
  }
  MembershipConfig cursor = committed_config_;
  for (std::size_t i = 0; i < tail.size(); ++i) {
    if (!IsMembershipEntryPayload(tail[i].payload)) {
      continue;
    }
    const int index = base_index + 1 + static_cast<int>(i);
    MembershipConfig candidate;
    MembershipConfig next;
    std::string error;
    if (!DecodeMembershipEntry(tail[i].payload, &candidate, &error) ||
        !AdvanceMembershipConfig(cursor, candidate, index, tail[i].term, &next, &error)) {
      Logger::Event(LogLevel::kError, "membership_recovery_fail", {{"index", std::to_string(index)}, {"error", error}});
      return false;
    }
    if (candidate.IsMember(node_id_)) {
      ever_member_ = true;
    }
    cursor = std::move(next);
  }
  latest_config_ = std::move(cursor);
  if (latest_config_.Empty() && (base_index > 0 || !tail.empty())) {
    Logger::Event(LogLevel::kError, "membership_recovery_fail",
                  {{"reason", "no membership config could be reconstructed"}});
    return false;
  }
  ConfigureMembershipSlotsLocked();
  SyncMembershipEndpointsLocked();
  return true;
}

auto RaftNode::AdoptRecoverySnapshotConfig(const std::string &config_path, int base_index, std::string *error) -> bool {
  std::ifstream input(config_path, std::ios::binary);
  if (!input) {
    return SetError(error, "cannot open snapshot CONFIG");
  }
  const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  MembershipConfig config;
  std::string decode_error;
  if (!DecodeMembershipConfig(bytes, &config, &decode_error)) {
    return SetError(error, "invalid snapshot CONFIG: " + decode_error);
  }
  if (config.index > base_index) {
    return SetError(error, "snapshot CONFIG index is newer than snapshot last_index");
  }
  if (bootstrap_explicit_ && !bootstrap_config_.Empty()) {
    std::string conflict;
    if (!ValidateBootstrapCompatibility(bootstrap_config_, config, &conflict)) {
      return SetError(error, conflict);
    }
  }
  std::scoped_lock lock(latch_);
  latest_config_ = config;
  committed_config_ = config;
  applied_config_ = config;
  committed_scanned_ = base_index;
  applied_scanned_ = base_index;
  bootstrap_implicit_single_ = false;
  if (config.IsMember(node_id_)) {
    ever_member_ = true;
  }
  ConfigureMembershipSlotsLocked();
  SyncMembershipEndpointsLocked();
  Logger::Event(
      LogLevel::kInfo, "membership_snapshot_config",
      {{"source", "recovery"}, {"revision", std::to_string(config.revision)}, {"index", std::to_string(config.index)}});
  return true;
}

//===----------------------------------------------------------------------===//
// 快照 CONFIG 收尾 / snapshot_unavailable
//===----------------------------------------------------------------------===//

auto RaftNode::InstallBaseWithConfig(int index, int term, const std::string &config_bytes) -> bool {
  if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
    Logger::Event(LogLevel::kWarn, "install_fail", {{"stage", "config"}, {"reason", "node_fenced"}});
    return false;
  }
  MembershipConfig config;
  std::string error;
  if (!DecodeMembershipConfig(config_bytes, &config, &error)) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "install_fail", {{"stage", "config"}, {"error", error}});
    FenceInstall("install_base config rejected: " + error);
    return false;
  }
  if (config.index > index) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "install_fail",
                  {{"stage", "config"}, {"reason", "config index is newer than snapshot index"}});
    FenceInstall("install_base config index is newer than snapshot index " + std::to_string(index));
    return false;
  }
  int applied_revision = 0;
  {
    std::scoped_lock lock(latch_);
    applied_revision = applied_config_.revision;
  }
  if (applied_revision > 0 && config.revision < applied_revision) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "install_fail", {{"stage", "config"}, {"reason", "config revision regression"}});
    FenceInstall("install_base config revision is older than applied config");
    return false;
  }
  if (deps_.wal_writer != nullptr && !deps_.wal_writer->ResetAtBase(index, {}, nullptr)) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "install_fail", {{"stage", "wal_reset"}, {"index", std::to_string(index)}});
    FenceInstall("install_base wal reset failed at index " + std::to_string(index));
    return false;
  }
  std::scoped_lock lock(latch_);
  if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  log_.ResetToBase(index, term);
  commit_index_ = std::max(commit_index_, index);
  persisted_index_ = std::max(persisted_index_, index);
  last_applied_ = std::max(last_applied_, index);
  wal_base_index_ = std::max(wal_base_index_.load(), index);
  latest_config_ = config;
  committed_config_ = config;
  applied_config_ = config;
  committed_scanned_ = index;
  applied_scanned_ = index;
  bootstrap_implicit_single_ = false;
  if (config.IsMember(node_id_)) {
    ever_member_ = true;
  }
  InvalidateLeaseLocked();
  ConfigureMembershipSlotsLocked();
  SyncMembershipEndpointsLocked();
  Logger::Event(LogLevel::kInfo, "membership_snapshot_config",
                {{"source", "install_base"},
                 {"revision", std::to_string(config.revision)},
                 {"index", std::to_string(config.index)}});
  return true;
}

void RaftNode::OnSnapshotUnavailable(int peer, const std::string &reason) {
  std::scoped_lock lock(latch_);
  RecordSnapshotUnavailableLocked(peer, reason);
}

void RaftNode::RecordSnapshotUnavailableLocked(int peer, const std::string &reason) {
  snapshot_unavailable_total_++;
  snapshot_unavailable_reason_ = "peer=" + std::to_string(peer) + ": " + reason;
  Logger::Event(LogLevel::kWarn, "snapshot_unavailable", {{"peer", std::to_string(peer)}, {"reason", reason}});
}

auto RaftNode::QueueSnapshotLocked(int peer, std::vector<int> *need_snapshot) -> bool {
  if (!membership_enabled_) {
    if (deps_.snapshot_store == nullptr) {
      return false;  // 静态模式保持原行为：没有快照存储时不走快照分支
    }
    need_snapshot->push_back(peer);
    return true;
  }
  if (deps_.snapshot_store == nullptr || deps_.snapshot_service == nullptr) {
    RecordSnapshotUnavailableLocked(peer, "snapshot_store_or_service_not_configured");
    return true;
  }
  need_snapshot->push_back(peer);
  return true;
}

auto RaftNode::RejectMembershipProposal(ProposeReply *reply, std::chrono::steady_clock::time_point started)
    -> ProposeReply {
  std::scoped_lock lock(latch_);
  reply->term = raft_state_.CurrentTerm();
  reply->leader_id = raft_state_.LeaderId();
  reply->success = false;
  reply->index = -1;
  propose_failures_total_.Inc();
  propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  return *reply;
}

}  // namespace bustub::replication
