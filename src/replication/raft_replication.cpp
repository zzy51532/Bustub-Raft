//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_replication.cpp
//
// Identification: src/replication/raft_replication.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// RaftNode 复制与写路径：多数派下标计算、commit 推进、AppendEntries、
// ReplicateOnce 与 Propose。
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <cstddef>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "raft_node_internal.h"
#include "replication/client_messages.h"
#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/raft_transport.h"
#include "replication/snapshot_service.h"
#include "replication/wal_entry.h"
#include "replication/wal_writer.h"

namespace bustub::replication {
using raft_internal::InvokeTestHook;  // P1-S4 起模板在 raft_node_internal.h

auto RaftNode::MajorityIndexLocked() -> int {
  // R-INV-09：自己的进度取 min(内存 LastIndex, persisted_index_)——刚 append、WAL 未 fsync 的
  // 条目若算作已复制，单节点 commit 会越过持久点，崩溃后丢"已提交"数据；min 同时防御
  // persisted_index_ 因截断/安装快照暂时超过内存末尾的窗口。
  // 算法与 n==0（单节点）语义由纯函数 MajorityIndex 负责（SetClusterPorts 保证两者同尺寸）。
  const int self_persisted = std::min(log_.LastIndex(), persisted_index_);
  if (!membership_enabled_) {
    return RaftNode::MajorityIndex(node_id_, self_persisted, match_index_);
  }
  if (latest_config_.Empty()) {
    return 0;  // 还没有配置（空盘 join）：不能推进 commit
  }
  // M1/M2：多数派只由 voter 组成；learner 的 match_index 再高也不参与 commit 候选。
  // joint 配置对 old voters 与 new voters 分别取多数派下标，再取较小值
  // （= old majority AND new majority，绝不是按并集取多数派）。
  //
  // 成员模式额外把候选夹到 leader 自己已 fsync 的位置：刚追加但 WAL 尚未落盘的
  // 配置条目即使已被多数 follower 收到，也不能被 leader 计为已提交（否则 WAL
  // append/fsync 失败回滚日志时，committed_config_ 会越过被截断的条目而无法恢复）。
  return std::min(QuorumCandidateIndex(latest_config_, node_id_, self_persisted, match_index_), self_persisted);
}

void RaftNode::AdvanceCommitLocked() {
  // 两处刻意保留的语义：①纯函数把扫描起点夹到 LastIndex()，follower 回包 match 虚高时不再
  // 越界读日志；②commit_index_ 只增不减、只提交 current_term 的条目；current_term_committed_
  // 与 commit_index_ 由返回值一起覆盖，避免只更新其中一个。
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return;
  }
  const int candidate = MajorityIndexLocked();
  const CommitAdvance progress = RaftNode::AdvanceCommitIndex(log_, raft_state_.CurrentTerm(), candidate,
                                                              CommitAdvance{commit_index_, current_term_committed_});
  commit_index_ = progress.commit_index;
  current_term_committed_ = progress.current_term_committed;
  if (!SyncCommittedConfigLocked()) {
    // 配置链推进失败：FenceMembershipLocked 已降级并置位 fatal fence；
    // 不再执行任何以 committed_config_ 为依据的 leader 自移除/服务逻辑。
    return;
  }
  if (membership_enabled_ && raft_state_.RoleValue() == Role::LEADER && !committed_config_.Empty() &&
      !committed_config_.IsVoter(node_id_) && !latest_config_.IsVoter(node_id_)) {
    // M5 fix: a learner promoted by an uncommitted joint config may legally win
    // a joint-quorum election.  Its committed config is still the pre-promotion
    // simple config (where it is only a learner), so checking committed alone
    // made it step down on the first replication tick, before joint/C_new could
    // commit (election livelock).  Self-removal only applies once neither the
    // committed nor the latest configuration lists this node as a voter.
    // M-6：C_new 已提交且 committed config 不再包含自己，退位/retired 之前的崩溃点。
    InvokeTestHook(deps_.test_hooks.leader_c_new_committed_before_retire, committed_config_.index);
    // M3 自移除的前置保障：new voters 不含自己时，只在 C_new 已提交（committed
    // 配置不再把自己算作 voter）后停止服务，绝不用旧配置继续当 leader。
    BecomeFollowerLocked(-1);
    Logger::Event(LogLevel::kInfo, "step_down", {{"reason", "leader_removed_by_committed_config"}});
  }
}

//===----------------------------------------------------------------------===//
// follower 入站（S5c：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 / 错误路径逐字保留，
// 只把状态前缀换成 RaftNode 直接成员、ReplicaServer 成员依赖换成 deps_ 借来的指针）
//===----------------------------------------------------------------------===//

/**
 * Apply one AppendEntries request to the local log (paper Figure 2, follower side).
 *
 * M4 race fix: the whole follower append + WAL persist is serialized with leader-side
 * appends (Propose / StartElection no-op / config append) via log_append_latch_.
 * Without this, a node that just won an election and queued its no-op in WAL but has
 * not yet advanced persisted_index_ can also process an AppendEntries from another
 * leader. The follower path then starts to_persist at persisted_index_+1 and writes
 * the already-queued no-op a SECOND time; every later log entry is shifted by one in
 * the WAL, so recovery rejects config entries with "config index/term does not match
 * its log entry". Lock order: log_append_latch_ -> apply_latch_ -> latch_ (no path
 * holding apply_latch_ ever waits for log_append_latch_).
 *
 * M5: `RewindTo(records)` takes a count of records after the snapshot base, never
 * an absolute index; truncating a conflicting tail with base>0 must subtract
 * `log_.BaseIndex()` or the follow-up persist fails forever.  ACK visibility:
 * `after_apply_before_reply` (A-3) and `after_apply_before_ack` (A-4) fire after
 * ApplyCommitted, before reply returns; WAL success alone gates replication ACK
 * for ordinary state-machine apply exceptions (they are counted internally and
 * never turn an ACK into a lie). Membership-config fatal failures are different:
 * they fence the node and force reply.success=false (both while scanning config
 * entries and after ApplyCommitted).
 */
auto RaftNode::AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply {
  if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
    AppendEntriesReply reply;
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.success = false;
    return reply;
  }
  // T05/C15-6：停机中快速失败——不再截断/追加日志、不再写 WAL，让 Stop() 的 worker join
  // 尽快返回。reply.success=false 是安全的：leader 会把这条当丢包，恢复后重发。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    AppendEntriesReply reply;
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.success = false;
    return reply;
  }
  std::scoped_lock log_append_lock(log_append_latch_);
  // 整条请求串行化：日志落盘要被排在同一顺序上（follower 只有一个 leader，不会成为瓶颈）。
  std::scoped_lock apply_lock(apply_latch_);
  AppendEntriesReply reply;
  std::vector<WalEntry> to_persist;
  bool has_config_entry = false;
  int rewind_records = -1;
  int before_last_index = 0;
  int after_last_index = 0;
  int conflict_index = -1;
  std::vector<WalEntry> replaced_tail;
  bool rewind_applied = false;  // RewindTo 是否已成功（成功才允许下调 persisted_index_）

  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      reply.term = raft_state_.CurrentTerm();
      reply.success = false;
      return reply;
    }
    // M3: retired nodes ignore replication and never bump their term for it.
    if (IsRetiredLocked() || request.term < raft_state_.CurrentTerm()) {
      reply.term = raft_state_.CurrentTerm();
      return reply;
    }
    if (request.term > raft_state_.CurrentTerm()) {
      // P0-1：更高任期统一降级（清票 / 失效 lease / 清 current_term_committed_ / 落盘）。
      // 落盘失败就不认这个 leader：后面的截断/追加也不能做，否则会用未持久化的 term 回 ACK。
      if (!StepDownLocked(request.term, request.leader_id)) {
        reply.term = raft_state_.CurrentTerm();
        return reply;
      }
    } else {
      BecomeFollowerLocked(request.leader_id);
    }
    reply.term = raft_state_.CurrentTerm();

    const int last = log_.LastIndex();
    before_last_index = last;
    if (request.prev_log_index > last) {
      reply.x_len = last + 1;
      return reply;
    }
    if (request.prev_log_index >= log_.BaseIndex() && log_.TermAt(request.prev_log_index) != request.prev_log_term) {
      const int x_term = log_.TermAt(request.prev_log_index);
      int x_index = request.prev_log_index;
      while (x_index > log_.BaseIndex() && log_.TermAt(x_index - 1) == x_term) {
        x_index--;
      }
      reply.x_term = x_term;
      reply.x_index = x_index;
      return reply;
    }
    if (!ValidateIncomingConfigEntriesLocked(request)) {
      reply.success = false;
      return reply;
    }

    int truncated_at = -1;
    for (size_t i = 0; i < request.entries.size(); i++) {
      const int index = request.prev_log_index + 1 + static_cast<int>(i);
      if (index <= log_.BaseIndex()) {
        continue;  // 已经压进快照的前缀：跳过，不重复写
      }
      const auto &entry = request.entries[i];
      if (IsMembershipEntryPayload(entry.payload)) {
        has_config_entry = true;
      }
      if (index <= log_.LastIndex()) {
        if (log_.TermAt(index) != entry.term) {
          // 方向一 C2：第一次冲突截断前保存被覆盖的旧尾部（F-2 回滚用）。
          if (conflict_index < 0) {
            conflict_index = index;
            replaced_tail = log_.Slice(index, before_last_index);
          }
          log_.TruncateFrom(index);
          truncated_at = index;
          log_.Append(entry);
        }
      } else {
        log_.Append(entry);
      }
    }
    after_last_index = log_.LastIndex();
    if (!RebuildLatestConfigLocked()) {
      // 配置链非法：节点已 fence，不能继续持久化/ACK 这批条目。
      reply.term = raft_state_.CurrentTerm();
      reply.success = false;
      reply.match_index = 0;
      return reply;
    }

    if (deps_.wal_writer != nullptr) {
      if (truncated_at > 0) {
        rewind_records = truncated_at - 1 - log_.BaseIndex();
      }
      const int start_index =
          std::max({(truncated_at > 0) ? truncated_at : persisted_index_ + 1, log_.BaseIndex() + 1});
      for (int index = start_index; index <= log_.LastIndex(); ++index) {
        to_persist.push_back(log_.EntryAt(index));
      }
    }
  }

  // ---- 锁外落盘：一次组提交把这一批记录 fsync 掉 ----
  if (deps_.wal_writer != nullptr) {
    // 方向一 C2：F-1 崩溃点探针——内存日志已改、WAL 尚未写（只在确实有 WAL 动作时触发）。
    if (rewind_records >= 0 || !to_persist.empty()) {
      InvokeTestHook(deps_.test_hooks.follower_before_wal_write, after_last_index);
    }
    const auto wal_started = std::chrono::steady_clock::now();
    bool ok = true;
    if (rewind_records >= 0) {
      ok = deps_.wal_writer->RewindTo(static_cast<std::size_t>(rewind_records), nullptr);
      rewind_applied = ok;
      if (ok) {
        // 方向一 C2：F-2 崩溃点探针——冲突截断已落盘、re-append 尚未完成。
        InvokeTestHook(deps_.test_hooks.follower_after_rewind, after_last_index);
      }
    }
    if (ok && !to_persist.empty()) {
      ok = deps_.wal_writer->AppendBatch(to_persist, nullptr);
      if (ok) {
        // 方向一 C2：F-3 崩溃点探针——WAL fsync 成功、reply.success=true 尚未发出。
        InvokeTestHook(deps_.test_hooks.follower_after_wal_fsync, after_last_index);
        if (has_config_entry) {
          InvokeTestHook(deps_.test_hooks.follower_after_config_fsync, after_last_index);
        }
      }
    }
    wal_append_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - wal_started).count());
    if (!ok) {
      // C2（W2/R-INV-06）：WAL 失败不得 ACK，回滚内存日志并让 leader 重发。
      persist_errors_++;
      Logger::Event(LogLevel::kError, "persist_fail",
                    {{"op", "append_entries"}, {"match_index", std::to_string(after_last_index)}});
      bool rollback_done = false;
      int rollback_last_index = 0;
      {
        std::scoped_lock lock(latch_);
        rollback_last_index = log_.LastIndex();
        // 只有"日志末尾仍是本请求改完的位置"时才敢整体回滚；若后台线程在这个窗口内
        // 又追加了条目（例如选举胜利后的 no-op），保守起见不再动日志（日志事件会记录）。
        if (rollback_last_index == after_last_index) {
          if (conflict_index > 0) {
            // 冲突截断把旧尾部丢掉了：先截掉本请求的新条目，再把旧尾部原样放回。
            log_.TruncateFrom(conflict_index);
            log_.Append(replaced_tail);
          } else if (after_last_index > before_last_index) {
            log_.TruncateFrom(before_last_index + 1);
          }
          rollback_done = true;
          if (!RebuildLatestConfigLocked()) {
            // 回滚后的日志仍含非法配置链：已 fence，明确失败返回。
            reply.term = raft_state_.CurrentTerm();
            reply.success = false;
            reply.match_index = 0;
            return reply;
          }
          // RewindTo 成功：persisted_index_ 必须夹到 base+rewind_records。
          if (rewind_applied) {
            persisted_index_ = std::min(persisted_index_, log_.BaseIndex() + rewind_records);
          }
        }
        reply.term = raft_state_.CurrentTerm();
        reply.success = false;
        reply.match_index = 0;
      }
      if (!rollback_done) {
        Logger::Event(LogLevel::kWarn, "append_entries_rollback_skipped",
                      {{"reason", "concurrent_log_append"}, {"last_index", std::to_string(rollback_last_index)}});
      }
      return reply;
    }
  }

  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      reply.term = raft_state_.CurrentTerm();
      reply.success = false;
      reply.match_index = 0;
      return reply;
    }
    if (deps_.wal_writer != nullptr) {
      persisted_index_ = log_.LastIndex();
    }
    if (request.leader_commit > commit_index_) {
      commit_index_ = std::min(request.leader_commit, log_.LastIndex());
      if (!SyncCommittedConfigLocked()) {
        reply.term = raft_state_.CurrentTerm();
        reply.success = false;
        reply.match_index = 0;
        return reply;
      }
    }
    reply.success = true;
    reply.match_index = log_.LastIndex();
  }
  (void)ApplyCommitted();
  if (membership_fenced_.load(std::memory_order_acquire)) {
    // ApplyCommitted 发现 applied 配置链非法，或 fence 在本函数收尾阶段被其他路径置位：
    // 只要观察到成员 fatal fence，就撤回复制 ACK（即使本批条目已 apply），避免 leader
    // 继续把该节点计为已确认。
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.success = false;
    reply.match_index = 0;
  }
  InvokeTestHook(deps_.test_hooks.after_apply_before_reply, reply.match_index);
  InvokeTestHook(deps_.test_hooks.after_apply_before_ack, reply.success, reply.match_index);
  return reply;
}

//===----------------------------------------------------------------------===//
// leader 循环与客户端路径（S5d：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 /
// 错误路径 / 时序常量逐字保留，只把状态前缀换成 RaftNode 直接成员、ReplicaServer
// 成员依赖换成 deps_ 借来的指针 / 钩子；Raft 线程对象仍由本类拥有）
//===----------------------------------------------------------------------===//

void RaftNode::RenewLeaseIfQuorumLocked(int round_term, const std::vector<int> &round_acked) {
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return;
  }
  if (lease_read_enabled_ && LeaseConfigSafeLocked() && (!membership_enabled_ || HasStableSimpleConfigLocked()) &&
      QuorumAckedInCurrentTermLocked(round_term, round_acked)) {
    lease_term_ = round_term;
    lease_config_revision_ = membership_enabled_ ? latest_config_.revision : 0;
    lease_expiry_ = MonotonicNow() + std::chrono::milliseconds(lease_duration_ms_);
    lease_renewals_total_.Inc();
  }
}

void RaftNode::ReplicateOnce() {
  // T05/C15-6：停机中不再组包、不再发 RPC、不再推进 commit/lease（LK15-15）。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    return;
  }
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return;
  }
  struct Outgoing {
    int peer{0};
    AppendEntriesRequest request;
  };
  std::vector<Outgoing> outgoing;
  std::vector<int> need_snapshot;
  int round_term = 0;
  std::vector<int> round_acked{node_id_};  // 自己（是否计入某侧由 voter 集合决定）
  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire) || raft_state_.RoleValue() != Role::LEADER ||
        transport_ == nullptr) {
      return;
    }
    round_term = raft_state_.CurrentTerm();
    last_round_ = MonotonicNow();
    for (int peer : ReplicaIdsLocked()) {
      if (peer == node_id_) {
        continue;
      }
      // follower 需要的位置已经被压进快照：逐条 AppendEntries 已经补不上了，
      // 只能整份状态传过去（分块）。
      if (log_.BaseIndex() > 0 && next_index_[peer] <= log_.BaseIndex() && QueueSnapshotLocked(peer, &need_snapshot)) {
        continue;
      }
      const int next = std::max(1, std::min(next_index_[peer], log_.LastIndex() + 1));
      AppendEntriesRequest request;
      request.term = raft_state_.CurrentTerm();
      request.leader_id = node_id_;
      request.prev_log_index = next - 1;
      request.prev_log_term = log_.TermAt(next - 1);
      request.leader_commit = commit_index_;
      // 按条目数+帧字节预算分批：一帧装不下时不能整包发，否则编码失败会被当成网络失败，
      // next_index 永远不动，落后的 follower 就永久卡住（回归测试见 append_batch_test）。
      if (deps_.fill_append_entries != nullptr) {
        deps_.fill_append_entries(log_, next, &request);
      }
      outgoing.push_back(Outgoing{peer, std::move(request)});
    }
  }

  for (auto &item : outgoing) {
    AppendEntriesReply reply;
    if (!transport_->SendAppendEntries(item.peer, item.request, &reply)) {
      continue;
    }
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return;
    }
    if (raft_state_.CurrentTerm() > round_term) {
      // 本轮组包后本地任期已经推进（例如另一线程收到更高 term）：本轮回复全部作废。
      return;
    }
    if (reply.term > raft_state_.CurrentTerm()) {
      // P0-1：AE 回复里看到更高任期，统一降级（含失效 lease / 清 current_term_committed_）。
      (void)StepDownLocked(reply.term, -1);
      return;
    }
    // R-INV-11：只有"reply.term == 本轮 term"的回包才作数：
    //   - term 更小 = 对旧一轮请求的延迟/伪造回复：不能推进 match/next/lease，更不能推进 commit；
    //   - term 相同 = 对端在当前任期回应了本 leader（check-quorum 的"peer 活着"证据）。
    // success 决定的是"日志是否被接受"：只有 success==true 才能推进 match/next 与 lease
    // 的多数派确认（R-INV-15）；success==false 只能用于日志回退，不能算作"承认本任期领导权"。
    if (reply.term != round_term) {
      continue;
    }
    last_ack_[item.peer] = MonotonicNow();
    if (reply.success) {
      // M1：只有 voter 的 ACK 才计入当前任期多数派确认（learner 不计票）。
      if (IsVoterLocked(item.peer)) {
        round_acked.push_back(item.peer);
      }
      match_index_[item.peer] = std::max(match_index_[item.peer], reply.match_index);
      next_index_[item.peer] = match_index_[item.peer] + 1;
    } else if (reply.x_len > 0 && reply.x_term == 0) {
      next_index_[item.peer] = std::max(1, reply.x_len);
    } else if (reply.x_term != 0) {
      int last_of_x_term = -1;
      for (int i = log_.LastIndex(); i > log_.BaseIndex(); --i) {
        if (log_.TermAt(i) == reply.x_term) {
          last_of_x_term = i;
          break;
        }
      }
      next_index_[item.peer] = std::max(1, last_of_x_term != -1 ? last_of_x_term + 1 : reply.x_index);
    } else {
      next_index_[item.peer] = std::max(1, next_index_[item.peer] - 1);
    }
  }

  if (membership_fenced_.load(std::memory_order_acquire)) {
    return;
  }
  for (int peer : need_snapshot) {
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return;
    }
    const auto snapshot_started = std::chrono::steady_clock::now();
    if (deps_.snapshot_service != nullptr) {
      (void)deps_.snapshot_service->SendToPeer(peer);
    }
    if (deps_.snapshot_send_latency != nullptr) {
      deps_.snapshot_send_latency->Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - snapshot_started).count());
    }
  }

  {
    std::scoped_lock lock(latch_);
    if (membership_fenced_.load(std::memory_order_acquire)) {
      return;
    }
    RenewLeaseIfQuorumLocked(round_term, round_acked);
    AdvanceCommitLocked();
  }
  // commit 推进后要把状态机推到新的 commit 点，否则 ReadIndex 等 last_applied 会超时。
  // 方向一 C2：apply 失败不影响复制/提交本身（Raft 语义），只由 ApplyCommitted 内部
  // apply_errors_ + `apply_fail` 事件观测；下一个 tick / Propose 会再重试。
  if (membership_fenced_.load(std::memory_order_acquire)) {
    return;
  }
  (void)ApplyCommitted();
}

auto RaftNode::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply {
  const auto propose_start = std::chrono::steady_clock::now();
  ProposeReply reply;
  WalEntry entry;
  // M1：配置条目的保留前缀只允许内部成员变更路径写入，客户端 Propose 一律拒绝。
  if (IsMembershipEntryPayload(payload)) {
    return RejectMembershipProposal(&reply, propose_start);
  }
  if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    propose_failures_total_.Inc();
    propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
    return reply;
  }
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    propose_failures_total_.Inc();
    propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
    return reply;
  }
  // P0-2：log_.Append 的"逻辑下标顺序"必须和 deps_.wal_writer->Append 的"入队顺序"一致。
  // WAL 记录不带 Raft index（恢复时下标 = base + 文件物理顺序），两个并发 Propose
  // 若各自在 latch_ 里拿到 index 5/6、却在释放锁后按抢 WalWriter 队列的顺序入队，
  // 重启后 index 5/6 的 payload 会互换；同 term 的分叉不会被冲突检测发现。
  // 用独立的 log_append_latch_ 把这两个动作包成一个顺序临界区（不复用 apply_latch_）。
  {
    std::scoped_lock log_append_lock(log_append_latch_);
    {
      std::scoped_lock lock(latch_);
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      if (membership_fenced_.load(std::memory_order_acquire) || raft_state_.RoleValue() != Role::LEADER ||
          (membership_enabled_ && !latest_config_.IsMember(node_id_))) {
        append_rejects_total_.Inc();
        propose_failures_total_.Inc();
        propose_latency_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
        return reply;
      }
      entry.term = raft_state_.CurrentTerm();
      entry.lsn = lsn;
      entry.payload = payload;
      log_.Append(entry);
      reply.index = log_.LastIndex();
    }

    // 方向一 C2：P-1 崩溃点探针——内存日志已 append、wal_writer->Append 尚未调用。
    // 锁外调用（此时只持 log_append_latch_，不持 latch_），默认 nullptr 生产零变化。
    if (deps_.wal_writer != nullptr) {
      InvokeTestHook(deps_.test_hooks.before_wal_append, reply.index);
    }

    const auto wal_started = std::chrono::steady_clock::now();
    const bool wal_ok = deps_.wal_writer == nullptr || deps_.wal_writer->Append(entry, nullptr);
    if (deps_.wal_writer != nullptr) {
      wal_append_latency_.Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - wal_started).count());
    }
    if (!wal_ok) {
      propose_failures_total_.Inc();
      persist_errors_++;
      Logger::Event(LogLevel::kError, "persist_fail", {{"op", "propose"}, {"index", std::to_string(reply.index)}});
      // R-INV-06：WAL append/fsync 失败必须把刚 append 进内存的条目回滚掉，且不得返回成功。
      // 还持有 log_append_latch_，所以能安全地把 log_ 截回本条之前（并发 Propose 不可能
      // 在这条之后追加）；不回滚会让内存日志比 WAL 多一条：重启前后 LastIndex 不一致，
      // 而且这条未持久化条目可能被复制到 follower 后被当成"已提交"。
      // 同时把 reply.index 清零：失败回复里的 index 不能指向一个不存在的条目。
      {
        std::scoped_lock lock(latch_);
        if (reply.index > log_.BaseIndex()) {
          log_.TruncateFrom(reply.index);
        }
        // 该条目可能已被并发的 ReplicateOnce 复制出去并推进过 per-peer 进度：
        // 内存日志已撤销它，就必须把 match/next 一并夹回"本条之前"，否则后续提交
        // 会把这个不存在的下标当成已复制（R-INV-09 的 per-peer 版本）。
        for (auto &match : match_index_) {
          match = std::min(match, reply.index - 1);
        }
        for (auto &next : next_index_) {
          next = std::max(1, std::min(next, reply.index));
        }
      }
      reply.index = 0;
      reply.success = false;
      return reply;
    }
    // 方向一 C2：P-3 崩溃点探针——WAL write+fsync 已成功、persisted_index_ 尚未更新（仍持 log_append_latch_）。
    if (deps_.wal_writer != nullptr) {
      InvokeTestHook(deps_.test_hooks.after_wal_append, reply.index);
    }
    {
      std::scoped_lock lock(latch_);
      persisted_index_ = std::max(persisted_index_, reply.index);
    }
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
  bool committed = false;
  // 停机时立即跳出等待循环：最后一个未提交的 Propose 不应把 Shutdown 拖住 10s。
  // 方向一 W3：commit_index_ >= reply.index 才说明多数派 match 已过该下标，且
  // AdvanceCommitLocked 只提交当前任期条目；在满足前绝不返回 success。
  while (!(deps_.stopping != nullptr && deps_.stopping->load()) && std::chrono::steady_clock::now() < deadline) {
    {
      std::scoped_lock lock(latch_);
      if (membership_fenced_.load(std::memory_order_acquire) || raft_state_.RoleValue() != Role::LEADER) {
        reply.term = raft_state_.CurrentTerm();
        reply.leader_id = raft_state_.LeaderId();
        return reply;
      }
      if (commit_index_ >= reply.index) {
        // INVARIANT：此处只记"已提交"，success 要等 W4（apply 完成）之后才置位。
        reply.term = raft_state_.CurrentTerm();
        committed = true;
        break;
      }
    }
    if (deps_.stopping != nullptr && deps_.stopping->load()) {
      break;
    }
    ReplicateOnce();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (committed) {
    // 返回 success 之前把状态机推到该下标：调用方看到成功即可读到自己写的数据。
    // 方向一 C2（G1 / ACK W4）：apply 失败时绝不能返回 success —— 否则客户端以为
    // "写成功"但本节点状态机没有这一条，违反"ACK ⇒ 本节点状态机已可见"。
    if (!ApplyCommitted()) {
      propose_failures_total_.Inc();
      propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
      reply.success = false;
      std::scoped_lock lock(latch_);
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    // 四条件全部成立（W1 已在入口检查、W2 WAL 已 fsync、W3 多数派已提交、W4 已 apply）。
    // 方向一 C5（doc34 §6 A-3）：last_applied_ 已写回、ACK 结论尚未 finalize。
    InvokeTestHook(deps_.test_hooks.after_apply_before_reply, reply.index);
    reply.success = true;
    // 方向一 C5（doc34 §6 A-4）：ACK 已 finalize、即将 return（客户端收到 ACK 的最近指令边界）。
    InvokeTestHook(deps_.test_hooks.after_apply_before_ack, reply.success, reply.index);
    appends_total_.Inc();
    propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
    return reply;
  }
  propose_failures_total_.Inc();
  propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
  std::scoped_lock lock(latch_);
  reply.term = raft_state_.CurrentTerm();
  reply.leader_id = raft_state_.LeaderId();
  return reply;
}

}  // namespace bustub::replication
