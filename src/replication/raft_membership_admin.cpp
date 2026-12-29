//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_membership_admin.cpp
//
// Identification: src/replication/raft_membership_admin.cpp
//
// M1/M2 membership admin RPCs (status / add learner / promote / join) and leader
// configuration-entry persistence helpers. Split out of raft_membership.cpp to
// keep each translation unit focused and within the readability file-size gate.
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "raft_node_internal.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/log.h"
#include "replication/membership_capability.h"
#include "replication/membership_messages.h"
#include "replication/raft_messages.h"
#include "replication/snapshot_service.h"
#include "replication/wal_entry.h"
#include "replication/wal_writer.h"

namespace bustub::replication {
using raft_internal::InvokeTestHook;  // M5 membership crash-point probes
namespace {

auto BytesOf(const std::string &text) -> std::vector<char> { return std::vector<char>(text.begin(), text.end()); }

auto SetError(std::string *error, const std::string &message) -> bool {
  if (error != nullptr) {
    *error = message;
  }
  return false;
}

auto MembershipOpName(int op) -> const char * {
  switch (op) {
    case kMembershipOpAddLearner:
      return "add_learner";
    case kMembershipOpPromote:
      return "promote";
    case kMembershipOpRemove:
      return "remove";
    case kMembershipOpReplace:
      return "replace";
    default:
      return "config";
  }
}

auto AppendProbeMember(std::vector<MembershipMember> *probes, const MembershipMember &member) -> void {
  for (const auto &existing : *probes) {
    if (existing.id == member.id) {
      return;
    }
  }
  probes->push_back(member);
}

/** Collect every effective voter of `config` (old ∪ new for joint) except self. */
void AppendVoterProbes(const MembershipConfig &config, int self_id, std::vector<MembershipMember> *probes) {
  for (const auto &member : config.members) {
    if (member.id == self_id || !config.IsVoter(member.id)) {
      continue;
    }
    MembershipMember probe = member;
    probe.role = MemberRole::kVoter;
    AppendProbeMember(probes, probe);
  }
}

/** Collect learner targets a promote/replace request would turn into voters. */
void AppendLearnerProbes(const MembershipChangeRequest &request, const MembershipConfig &config,
                         std::vector<MembershipMember> *probes) {
  std::vector<int> ids;
  if (request.op == kMembershipOpPromote) {
    ids = request.node_ids;
    if (ids.empty() && request.node_id >= 0) {
      ids.push_back(request.node_id);
    }
  } else if (request.op == kMembershipOpReplace) {
    ids = request.replace_ids;
  } else {
    return;
  }
  for (const int id : ids) {
    const auto *member = id < 0 ? nullptr : config.Find(id);
    if (member == nullptr || member->role != MemberRole::kLearner) {
      continue;
    }
    MembershipMember probe = *member;
    AppendProbeMember(probes, probe);
  }
}

/**
 * M4 capability gate (fail-closed, before any config entry is appended): every
 * probed voter (and promote/replace learner target) must be reachable, report
 * membership enabled and announce the required protocol / feature bits /
 * snapshot envelope version. On any failure no config entry is written.
 */
auto ProbeVoterCapabilities(DynamicTcpTransport *transport, int self_id, const std::vector<MembershipMember> &probes,
                            std::uint32_t required, std::string *error) -> bool {
  if (transport == nullptr) {
    // 无动态 transport = 进程内单测装配（生产 Builder 在成员模式下强制要求
    // DynamicTcpTransport）；所有 voter 与本节点同二进制，视为具备能力。
    return true;
  }
  for (const auto &member : probes) {
    if (member.id == self_id) {
      continue;
    }
    const std::string who = (member.role == MemberRole::kVoter ? "voter " : "learner ") + std::to_string(member.id);
    MembershipStatusReply status;
    if (!transport->MembershipStatusAt(member.endpoint.host, member.endpoint.port, &status) || !status.success) {
      return SetError(error, "membership_capability_unavailable: " + who + " unreachable (status probe failed at " +
                                 FormatEndpoint(member.endpoint) + ")");
    }
    if (!status.membership_enabled) {
      return SetError(error, "membership_capability_unavailable: " + who + " membership is disabled");
    }
    if (!EvaluateStatusCapability(status, who, required, error)) {
      return false;
    }
  }
  return true;
}

/** Validate promote / remove / replace requests (the add-learner preflight lives in RaftNode). */
auto ValidateNonAddMembershipRequest(const MembershipChangeRequest &request, bool has_pending,
                                     MembershipChangeReply *reply) -> bool {
  if (request.op != kMembershipOpPromote && request.op != kMembershipOpRemove && request.op != kMembershipOpReplace) {
    reply->error = "not_implemented";
    return false;
  }
  // Exactly one uncommitted configuration change at a time (promote/remove/replace).
  if (has_pending) {
    reply->error = "change_in_progress";
    return false;
  }
  if (request.op == kMembershipOpPromote) {
    if (request.node_ids.empty() && request.node_id < 0) {
      reply->error = "empty_promote_ids";
      return false;
    }
    return true;
  }
  if (request.op == kMembershipOpRemove) {
    if (request.node_ids.empty() && request.node_id < 0) {
      reply->error = "empty_remove_ids";
      return false;
    }
    for (const int id : request.node_ids) {
      if (id < 0) {
        reply->error = "invalid_remove_target";
        return false;
      }
    }
    return true;
  }
  if (request.node_ids.empty() || request.replace_ids.empty() ||
      request.node_ids.size() != request.replace_ids.size()) {
    reply->error = "invalid_replace_pairs";
    return false;
  }
  return true;
}

auto IsCapabilityRejection(const std::string &error) -> bool {
  return error.rfind("membership_capability_unavailable", 0) == 0 || error.rfind("unsupported_version", 0) == 0;
}

/** Log the outcome of a JoinReply whose `success` is true (new leader accepted the learner). */
void LogAcceptedJoin(int node_id, const std::string &seed, const JoinReply &reply) {
  if (reply.protocol_version == 0) {
    // The seed accepted us but did not announce membership capabilities: per the
    // rolling-upgrade rule a new binary must not join a legacy cluster.
    Logger::Event(LogLevel::kWarn, "membership_join_reply_legacy",
                  {{"node_id", std::to_string(node_id)}, {"seed", seed}});
    return;
  }
  Logger::Event(LogLevel::kInfo, "membership_join_requested",
                {{"node_id", std::to_string(node_id)}, {"seed", seed}, {"revision", std::to_string(reply.revision)}});
}

}  // namespace

//===----------------------------------------------------------------------===//
// 管理 RPC：状态 / 成员变更（仅 add_learner）/ Join
//===----------------------------------------------------------------------===//

auto RaftNode::HandleMembershipStatus() -> MembershipStatusReply {
  MembershipStatusReply reply;
  std::scoped_lock lock(latch_);
  // fence 后仍填诊断字段，但明确标记请求失败（能力探测也会因此 fail-closed）。
  reply.success = !membership_fenced_.load(std::memory_order_acquire);
  reply.term = raft_state_.CurrentTerm();
  reply.node_id = node_id_;
  reply.role = static_cast<int>(raft_state_.RoleValue());
  reply.leader_id = raft_state_.LeaderId();
  (void)LeaderEndpointLocked(&reply.leader_host, &reply.leader_port);
  reply.membership_enabled = membership_enabled_;
  reply.protocol_version = kMembershipProtocolVersion;
  reply.min_protocol_version = kMembershipProtocolVersionMin;
  reply.max_protocol_version = kMembershipProtocolVersionMax;
  reply.capabilities = kMembershipCapabilitiesCurrent;
  reply.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  reply.retired = IsRetiredLocked();
  reply.joiner = membership_enabled_ && !join_host_.empty() && !IsRetiredLocked() &&
                 (latest_config_.Empty() || !latest_config_.IsMember(node_id_));
  if (!latest_config_.Empty()) {
    reply.latest_config = BytesOf(EncodeMembershipConfig(latest_config_));
  }
  if (!committed_config_.Empty()) {
    reply.committed_config = BytesOf(EncodeMembershipConfig(committed_config_));
  }
  if (!applied_config_.Empty()) {
    reply.applied_config = BytesOf(EncodeMembershipConfig(applied_config_));
  }
  reply.has_pending_config = HasPendingConfigLocked();
  if (reply.has_pending_config) {
    reply.pending_index = latest_config_.index;
    reply.pending_term = latest_config_.term;
  }
  reply.log_last_index = log_.LastIndex();
  reply.commit_index = commit_index_;
  reply.last_applied = last_applied_;
  reply.snapshot_index = deps_.snapshot_service != nullptr ? deps_.snapshot_service->Index() : 0;
  reply.snapshot_unavailable_total = snapshot_unavailable_total_;
  reply.snapshot_unavailable_reason = snapshot_unavailable_reason_;
  const auto now = MonotonicNow();
  if (membership_enabled_) {
    for (const auto &member : latest_config_.members) {
      reply.peers.push_back(BuildPeerProgressLocked(member, now));
    }
  } else {
    for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
      MembershipMember member;
      member.id = peer;
      member.role = MemberRole::kVoter;
      reply.peers.push_back(BuildPeerProgressLocked(member, now));
    }
  }
  return reply;
}

auto RaftNode::BuildLearnerConfigLocked(int id, const std::string &host, int port, MembershipConfig *candidate,
                                        std::string *error) const -> bool {
  if (id < 0 || host.empty() || port <= 0 || port > 65535) {
    return SetError(error, "invalid_learner_endpoint");
  }
  if (!membership_enabled_ || latest_config_.Empty()) {
    return SetError(error, "membership_not_configured");
  }
  if (latest_config_.Find(id) != nullptr) {
    return SetError(error, "replica_id_in_use");
  }
  if (id == node_id_) {
    return SetError(error, "cannot_add_self");
  }
  if (HasPendingConfigLocked()) {
    return SetError(error, "change_in_progress");
  }
  MembershipConfig next = latest_config_;
  next.revision = latest_config_.revision + 1;
  next.index = log_.LastIndex() + 1;
  next.term = raft_state_.CurrentTerm();
  next.parent_revision = latest_config_.revision;
  next.parent_index = latest_config_.index;
  next.joint = false;
  next.next_voters.clear();
  MembershipMember learner;
  learner.id = id;
  learner.role = MemberRole::kLearner;
  learner.endpoint.host = host;
  learner.endpoint.port = port;
  next.members.push_back(std::move(learner));
  next = NormalizeMembershipConfig(std::move(next));
  std::string validate_error;
  if (!ValidateMembershipConfig(next, &validate_error) ||
      !ValidateLearnerOnlyChange(latest_config_, next, &validate_error)) {
    return SetError(error, validate_error);
  }
  *candidate = std::move(next);
  return true;
}

auto RaftNode::BuildPromoteConfigLocked(const std::vector<int> &promote_ids, MembershipConfig *candidate,
                                        bool *already_voter, std::string *error) const -> bool {
  if (already_voter != nullptr) {
    *already_voter = false;
  }
  if (!membership_enabled_ || latest_config_.Empty()) {
    return SetError(error, "membership_not_configured");
  }
  if (promote_ids.empty()) {
    return SetError(error, "empty_promote_ids");
  }
  // Exactly one uncommitted configuration change at a time; a committed joint
  // waiting for its C_new is also pending.
  if (HasPendingConfigLocked()) {
    return SetError(error, "change_in_progress");
  }
  std::vector<int> unique_ids = promote_ids;
  std::sort(unique_ids.begin(), unique_ids.end());
  unique_ids.erase(std::unique(unique_ids.begin(), unique_ids.end()), unique_ids.end());
  std::vector<int> learners;
  for (const int id : unique_ids) {
    if (id < 0) {
      return SetError(error, "invalid_promote_target");
    }
    const auto *member = committed_config_.Find(id);
    if (member == nullptr) {
      return SetError(error, "unknown_replica");
    }
    if (member->role == MemberRole::kLearner) {
      learners.push_back(id);
    }
  }
  if (learners.empty()) {
    // Promoting committed voters again is an idempotent success.
    if (already_voter != nullptr) {
      *already_voter = true;
    }
    return true;
  }
  // Catch-up gate: every learner being promoted must have replicated the
  // leader's current log end. A learner that is still catching up (or whose
  // endpoint is unreachable) must not be promoted; snapshot-in-flight learners
  // are by definition behind the log end and are rejected by the same gate.
  for (const int id : learners) {
    if (id == node_id_ || !PeerCaughtUpLocked(id)) {
      return SetError(error, "not_caught_up");
    }
  }
  MembershipConfig joint;
  if (!MakeJointConfig(latest_config_, learners, log_.LastIndex() + 1, raft_state_.CurrentTerm(), &joint, error)) {
    return false;
  }
  *candidate = std::move(joint);
  return true;
}

auto RaftNode::BuildRemoveConfigLocked(const std::vector<int> &remove_ids, MembershipConfig *candidate,
                                       MembershipChangeReply *reply) const -> bool {
  if (remove_ids.empty()) {
    reply->error = "empty_remove_ids";
    return false;
  }
  if (HasPendingConfigLocked()) {
    reply->error = "change_in_progress";
    return false;
  }
  std::vector<int> targets;
  for (const int id : remove_ids) {
    if (id < 0) {
      reply->error = "invalid_remove_target";
      return false;
    }
    if (std::find(targets.begin(), targets.end(), id) != targets.end()) {
      continue;
    }
    if (latest_config_.Find(id) != nullptr) {
      targets.push_back(id);
    }
  }
  if (targets.empty()) {
    // Idempotent success: none of the requested ids is a member anymore (retries
    // after a lost response must not append another config entry).
    reply->success = true;
    reply->already_member = true;
    reply->revision = committed_config_.revision;
    reply->config_index = committed_config_.index;
    return false;
  }
  MembershipConfig next;
  std::string error;
  if (!MakeRemoveConfig(latest_config_, targets, log_.LastIndex() + 1, raft_state_.CurrentTerm(), &next, &error)) {
    reply->error = error;
    return false;
  }
  *candidate = std::move(next);
  return true;
}

auto RaftNode::BuildReplaceConfigLocked(const std::vector<int> &old_ids, const std::vector<int> &new_ids,
                                        MembershipConfig *candidate, MembershipChangeReply *reply) const -> bool {
  if (old_ids.empty() || old_ids.size() != new_ids.size()) {
    reply->error = "invalid_replace_pairs";
    return false;
  }
  if (HasPendingConfigLocked()) {
    reply->error = "change_in_progress";
    return false;
  }
  for (std::size_t i = 0; i < old_ids.size(); ++i) {
    if (old_ids[i] < 0 || new_ids[i] < 0 || old_ids[i] == new_ids[i]) {
      reply->error = "invalid_replace_target";
      return false;
    }
    if (std::find(old_ids.begin(), old_ids.begin() + static_cast<std::ptrdiff_t>(i), old_ids[i]) !=
        old_ids.begin() + static_cast<std::ptrdiff_t>(i)) {
      reply->error = "duplicate_replace_source";
      return false;
    }
    if (std::find(new_ids.begin(), new_ids.begin() + static_cast<std::ptrdiff_t>(i), new_ids[i]) !=
        new_ids.begin() + static_cast<std::ptrdiff_t>(i)) {
      reply->error = "duplicate_replace_target";
      return false;
    }
  }
  std::vector<int> effective_old;
  std::vector<int> effective_new;
  bool all_applied = true;
  for (std::size_t i = 0; i < old_ids.size(); ++i) {
    const auto *old_member = committed_config_.Find(old_ids[i]);
    const auto *new_member = committed_config_.Find(new_ids[i]);
    const bool old_voter = old_member != nullptr && old_member->role == MemberRole::kVoter;
    const bool new_voter = new_member != nullptr && new_member->role == MemberRole::kVoter;
    if (old_voter) {
      if (new_voter) {
        reply->error = "new_already_voter";
        return false;
      }
      if (new_member == nullptr) {
        reply->error = "unknown_replica";
        return false;
      }
      effective_old.push_back(old_ids[i]);
      effective_new.push_back(new_ids[i]);
      all_applied = false;
      continue;
    }
    if (old_member == nullptr && new_voter) {
      continue;  // this pair was already applied (old gone, new is a voter)
    }
    reply->error = "old_not_voter";
    return false;
  }
  if (all_applied) {
    reply->success = true;
    reply->already_member = true;
    reply->revision = committed_config_.revision;
    reply->config_index = committed_config_.index;
    return false;
  }
  for (const int id : effective_new) {
    if (!PeerCaughtUpLocked(id)) {
      reply->error = "not_caught_up";
      return false;
    }
  }
  MembershipConfig joint;
  std::string error;
  if (!MakeReplaceJointConfig(latest_config_, effective_old, effective_new, log_.LastIndex() + 1,
                              raft_state_.CurrentTerm(), &joint, &error)) {
    reply->error = error;
    return false;
  }
  *candidate = std::move(joint);
  return true;
}

auto RaftNode::AppendConfigEntryLocked(WalEntry *entry, const char *reason) -> bool {
  // M4 race fix: the caller holds latch_ AND log_append_latch_. The payload was
  // encoded from a candidate built under this same latch hold, so the embedded
  // config index/term equal the (term, index) assigned here. Previously the
  // candidate was built under one latch_ acquisition, then latch_ was released
  // and re-acquired for the append: a concurrent Propose or election no-op could
  // take LastIndex()+1 in between, leaving a config payload whose index/term did
  // not match its log position (recovery then failed with "config index/term
  // does not match its log entry"). Holding both locks across build + append
  // makes that interleaving impossible (lock order log_append_latch_ -> latch_,
  // identical to Propose).
  //
  // Holding the Raft latch across the WAL append/fsync for configuration entries
  // also mirrors the hard-state fsync exception: no other thread may observe the
  // new config entry before it is durable, so a failed WAL append can never leave
  // an unpersisted config entry visible to ReplicateOnce/AdvanceCommit.
  if (raft_state_.RoleValue() != Role::LEADER || membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  entry->term = raft_state_.CurrentTerm();
  const int last = log_.LastIndex();
  entry->lsn = last <= log_.BaseIndex() ? 0 : log_.EntryAt(last).lsn + 1;
  log_.Append(*entry);
  entry->index = log_.LastIndex();
  // A configuration entry is now part of the log: an existing leader lease is
  // stale from this moment on.
  InvalidateLeaseLocked();
  InvokeTestHook(deps_.test_hooks.before_config_wal_append, entry->index);  // M-1
  const bool ok = deps_.wal_writer == nullptr || deps_.wal_writer->Append(*entry, nullptr);
  if (!ok) {
    persist_errors_++;
    const int failed_index = entry->index;
    Logger::Event(LogLevel::kError, "persist_fail",
                  {{"op", "membership_change"}, {"index", std::to_string(failed_index)}});
    if (failed_index > log_.BaseIndex()) {
      log_.TruncateFrom(failed_index);
    }
    const bool rebuilt = RebuildLatestConfigLocked();
    InvalidateLeaseLocked();
    if (rebuilt) {
      SyncMembershipEndpointsLocked();
    }
    entry->index = 0;
    return false;
  }
  persisted_index_ = std::max(persisted_index_, entry->index);
  if (!RebuildLatestConfigLocked()) {
    // 配置条目已落到 WAL 但内存配置链无法重建：已 fence，绝不能向上报成功或继续复制。
    return false;
  }
  InvalidateLeaseLocked();
  SyncMembershipEndpointsLocked();
  Logger::Event(LogLevel::kInfo, "membership_config_append",
                {{"op", reason == nullptr ? "config" : reason},
                 {"index", std::to_string(entry->index)},
                 {"term", std::to_string(entry->term)},
                 {"revision", std::to_string(latest_config_.revision)},
                 {"joint", latest_config_.joint ? "true" : "false"}});
  return true;
}

auto RaftNode::MaybeAppendCNew() -> bool {
  std::scoped_lock log_append_lock(log_append_latch_);
  WalEntry entry;
  MembershipConfig next;
  {
    std::scoped_lock lock(latch_);
    if (!membership_enabled_ || membership_fenced_.load(std::memory_order_acquire) ||
        raft_state_.RoleValue() != Role::LEADER) {
      return false;
    }
    if (committed_config_.Empty() || !committed_config_.joint) {
      return false;
    }
    // Only when the committed joint config is still the latest config (no C_new
    // appended yet). If latest already carries an uncommitted C_new, nothing to do.
    if (!latest_config_.joint || latest_config_.index != committed_config_.index ||
        latest_config_.revision != committed_config_.revision) {
      return false;
    }
    std::string error;
    if (!MakeNewConfigFromJoint(committed_config_, log_.LastIndex() + 1, raft_state_.CurrentTerm(), &next, &error)) {
      Logger::Event(LogLevel::kError, "membership_c_new_invalid", {{"error", error}});
      return false;
    }
    // M-3：joint 已提交、C_new 尚未构造/追加（崩溃重启后由新 leader 自动补 C_new）。
    InvokeTestHook(deps_.test_hooks.leader_joint_committed_before_c_new, committed_config_.index);
    entry.term = next.term;
    entry.index = next.index;
    entry.payload = EncodeMembershipEntry(next);
    if (!AppendConfigEntryLocked(&entry, "c_new")) {
      Logger::Event(LogLevel::kWarn, "membership_c_new_append_failed", {{"revision", std::to_string(next.revision)}});
      return false;
    }
    // M-4：C_new 已 fsync 进 WAL、尚未被任何多数派确认提交。
    InvokeTestHook(deps_.test_hooks.leader_c_new_appended_before_commit, entry.index);
  }
  Logger::Event(LogLevel::kInfo, "membership_c_new_appended",
                {{"index", std::to_string(entry.index)}, {"revision", std::to_string(next.revision)}});
  return true;
}

auto RaftNode::WaitForCommitIndex(int index, int term, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!(deps_.stopping != nullptr && deps_.stopping->load()) && std::chrono::steady_clock::now() < deadline) {
    {
      std::scoped_lock lock(latch_);
      if (membership_fenced_.load(std::memory_order_acquire)) {
        return false;
      }
      // M4 fix (leader self-removal): commit is final even if this node has already
      // stepped down after C_new committed. Check commit_index BEFORE role/term: an
      // admin change whose entry is committed must report success (previously the
      // auto-appended C_new could commit and retire the removed leader between two
      // polls, turning a successful remove/replace into membership_commit_timeout).
      if (commit_index_ >= index) {
        return true;
      }
      if (raft_state_.RoleValue() != Role::LEADER || raft_state_.CurrentTerm() != term) {
        return false;
      }
    }
    ReplicateOnce();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::scoped_lock lock(latch_);
  return !membership_fenced_.load(std::memory_order_acquire) && commit_index_ >= index;
}

auto RaftNode::ValidateAddLearnerRequestLocked(const MembershipChangeRequest &request,
                                               MembershipChangeReply *reply) const -> bool {
  if (request.node_id < 0 || request.host.empty() || request.port <= 0 || request.port > 65535) {
    reply->error = "invalid_learner_endpoint";
    return false;
  }
  if (request.node_id == node_id_) {
    reply->error = "cannot_add_self";
    return false;
  }
  if (HasPendingConfigLocked()) {
    reply->error = "change_in_progress";
    return false;
  }
  const auto *existing = latest_config_.Find(request.node_id);
  if (existing == nullptr) {
    return true;
  }
  const bool same_learner = existing->role == MemberRole::kLearner && existing->endpoint.host == request.host &&
                            existing->endpoint.port == request.port;
  if (!same_learner) {
    reply->error = "replica_id_in_use";
    return false;
  }
  reply->success = true;
  reply->already_member = true;
  reply->revision = latest_config_.revision;
  reply->config_index = latest_config_.index;
  return false;
}

auto RaftNode::PrepareMembershipChangeLocked(const MembershipChangeRequest &request,
                                             std::vector<MembershipMember> *probe_members,
                                             MembershipChangeReply *reply) const -> bool {
  reply->term = raft_state_.CurrentTerm();
  reply->leader_id = raft_state_.LeaderId();
  (void)LeaderEndpointLocked(&reply->leader_host, &reply->leader_port);
  if (membership_fenced_.load(std::memory_order_acquire)) {
    reply->error = "membership_config_fenced";
    return false;
  }
  if (!membership_enabled_) {
    reply->error = "membership_disabled";
    return false;
  }
  if (IsRetiredLocked()) {
    reply->error = "not_member";
    return false;
  }
  if (raft_state_.RoleValue() != Role::LEADER) {
    reply->not_leader = true;
    reply->error = "not_leader";
    return false;
  }
  if (request.op == kMembershipOpAddLearner) {
    if (!ValidateAddLearnerRequestLocked(request, reply)) {
      return false;
    }
  } else if (!ValidateNonAddMembershipRequest(request, HasPendingConfigLocked(), reply)) {
    return false;
  }
  // Probe every current voter of BOTH latest and committed configs (for a joint
  // config that is old ∪ new voters) plus any learner this request promotes.
  AppendVoterProbes(latest_config_, node_id_, probe_members);
  AppendVoterProbes(committed_config_, node_id_, probe_members);
  AppendLearnerProbes(request, latest_config_, probe_members);
  return true;
}

auto RaftNode::BuildMembershipCandidateLocked(const MembershipChangeRequest &request, MembershipConfig *candidate,
                                              MembershipChangeReply *reply) const -> bool {
  reply->term = raft_state_.CurrentTerm();
  reply->leader_id = raft_state_.LeaderId();
  if (membership_fenced_.load(std::memory_order_acquire)) {
    reply->error = "membership_config_fenced";
    return false;
  }
  if (!membership_enabled_) {
    reply->error = "membership_disabled";
    return false;
  }
  if (IsRetiredLocked()) {
    reply->error = "not_member";
    return false;
  }
  if (raft_state_.RoleValue() != Role::LEADER) {
    reply->not_leader = true;
    reply->error = "not_leader";
    return false;
  }
  if (request.op == kMembershipOpAddLearner) {
    return BuildLearnerConfigLocked(request.node_id, request.host, request.port, candidate, &reply->error);
  }
  if (request.op == kMembershipOpRemove) {
    std::vector<int> remove_ids = request.node_ids;
    if (remove_ids.empty() && request.node_id >= 0) {
      remove_ids.push_back(request.node_id);
    }
    return BuildRemoveConfigLocked(remove_ids, candidate, reply);
  }
  if (request.op == kMembershipOpReplace) {
    return BuildReplaceConfigLocked(request.node_ids, request.replace_ids, candidate, reply);
  }
  std::vector<int> promote_ids = request.node_ids;
  if (promote_ids.empty() && request.node_id >= 0) {
    promote_ids.push_back(request.node_id);
  }
  bool already_voter = false;
  if (!BuildPromoteConfigLocked(promote_ids, candidate, &already_voter, &reply->error)) {
    return false;
  }
  if (!already_voter) {
    return true;
  }
  reply->success = true;
  reply->already_member = true;
  reply->revision = committed_config_.revision;
  reply->config_index = committed_config_.index;
  return false;
}

auto RaftNode::HandleMembershipChangeInternal(const MembershipChangeRequest &request) -> MembershipChangeReply {
  MembershipChangeReply reply;
  std::vector<MembershipMember> probe_members;
  {
    std::scoped_lock lock(latch_);
    if (!PrepareMembershipChangeLocked(request, &probe_members, &reply)) {
      return reply;
    }
  }
  if (!ProbeVoterCapabilities(deps_.dynamic_transport, node_id_, probe_members, RequiredCapabilitiesForOp(request.op),
                              &reply.error)) {
    membership_capability_rejects_total_.Inc();
    return reply;
  }
  WalEntry entry;
  {
    // M4 race fix: candidate build, payload encoding and log append happen under one
    // latch hold (with log_append_latch_ serializing against Propose/C_new appends),
    // so candidate.index/term always equal the actual log position/term.
    std::scoped_lock log_append_lock(log_append_latch_);
    std::scoped_lock lock(latch_);
    MembershipConfig candidate;
    if (!BuildMembershipCandidateLocked(request, &candidate, &reply)) {
      return reply;
    }
    entry.term = candidate.term;
    entry.index = candidate.index;
    entry.payload = EncodeMembershipEntry(candidate);
    if (!AppendConfigEntryLocked(&entry, MembershipOpName(request.op))) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      reply.error = membership_fenced_.load(std::memory_order_acquire) ? "membership_config_fenced"
                                                                      : "membership_log_append_failed";
      return reply;
    }
    reply.revision = candidate.revision;
    reply.config_index = entry.index;
  }
  if (!WaitForCommitIndex(entry.index, entry.term, 10000)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    reply.error = membership_fenced_.load(std::memory_order_acquire) ? "membership_config_fenced"
                                                                    : "membership_commit_timeout";
    return reply;
  }
  (void)ApplyCommitted();
  std::scoped_lock lock(latch_);
  reply.term = raft_state_.CurrentTerm();
  reply.leader_id = raft_state_.LeaderId();
  if (membership_fenced_.load(std::memory_order_acquire)) {
    reply.success = false;
    reply.error = "membership_config_fenced";
    (void)LeaderEndpointLocked(&reply.leader_host, &reply.leader_port);
    return reply;
  }
  reply.success = commit_index_ >= entry.index;
  if (!reply.success) {
    reply.error = "membership_commit_timeout";
  }
  (void)LeaderEndpointLocked(&reply.leader_host, &reply.leader_port);
  return reply;
}

auto RaftNode::HandleMembershipChange(const MembershipChangeRequest &request) -> MembershipChangeReply {
  MembershipChangeReply reply = HandleMembershipChangeInternal(request);
  if (reply.success) {
    if (!reply.already_member) {
      membership_changes_total_.Inc();
    }
  } else {
    membership_change_failures_total_.Inc();
  }
  return reply;
}

auto RaftNode::HandleJoin(const JoinRequest &request) -> JoinReply {
  JoinReply reply;
  reply.protocol_version = kMembershipProtocolVersion;
  reply.min_protocol_version = kMembershipProtocolVersionMin;
  reply.max_protocol_version = kMembershipProtocolVersionMax;
  reply.capabilities = kMembershipCapabilitiesCurrent;
  reply.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    (void)LeaderEndpointLocked(&reply.leader_host, &reply.leader_port);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      reply.error = "membership_config_fenced";
      return reply;
    }
    if (!membership_enabled_) {
      reply.error = "membership_disabled";
      return reply;
    }
    if (IsRetiredLocked()) {
      reply.error = "not_member";
      return reply;
    }
    if (raft_state_.RoleValue() != Role::LEADER) {
      reply.not_leader = true;
      reply.error = "not_leader";
      return reply;
    }
  }
  // M4: require the joiner to announce a capable binary before any config entry.
  std::string capability_error;
  if (!EvaluateJoinRequestCapability(request, "joiner " + std::to_string(request.node_id), &capability_error)) {
    reply.success = false;
    reply.error = capability_error;
    membership_capability_rejects_total_.Inc();
    membership_change_failures_total_.Inc();
    return reply;
  }
  MembershipChangeRequest change;
  change.op = kMembershipOpAddLearner;
  change.node_id = request.node_id;
  change.host = request.host;
  change.port = request.port;
  const auto change_reply = HandleMembershipChange(change);
  reply.term = change_reply.term;
  reply.success = change_reply.success;
  reply.not_leader = change_reply.not_leader;
  reply.already_member = change_reply.already_member;
  reply.leader_id = change_reply.leader_id;
  reply.leader_host = change_reply.leader_host;
  reply.leader_port = change_reply.leader_port;
  reply.revision = change_reply.revision;
  reply.config_index = change_reply.config_index;
  reply.error = change_reply.error;
  return reply;
}

//===----------------------------------------------------------------------===//
// Join 主动注册（learner / 空盘节点由 RaftLoop 的 StartElection 触发）
//===----------------------------------------------------------------------===//

auto RaftNode::AttemptJoinIfNeeded() -> bool {
  std::string host;
  int port = 0;
  JoinRequest request;
  DynamicTcpTransport *transport = nullptr;
  {
    std::scoped_lock lock(latch_);
    if (!membership_enabled_ || membership_fenced_.load(std::memory_order_acquire) || join_host_.empty() ||
        join_port_ <= 0) {
      return false;
    }
    if (IsRetiredLocked()) {
      return false;  // retired nodes never re-join; they stay out of the cluster
    }
    if (IsMemberLocked(node_id_)) {
      return false;
    }
    const auto now = MonotonicNow();
    if (now < next_join_attempt_) {
      return false;
    }
    next_join_attempt_ = now + std::chrono::milliseconds(300);
    transport = deps_.dynamic_transport;
    host = join_host_;
    port = join_port_;
    request.term = raft_state_.CurrentTerm();
    request.node_id = node_id_;
    request.host = advertise_host_;
    request.port = advertise_port_;
    request.protocol_version = kMembershipProtocolVersion;
    request.capabilities = kMembershipCapabilitiesCurrent;
    request.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  }
  if (transport == nullptr || request.host.empty() || request.port <= 0) {
    return false;
  }
  JoinReply reply;
  for (int hop = 0; hop < 2; ++hop) {
    if (!transport->JoinAt(host, port, request, &reply)) {
      return false;
    }
    if (reply.success) {
      LogAcceptedJoin(node_id_, host + ":" + std::to_string(port), reply);
      return false;
    }
    if (IsCapabilityRejection(reply.error)) {
      Logger::Event(
          LogLevel::kWarn, "membership_join_rejected",
          {{"node_id", std::to_string(node_id_)}, {"seed", host + ":" + std::to_string(port)}, {"error", reply.error}});
      return false;
    }
    if (!reply.not_leader || reply.leader_host.empty() || reply.leader_port <= 0) {
      return false;
    }
    host = reply.leader_host;
    port = reply.leader_port;
  }
  return false;
}

}  // namespace bustub::replication
