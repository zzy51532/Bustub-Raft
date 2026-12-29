//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_read.cpp
//
// Identification: src/replication/raft_read.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// RaftNode 读路径（Query）：ReadIndex 心跳、lease 快路径、等待 last_applied
// 并回填 read_index。
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <atomic>  // NOLINT
#include <chrono>
#include <mutex>   // NOLINT
#include <thread>  // NOLINT
#include <vector>

#include "replication/client_messages.h"
#include "replication/raft_messages.h"
#include "replication/raft_transport.h"
#include "replication/state_machine_host.h"

namespace bustub::replication {

auto RaftNode::MembershipReadPathValid(int term, int read_index, int config_revision) -> bool {
  std::scoped_lock lock(latch_);
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  if (!HasStableSimpleConfigLocked() || !latest_config_.IsVoter(node_id_) ||
      latest_config_.revision != config_revision) {
    return false;
  }
  return raft_state_.RoleValue() == Role::LEADER && raft_state_.CurrentTerm() == term && commit_index_ >= read_index &&
         last_applied_ >= read_index;
}

auto RaftNode::Query(const QueryRequest &request) -> QueryReply {
  QueryReply reply;
  // 方向一 C3/C4：安装失败已 fence（内存状态机可能已是新快照、base 未推进）；失败保持 read_index=-1。
  if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }
  // T05/C15-6：停机中快速失败——不发 ReadIndex 心跳、不等 2s 的状态机追平。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }
  int term = 0;
  int read_index = 0;
  int last_index = 0;
  int last_term = 0;
  int config_revision = 0;
  bool membership_mode = false;
  bool lease_fast = false;
  std::vector<int> peers;
  {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return reply;
    }
    if (IsRetiredLocked()) {
      // M3: retired nodes serve no reads and do not bump their term for clients.
      return reply;
    }
    if (request.term > raft_state_.CurrentTerm()) {
      // P0-1：客户端带来的更高任期同样走统一降级（role / lease / committed 一起收口）。
      (void)StepDownLocked(request.term, -1);
      reply.term = raft_state_.CurrentTerm();
    }
    if (raft_state_.RoleValue() != Role::LEADER || deps_.state_machine_host == nullptr ||
        !deps_.state_machine_host->HasStateMachine()) {
      return reply;  // 只有 leader 能给出线性一致读
    }
    if (!current_term_committed_) {
      return reply;  // no-op 还没提交：commit_index 可能不含上一任期已提交的条目
    }
    // M2: reads are only served in a stable simple config; joint / pending changes are rejected.
    if (membership_enabled_ && (!HasStableSimpleConfigLocked() || !latest_config_.IsVoter(node_id_))) {
      return reply;
    }
    membership_mode = membership_enabled_;
    config_revision = membership_enabled_ ? latest_config_.revision : 0;
    term = raft_state_.CurrentTerm();
    read_index = commit_index_;
    last_index = log_.LastIndex();
    last_term = log_.LastTerm();
    peers = VoterIdsLocked();
    // R-INV-14/C5：lease 快路径统一走 LeaseValidLocked（单调钟可注入 + max_clock_drift 余量）。
    if (LeaseValidLocked()) {
      lease_fast = true;
      lease_reads_total_.Inc();
    }
  }

  // 严格 ReadIndex：向多数派发一轮空 AppendEntries 确认领导权（R-INV-12 任期探针，读点取确认后的 commit_index_）。
  if (peers.size() > 1 && !lease_fast) {
    if (lease_read_enabled_) {
      readindex_fallbacks_total_.Inc();
    }
    if (transport_ == nullptr) {
      reply.term = term;
      return reply;
    }
    std::vector<int> acked{node_id_};  // 自己（learner/非 voter 不计入 voter 集合）
    for (int peer : peers) {
      // R-INV-13：无效 peer 的唯一判据是"peer == 自己"。
      if (peer == node_id_) {
        continue;
      }
      AppendEntriesRequest heartbeat;
      heartbeat.term = term;
      heartbeat.leader_id = node_id_;
      heartbeat.prev_log_index = last_index;
      heartbeat.prev_log_term = last_term;
      heartbeat.leader_commit = read_index;
      AppendEntriesReply heartbeat_reply;
      if (!transport_->SendAppendEntries(peer, heartbeat, &heartbeat_reply)) {
        continue;
      }
      if (heartbeat_reply.term > term) {
        // 有更高任期：立即退位，读失败。
        std::scoped_lock lock(latch_);
        if (membership_fenced_.load(std::memory_order_acquire)) {
          reply.term = raft_state_.CurrentTerm();
          reply.leader_id = raft_state_.LeaderId();
          return reply;
        }
        if (raft_state_.CurrentTerm() < heartbeat_reply.term) {
          // P0-1：统一降级（清票 + 失效 lease + 清 current_term_committed_ + 落盘）。
          (void)StepDownLocked(heartbeat_reply.term, -1);
        }
        reply.term = raft_state_.CurrentTerm();
        reply.leader_id = raft_state_.LeaderId();
        return reply;
      }
      // R-INV-11：严格 ReadIndex 的 ack 条件 = reply.term == term && reply.success。
      if (heartbeat_reply.term != term || !heartbeat_reply.success) {
        continue;
      }
      acked.push_back(peer);
      std::scoped_lock lock(latch_);
      if (peer < static_cast<int>(last_ack_.size())) {
        last_ack_[peer] = MonotonicNow();
      }
    }
    // R-INV-15：quorum 判据统一走 helper（角色/term 在 helper 内复核）。
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    if (!QuorumAckedInCurrentTermLocked(term, acked) || !current_term_committed_) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    read_index = commit_index_;
  } else if (lease_fast) {
    // lease 在读开始后可能刚好过期/被更高 term 打断：重新确认（同一条 LeaseValidLocked 判据）。
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire) || raft_state_.CurrentTerm() != term ||
        !LeaseValidLocked()) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    read_index = commit_index_;
  }

  // ReadIndex 等待状态机应用到读点；停机中直接退出等待。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (!(deps_.stopping != nullptr && deps_.stopping->load()) &&
         !membership_fenced_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
    if (LastApplied() >= read_index) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if ((deps_.stopping != nullptr && deps_.stopping->load()) || membership_fenced_.load(std::memory_order_acquire) ||
      LastApplied() < read_index) {
    return reply;  // 超时/停机：宁可失败也不返回可能过期的值
  }
  // M2: the config must still be the same stable simple config and the read point applied by this leader.
  if (membership_mode && !MembershipReadPathValid(term, read_index, config_revision)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }
  if (membership_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }

  reply.found = deps_.state_machine_host->Query(request.key, &reply.value);
  reply.success = true;
  // 方向一 C3（G11）：成功路径回填 QueryReply.read_index；失败路径保持默认 -1。
  reply.read_index = read_index;
  return reply;
}

}  // namespace bustub::replication
