//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_election.cpp
//
// Identification: src/replication/raft_election.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// RaftNode 选举路径：选举超时与角色转换、PreVote / RequestVote 拉票、
// RaftLoop 心跳与 CheckQuorum 退位、StartElection。
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <atomic>  // NOLINT
#include <cassert>
#include <chrono>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT

#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/raft_transport.h"
#include "replication/wal_entry.h"
#include "replication/wal_writer.h"

namespace bustub::replication {

void RaftNode::ResetElectionDeadlineLocked() {
  // 随机化区间与非法配置夹紧收敛在纯函数 ResetElectionDeadline（可单测）；本函数只负责在
  // latch_ 内写回 deadline。
  election_deadline_ = RaftNode::ResetElectionDeadline(MonotonicNow(), node_id_, election_timeout_ms_);
}

/**
 * R-INV-04：所有"没有更高 term"的降级收口（调用方必须持有 latch_）。
 *
 * 与 StepDownLocked 的区别：term / votedFor 不变，所以不落盘；但 leader 相关的
 * 易失状态必须一起清理，避免 follower 上残留 leader 契约：
 *   - role = FOLLOWER（candidate / leader 一律退回 follower）；
 *   - leader_id = 传入值（-1 = 未知 leader）；
 *   - current_term_committed_ = false（本任期不再代表"已提交过日志"）；
 *   - lease 失效（lease_term_ = -1）；
 *   - 重置选举 deadline（给新 leader 留出第一轮心跳的时间）。
 *
 * 使用路径：CheckQuorum 退位、PreVote / 正式投票失败、选举 hard-state 落盘失败、
 * no-op 落盘失败、同 term AppendEntries 让位、同 term 快照 adopt 等。
 */
void RaftNode::BecomeFollowerLocked(int leader_id) {
  raft_state_.SetRole(Role::FOLLOWER);
  raft_state_.SetLeaderId(leader_id);
  current_term_committed_ = false;  // 降级后本节点不再能代表"本任期已提交过日志"
  InvalidateLeaseLocked();
  ResetElectionDeadlineLocked();
}

/**
 * 实现契约见头文件 RaftNode::StepDownLocked 的注释（I4：先落盘再改内存）。本文件只补充实现细节：
 * 落盘失败分支不动内存 term/vote；成功分支由 StepDown + BecomeFollowerLocked 幂等收口。
 */
auto RaftNode::StepDownLocked(int term, int leader_id, int voted_for) -> bool {
  assert(term > raft_state_.CurrentTerm());
  if (!PersistTermVoteLocked(term, voted_for)) {
    // 落盘失败：不抬内存 term（内存必须与磁盘一致），但旧 leader / candidate 契约立即作废。
    // INVARIANT：不回写 votedFor——磁盘没变，内存也不能变，否则重启前后"一任期一票"口径不一致。
    raft_state_.SetRole(Role::FOLLOWER);
    raft_state_.SetLeaderId(-1);
    current_term_committed_ = false;
    InvalidateLeaseLocked();
    ResetElectionDeadlineLocked();
    Logger::Event(LogLevel::kError, "step_down_fail",
                  {{"reason", "hard_state_persist_failed"},
                   {"term", std::to_string(term)},
                   {"current_term", std::to_string(raft_state_.CurrentTerm())}});
    return false;
  }
  // 落盘成功才产生内存/外部可见效果；StepDown 已写 role/leaderId，BecomeFollowerLocked 再走
  // 一遍统一清理是幂等的（两条降级路径语义一致）。
  raft_state_.StepDown(term, leader_id);
  if (voted_for != -1) {
    // 一次落盘已完成"抬 term + 记票"；StepDown 把 votedFor 清成 -1，故此处按目标值补回。
    raft_state_.SetVotedFor(voted_for);
  }
  BecomeFollowerLocked(leader_id);
  return true;
}

/**
 * 方向一 C5：正式选举的"抬 term + 投自己"统一入口（调用方必须持有 latch_）。
 *
 * 与 StepDownLocked 同一套"先落盘再改内存"语义：
 *   1) 先把 (currentTerm + 1, self) fsync 到 HST1；
 *   2) 成功后才把内存切成 CANDIDATE / 新 term / 自投票，并清 current_term_committed_、
 *      失效 lease、重置选举 deadline。
 * 落盘失败：**不抬内存 term**（与磁盘一致），退回 FOLLOWER 并作废 leader 契约后返回 false；
 * 调用方不得再用这个 term 发 RequestVote（对外发拉票属于外部效果，必须在落盘之后）。
 */
auto RaftNode::BecomeCandidateLocked() -> bool {
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;  // 配置链已 fatal：不抬任期、不写 hard state、不拉票
  }
  const int next_term = raft_state_.CurrentTerm() + 1;
  if (!PersistTermVoteLocked(next_term, node_id_)) {
    raft_state_.SetRole(Role::FOLLOWER);
    raft_state_.SetLeaderId(-1);
    current_term_committed_ = false;
    InvalidateLeaseLocked();
    ResetElectionDeadlineLocked();
    Logger::Event(LogLevel::kError, "election_fail",
                  {{"reason", "hard_state_persist_failed"},
                   {"term", std::to_string(next_term)},
                   {"current_term", std::to_string(raft_state_.CurrentTerm())}});
    return false;
  }
  raft_state_.SetRole(Role::CANDIDATE);
  raft_state_.SetCurrentTerm(next_term);
  raft_state_.SetVotedFor(node_id_);
  // R-INV-04：term 变更（进入新任期）时，上一任期的"已提交"结论与 lease 都必须作废。
  current_term_committed_ = false;
  InvalidateLeaseLocked();
  ResetElectionDeadlineLocked();
  return true;
}

auto RaftNode::Vote(const RequestVoteRequest &request) -> RequestVoteReply {
  std::scoped_lock lock(latch_);
  RequestVoteReply reply;
  reply.term = raft_state_.CurrentTerm();
  // 配置 fatal fence 后不投票、不抬 term、不记票（包括 PreVote 与更高 term 的正式拉票）。
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return reply;
  }
  // M1：learner / 空盘 join 节点不投票；成员模式下候选人必须是配置里的 voter。
  if (!EligibleVoterForRequestLocked(request.candidate_id)) {
    // A departing leader (appended C_new that drops itself, still driving it to
    // commit) is no longer a voter in the latest config, so it must not vote.
    // It must still step down on a higher-term formal vote request so the new
    // configuration can elect a leader without waiting for this term to expire.
    if (!request.pre_vote && membership_enabled_ && raft_state_.RoleValue() == Role::LEADER &&
        !latest_config_.Empty() && !latest_config_.IsVoter(node_id_) && request.term > raft_state_.CurrentTerm()) {
      (void)StepDownLocked(request.term, -1);
      reply.term = raft_state_.CurrentTerm();
    }
    return reply;
  }

  if (request.pre_vote) {
    // PreVote 只回答"如果你真来拉票我会不会投你"：不抬任期、不落盘、不记票。
    reply.term = raft_state_.CurrentTerm();
    if (request.term < raft_state_.CurrentTerm()) {
      return reply;
    }
    const int last_index = log_.LastIndex();
    const int last_term = log_.LastTerm();
    reply.granted = request.last_log_term > last_term ||
                    (request.last_log_term == last_term && request.last_log_index >= last_index);
    return reply;
  }

  if (request.term < raft_state_.CurrentTerm()) {
    reply.term = raft_state_.CurrentTerm();
    return reply;  // 过期候选人：拒绝
  }
  // §5.4.1：候选人日志必须至少和我一样新，否则不投票。
  // 先在**当前状态**下判定日志新旧：它只依赖日志（不随 term 改变），因此可以在抬 term 前
  // 判定，从而把"日志不够新的高 term 请求"处理成只抬 term（不记票）。
  const int last_index = log_.LastIndex();
  const int last_term = log_.LastTerm();
  const bool up_to_date =
      request.last_log_term > last_term || (request.last_log_term == last_term && request.last_log_index >= last_index);

  if (request.term > raft_state_.CurrentTerm()) {
    // P0-1 / 方向一 C5：抬 term 必须同时降级成 follower。旧实现只改 term/vote，
    // 被隔离的旧 leader 会继续以 LEADER 身份用新 term 发 AppendEntries，覆盖已提交条目。
    //
    // 顺序（I4：先落盘再产生外部效果）：
    //   - 日志够新 → StepDownLocked(term, -1, candidate)：一次 fsync 同时落盘"抬 term + 记票"，
    //     成功后才改内存；
    //   - 日志不够新 → 只抬 term 清票（不投票）；
    //   - 落盘失败 → granted 保持 false，且内存 term 不超前磁盘，绝不能把 granted=true 发出去。
    // 同一候选人重复拉票（term 已等于当前 term）由幂等重复投票分支处理，不会重复 fsync。
    const int voted_for = up_to_date ? request.candidate_id : -1;
    if (!StepDownLocked(request.term, -1, voted_for)) {
      reply.term = raft_state_.CurrentTerm();
      return reply;
    }
    reply.term = raft_state_.CurrentTerm();
    if (!up_to_date) {
      return reply;  // 抬了 term 但日志不够新：不投票
    }
    reply.granted = true;
    ResetElectionDeadlineLocked();  // 投了票就重置选举计时，给候选人时间拉票
    return reply;
  }

  // request.term == current term
  reply.term = raft_state_.CurrentTerm();
  if (!up_to_date) {
    return reply;
  }
  if (raft_state_.VotedFor() != -1 && raft_state_.VotedFor() != request.candidate_id) {
    return reply;  // 本任期已经投给别人
  }
  if (raft_state_.VotedFor() == request.candidate_id) {
    // 重复投票：同一任期同一候选人可以安全地重复回复 granted（幂等，不改磁盘状态）。
    reply.granted = true;
    ResetElectionDeadlineLocked();
    return reply;
  }

  // 关键顺序：先 fsync 投票记录，再把 granted=true 发出去（与 StepDownLocked 同一条 I4 契约）。
  const int previous_vote = raft_state_.VotedFor();
  raft_state_.SetVotedFor(request.candidate_id);
  if (!PersistHardStateLocked()) {
    raft_state_.SetVotedFor(previous_vote);  // 落盘失败就回滚，绝不能假装投过
    return reply;
  }
  reply.granted = true;
  ResetElectionDeadlineLocked();  // 投了票就重置选举计时，给候选人时间拉票
  return reply;
}

void RaftNode::StartRaft() {
  // B6/T05：与 Facade 的 Start/Stop/Shutdown 用同一把 lifecycle_latch_ 串行化（借用指针）。
  // 两个线程并发 StartRaft 时，旧实现都会通过 joinable() 检查 → 对 joinable std::thread
  // 赋值 = std::terminate；现在第二个调用在锁内看到线程已存在 → no-op。
  if (deps_.is_server_thread && deps_.is_server_thread()) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "start_raft"}, {"reason", "from_own_thread"}});
    return;
  }
  std::unique_lock<std::mutex> lifecycle_lock;
  if (deps_.lifecycle_latch != nullptr) {
    lifecycle_lock = std::unique_lock<std::mutex>(*deps_.lifecycle_latch);
  }
  if ((deps_.stopping != nullptr && deps_.stopping->load()) ||
      (deps_.raft_start_allowed && !deps_.raft_start_allowed())) {
    Logger::Event(LogLevel::kWarn, "lifecycle_reject", {{"op", "start_raft"}, {"reason", "after_stop"}});
    return;
  }
  if (raft_thread_.joinable()) {
    return;  // 幂等：已经在跑
  }
  raft_stop_ = false;
  raft_thread_ = std::thread([this]() { RaftLoop(); });
  // P0-5：线程创建成功后标记"Raft 已启动"；停止时（StopRaft 入口）立即清掉。
  raft_started_.store(true, std::memory_order_release);
}

auto RaftNode::RaftStarted() const -> bool { return raft_started_.load(std::memory_order_acquire); }

void RaftNode::StopRaft() {
  // 从 raft 线程里停自己会 join 自己：只置停止标志并记录，不 join（C15-6 第 3 条）。
  if (deps_.is_server_thread && deps_.is_server_thread()) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "stop_raft"}, {"reason", "from_own_thread"}});
    raft_stop_ = true;
    return;
  }
  // 幂等 + 互斥：并发 StopRaft 旧实现会 double join（UB）；锁内先 joinable 判断再 join。
  std::unique_lock<std::mutex> lifecycle_lock;
  if (deps_.lifecycle_latch != nullptr) {
    lifecycle_lock = std::unique_lock<std::mutex>(*deps_.lifecycle_latch);
  }
  raft_stop_ = true;
  // P0-5：停机一开始就不再是"ready"（不必等 join 完成；与 stopping_ 的快速失败语义一致）。
  raft_started_.store(false, std::memory_order_release);
  if (raft_thread_.joinable()) {
    raft_thread_.join();
  }
}

void RaftNode::LeaderLoopTickLocked(std::chrono::steady_clock::time_point now, bool *replicate,
                                    bool *auto_complete_c_new) {
  if (membership_fenced_.load(std::memory_order_acquire)) {
    *replicate = false;
    *auto_complete_c_new = false;
    return;
  }
  const auto acked = RecentlyAckedIdsLocked(now);
  const int acks = static_cast<int>(acked.size());
  const bool within_grace = (now - leader_since_) < std::chrono::milliseconds(election_timeout_ms_ * 3);
  if (!within_grace && !QuorumAckedInCurrentTermLocked(raft_state_.CurrentTerm(), acked)) {
    BecomeFollowerLocked(-1);
    Logger::Event(LogLevel::kWarn, "step_down",
                  {{"reason", "check_quorum"},
                   {"term", std::to_string(raft_state_.CurrentTerm())},
                   {"acks", std::to_string(acks)}});
  } else if (now - last_round_ >= std::chrono::milliseconds(heartbeat_ms_)) {
    *replicate = true;
  }
  // M2：joint 配置已提交但尚无 C_new 时，leader 必须自动追加对应的 simple C_new。
  if (membership_enabled_ && committed_config_.joint && latest_config_.joint &&
      committed_config_.index == latest_config_.index && committed_config_.revision == latest_config_.revision) {
    *auto_complete_c_new = true;
  }
}

void RaftNode::RaftLoop() {
  if (deps_.mark_server_thread) {
    deps_.mark_server_thread();  // B6/T05：标记线程归属，禁止本线程回调 Stop/Shutdown（C15-6）
  }
  while (!raft_stop_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (raft_stop_.load()) {
      break;
    }
    bool elect = false;
    bool replicate = false;
    bool auto_complete_c_new = false;
    {
      std::scoped_lock lock(latch_);
      const auto now = MonotonicNow();
      const bool fenced = membership_fenced_.load(std::memory_order_acquire);
      if (fenced) {
        elect = false;
        replicate = false;
        auto_complete_c_new = false;
      } else if (raft_state_.RoleValue() == Role::LEADER) {
        LeaderLoopTickLocked(now, &replicate, &auto_complete_c_new);
      } else if (now >= election_deadline_) {
        elect = true;
      }
    }
    if (replicate) {
      ReplicateOnce();
    }
    if (elect) {
      StartElection();
    }
    if (auto_complete_c_new) {
      if (MaybeAppendCNew()) {
        ReplicateOnce();
      }
    }
  }
}

auto RaftNode::AbortElectionOnHigherVoteTerm(bool pre_vote, int term, int reply_term) -> void {
  std::scoped_lock lock(latch_);
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return;
  }
  if (pre_vote) {
    if (reply_term > raft_state_.CurrentTerm()) {
      (void)StepDownLocked(reply_term, -1);
    } else {
      BecomeFollowerLocked(-1);
    }
    Logger::Event(LogLevel::kInfo, "election_abort",
                  {{"reason", "peer_term_higher"}, {"reply_term", std::to_string(reply_term)}});
    return;
  }
  if (reply_term > raft_state_.CurrentTerm()) {
    (void)StepDownLocked(reply_term, -1);
  }
  Logger::Event(LogLevel::kWarn, "step_down",
                {{"reason", "vote_reply_higher_term"},
                 {"old_term", std::to_string(term)},
                 {"new_term", std::to_string(reply_term)}});
}

auto RaftNode::RequestVotesFromPeers(int term, int last_index, int last_term, bool pre_vote,
                                     const std::vector<int> &voter_ids, std::vector<int> *granted) -> bool {
  for (const int peer : voter_ids) {
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return false;
    }
    if (peer == node_id_) {
      continue;
    }
    RequestVoteRequest request;
    request.term = term;
    request.candidate_id = node_id_;
    request.last_log_index = last_index;
    request.last_log_term = last_term;
    request.pre_vote = pre_vote;
    RequestVoteReply reply;
    if (!transport_->RequestVote(peer, request, &reply)) {
      continue;
    }
    if (reply.granted) {
      granted->push_back(peer);
      continue;
    }
    if ((pre_vote && reply.term >= term) || (!pre_vote && reply.term > term)) {
      AbortElectionOnHigherVoteTerm(pre_vote, term, reply.term);
      return false;
    }
  }
  return true;
}

auto RaftNode::StartElection() -> bool {
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  if (cluster_ports_.empty() || transport_ == nullptr || !CanCampaignLocked()) {
    return AttemptJoinIfNeeded();
  }
  const auto election_started = std::chrono::steady_clock::now();

  // ---- 阶段 1：PreVote（不抬任期、不落盘、不记票）----
  // 先问"如果我真抬任期，有没有可能拿到多数派"：
  //   - 拿不到就不抬 term，不打断现有 leader（分区恢复的旧节点不会把集群打散）；
  //   - 对端只在内存里按日志新旧回答，不改自己的 term/votedFor。
  int prevote_term = 0;
  int last_index = 0;
  int last_term = 0;
  bool membership_mode = false;
  std::vector<int> voter_ids;
  std::vector<int> prevote_grants;
  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return false;
    }
    if (raft_state_.RoleValue() == Role::LEADER) {
      return false;  // 已经是 leader，不需要选举
    }
    membership_mode = membership_enabled_;
    if (membership_mode) {
      if (latest_config_.Empty() || !latest_config_.IsVoter(node_id_)) {
        return false;  // learner / 空配置不竞选
      }
      voter_ids = latest_config_.VoterIds();
    } else {
      voter_ids = VoterIdsLocked();
    }
    prevote_grants.push_back(node_id_);
    prevote_term = raft_state_.CurrentTerm() + 1;  // 只是"想抬到"的任期，先不写
    last_index = log_.LastIndex();
    last_term = log_.LastTerm();
    ResetElectionDeadlineLocked();  // 预投票期间别被自己的超时重复触发
  }
  Logger::Event(LogLevel::kInfo, "election_start",
                {{"proposed_term", std::to_string(prevote_term)},
                 {"last_index", std::to_string(last_index)},
                 {"last_term", std::to_string(last_term)}});

  if (!RequestVotesFromPeers(prevote_term, last_index, last_term, true, voter_ids, &prevote_grants)) {
    return false;
  }
  int prevote_quorum = 0;
  bool prevote_ok = false;
  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return false;
    }
    if (membership_mode && membership_enabled_) {
      // joint: 必须 old AND new 两套 voter 集合各自达到多数派；事实上的
      // granted 集合按 latest 配置重新判定（配置在拉票期间变化时不会误胜）。
      prevote_ok = ElectionQuorumLocked(prevote_grants);
    } else {
      prevote_quorum = RaftNode::QuorumSize(VoterCountLocked());
      prevote_ok = RaftNode::HasQuorum(static_cast<int>(prevote_grants.size()), VoterCountLocked());
    }
    if (!prevote_ok) {
      // R-INV-04：预投票失败也走统一降级；leader_id 保留"最后已知 leader"（不伪造新 leader）。
      BecomeFollowerLocked(raft_state_.LeaderId());
      Logger::Event(LogLevel::kInfo, "election_abort",
                    {{"reason", "prevote_no_quorum"},
                     {"grants", std::to_string(prevote_grants.size())},
                     {"quorum", std::to_string(prevote_quorum)}});
    }
  }
  if (!prevote_ok) {
    return false;  // 预投票都没过：不抬 term、不写盘
  }

  // ---- 阶段 2：正式选举（抬任期、投自己、先落盘、再拉票）----
  elections_total_.Inc();  // 只统计真正进入正式选举的次数
  int term = 0;
  int ballot_last_index = 0;
  int ballot_last_term = 0;
  std::vector<int> ballot_voters;
  bool ballot_membership = false;
  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return false;
    }
    // 方向一 C5：统一的 term 变更入口——先 fsync (term+1, self)，成功后才改内存；
    // 落盘失败则内存 term 不超前磁盘，且本函数不得再对外发 RequestVote。
    if (!BecomeCandidateLocked()) {
      return false;
    }
    term = raft_state_.CurrentTerm();
    // 候选人的选票日志快照必须与"抬 term 之后"的日志一致（本临界区内没有 append 路径）。
    ballot_last_index = log_.LastIndex();
    ballot_last_term = log_.LastTerm();
    ballot_membership = membership_enabled_;
    ballot_voters = ballot_membership ? latest_config_.VoterIds() : VoterIdsLocked();
  }

  std::vector<int> votes_granted{node_id_};
  if (!RequestVotesFromPeers(term, ballot_last_index, ballot_last_term, false, ballot_voters, &votes_granted)) {
    return false;
  }

  int quorum = 0;
  bool vote_ok = false;
  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return false;
    }
    const bool still_candidate = raft_state_.CurrentTerm() == term && raft_state_.RoleValue() == Role::CANDIDATE;
    if (ballot_membership && membership_enabled_) {
      // joint: old AND new 两套多数派；候选人必须仍在 latest voter 集合内。
      vote_ok = still_candidate && latest_config_.IsVoter(node_id_) && ElectionQuorumLocked(votes_granted);
    } else {
      quorum = RaftNode::QuorumSize(VoterCountLocked());
      vote_ok = still_candidate && RaftNode::HasQuorum(static_cast<int>(votes_granted.size()), VoterCountLocked());
    }
    if (!vote_ok) {
      // R-INV-04：新任期里没当选，leader 未知，不能保留旧 term 的 leader 契约。
      BecomeFollowerLocked(-1);
      Logger::Event(LogLevel::kInfo, "election_abort",
                    {{"reason", "vote_no_quorum"},
                     {"votes", std::to_string(votes_granted.size())},
                     {"quorum", std::to_string(quorum)}});
    }
  }
  if (!vote_ok) {
    return false;
  }

  WalEntry noop_entry;
  bool noop_persist_ok = true;
  int noop_index = 0;
  {
    // P0-2：no-op 也是 leader 侧写日志，必须和 Propose 共用同一把 log_append_latch_。
    // 否则 no-op 与并发客户端写的"内存日志顺序 vs WAL 入队顺序"同样可以互换，
    // 恢复后同一下标的条目会错位（WAL 记录不带 Raft index）。
    std::scoped_lock log_append_lock(log_append_latch_);
    {
      std::scoped_lock lock(latch_);
      if (membership_fenced_.load(std::memory_order_acquire)) {
        return false;
      }
      if (raft_state_.CurrentTerm() != term || raft_state_.RoleValue() != Role::CANDIDATE) {
        return false;  // M5 fix: a higher term arrived while waiting for log_append_latch_
      }
      leader_changes_total_.Inc();
      raft_state_.SetRole(Role::LEADER);
      raft_state_.SetLeaderId(node_id_);
      current_term_committed_ = false;  // 新任期必须先提交 no-op 才能确认读点
      InvalidateLeaseLocked();
      leader_since_ = MonotonicNow();
      last_round_ = leader_since_;
      for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
        next_index_[peer] = log_.LastIndex() + 1;
        match_index_[peer] = 0;
      }
      // Raft §8：leader 上任先提交一条当前任期的 no-op，之后 commit_index 才可安全用于读。
      const int last_index = log_.LastIndex();
      noop_entry.term = raft_state_.CurrentTerm();
      noop_entry.lsn = last_index <= log_.BaseIndex() ? 0 : log_.EntryAt(last_index).lsn + 1;
      noop_entry.payload.clear();
      log_.Append(noop_entry);
      noop_index = log_.LastIndex();
      last_ack_[node_id_] = leader_since_;
      for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
        last_ack_[peer] = leader_since_;  // 先给所有 peer 一个宽限起点
      }
    }
    if (deps_.wal_writer != nullptr && !deps_.wal_writer->Append(noop_entry, nullptr)) {
      noop_persist_ok = false;
    }
    if (noop_persist_ok) {
      // R-INV-09：WAL 成功才推进 persisted_index_；self 的多数派进度只认这个值。
      std::scoped_lock lock(latch_);
      persisted_index_ = std::max(persisted_index_, noop_index);
    } else {
      // R-INV-06：no-op 落盘失败必须在**同一把 log_append_latch_ 内**回滚内存日志，
      // 否则内存 LastIndex 比 WAL 多一条，重启前后语义不一致（恢复出的日志比内存少一条）。
      persist_errors_++;
      std::scoped_lock lock(latch_);
      if (noop_index > log_.BaseIndex()) {
        log_.TruncateFrom(noop_index);
      }
      // R-INV-04：no-op 落盘失败 = 本任期不可能再提交，leader 契约必须整体作废。
      BecomeFollowerLocked(-1);
    }
  }
  if (!noop_persist_ok) {
    Logger::Event(LogLevel::kError, "persist_fail", {{"op", "leader_noop"}, {"index", std::to_string(noop_index)}});
    return false;
  }
  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire) || raft_state_.CurrentTerm() != term ||
        raft_state_.RoleValue() != Role::LEADER) {
      return false;  // M5 fix: stepped down during the no-op fsync; never announce/replicate as leader
    }
  }
  Logger::Event(LogLevel::kInfo, "election_win",
                {{"term", std::to_string(term)},
                 {"elapsed_ms", std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - election_started)
                                                   .count())}});
  ReplicateOnce();
  return true;
}

}  // namespace bustub::replication
