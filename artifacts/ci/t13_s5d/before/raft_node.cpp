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
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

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
// 持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复
// （S5b：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 / 错误路径逐字保留，
//   只把状态前缀 raft_core_ 换成 core_、ReplicaServer 成员依赖换成 deps_ 借来的指针）
//===----------------------------------------------------------------------===//

void RaftNode::SetNodeId(int node_id) {
  std::scoped_lock lock(core_.latch_);
  node_id_ = node_id;
}

auto RaftNode::NodeId() -> int {
  std::scoped_lock lock(core_.latch_);
  return node_id_;
}

auto RaftNode::PersistHardStateLocked() -> bool {
  if (deps_.hard_state == nullptr) {
    return true;
  }
  // 同一临界区内一次取 (currentTerm, votedFor) 的只读快照：分两次读 getter 可能被
  // 并发推进打断，落盘出"新 term 配旧票"的撕裂组合（RaftState::SnapshotHardState 就是为此设计）。
  const auto snapshot = core_.raft_state_.SnapshotHardState();
  if (!deps_.hard_state->Save(snapshot.current_term, snapshot.voted_for, nullptr)) {
    core_.persist_errors_++;
    Logger::Event(LogLevel::kError, "persist_fail",
                  {{"op", "hard_state"}, {"term", std::to_string(snapshot.current_term)}});
    return false;
  }
  return true;
}

auto RaftNode::LoadHardState(std::string *error) -> bool {
  if (deps_.hard_state == nullptr) {
    return true;
  }
  if (!deps_.hard_state->Load(error)) {
    return false;
  }
  std::scoped_lock lock(core_.latch_);
  core_.raft_state_.SetCurrentTerm(deps_.hard_state->Term());
  core_.raft_state_.SetVotedFor(deps_.hard_state->VotedFor());
  return true;
}

auto RaftNode::CompactWal(int upto_index) -> bool {
  if (deps_.wal_writer == nullptr) {
    return true;
  }
  std::string error;
  if (!deps_.wal_writer->TruncateStorage(upto_index, &error)) {
    core_.persist_errors_++;
    Logger::Event(LogLevel::kError, "wal_gc_fail", {{"index", std::to_string(upto_index)}, {"error", error}});
    return false;
  }
  if (upto_index > core_.wal_base_index_.load()) {
    core_.wal_base_index_ = upto_index;
  }
  core_.wal_compactions_total_.Inc();
  Logger::Event(LogLevel::kInfo, "wal_gc",
                {{"base", std::to_string(upto_index)},
                 {"segments", std::to_string(deps_.wal_storage == nullptr ? 0 : deps_.wal_storage->SegmentCount())}});
  return true;
}

auto RaftNode::WalFsyncCount() const -> std::uint64_t {
  return deps_.wal_writer == nullptr ? 0 : deps_.wal_writer->FsyncCount();
}

auto RaftNode::RecoverFromWal(std::string *error) -> bool {
  if (deps_.wal_storage == nullptr) {
    return true;
  }
  std::vector<WalEntry> snapshot_entries;
  int base_index = 0;
  int base_term = 0;
  bool state_restored = false;

  // 优先用 v2（状态机快照）；没有就退回 v1（单文件，内容是日志前缀）。
  if (deps_.snapshot_store != nullptr &&
      (deps_.state_machine_host != nullptr && deps_.state_machine_host->HasStateMachine()) &&
      deps_.snapshot_store->LatestIndex() > 0) {
    std::string state_path;
    std::uint64_t state_size = 0;
    if (deps_.snapshot_store->LatestStatePath(&base_index, &base_term, &state_path, error)) {
      if (!deps_.state_machine_host->RestoreFromFile(state_path)) {
        std::ifstream fallback(state_path, std::ios::binary | std::ios::ate);
        if (!fallback) {
          if (error != nullptr) {
            *error = "cannot open snapshot state file";
          }
          return false;
        }
        state_size = static_cast<std::uint64_t>(fallback.tellg());
        fallback.seekg(0);
        std::vector<char> state(static_cast<std::size_t>(state_size));
        if (state_size != 0 && !fallback.read(state.data(), static_cast<std::streamsize>(state_size))) {
          if (error != nullptr) {
            *error = "cannot read snapshot state file";
          }
          return false;
        }
        if (!deps_.state_machine_host->Restore(state.data(), state.size())) {
          if (error != nullptr) {
            *error = "state machine rejected snapshot payload";
          }
          return false;
        }
      } else {
        std::error_code fs_error;
        state_size = static_cast<std::uint64_t>(std::filesystem::file_size(state_path, fs_error));
      }
    } else {
      std::vector<char> state;
      if (!deps_.snapshot_store->Load(&base_index, &base_term, &state, error)) {
        return false;
      }
      if (!deps_.state_machine_host->Restore(state.data(), state.size())) {
        if (error != nullptr) {
          *error = "state machine rejected snapshot payload";
        }
        return false;
      }
      state_size = state.size();
    }
    if (deps_.snapshot_service != nullptr) {
      deps_.snapshot_service->SetPosition(base_index, state_size);
    }
    state_restored = true;
  } else if (deps_.snapshot_file != nullptr && deps_.snapshot_file->Exists()) {
    if (!deps_.snapshot_file->Read(&base_index, &base_term, &snapshot_entries, error)) {
      return false;
    }
    if (static_cast<int>(snapshot_entries.size()) != base_index) {
      if (error != nullptr) {
        *error = "snapshot entry count does not match last_index";
      }
      return false;
    }
    // v1 快照存的是日志前缀：挂状态机时用前缀重放一遍，把状态"补"出来。
    if ((deps_.state_machine_host != nullptr && deps_.state_machine_host->HasStateMachine())) {
      deps_.state_machine_host->Reset();
      for (const auto &entry : snapshot_entries) {
        deps_.state_machine_host->Apply(entry);
      }
      state_restored = true;
      if (deps_.snapshot_service != nullptr) {
        deps_.snapshot_service->SetPosition(base_index, 0);
      }
    }
  }
  std::vector<WalEntry> tail;
  // 分段 WAL 靠 base_index 跳过"已经进快照"的旧段；单文件实现忽略这一步。
  // 快照比日志的回收点还旧 = 中段日志已经没了，装出来的状态一定是错的。
  if (base_index < deps_.wal_storage->BaseIndex()) {
    if (error != nullptr) {
      *error = "snapshot is older than the compacted wal (snapshot=" + std::to_string(base_index) +
               ", wal=" + std::to_string(deps_.wal_storage->BaseIndex()) + ")";
    }
    return false;
  }
  deps_.wal_storage->SetBaseIndex(base_index);
  if (!deps_.wal_storage->Recover(&tail, error)) {
    return false;
  }
  {
    std::scoped_lock lock(core_.latch_);
    // 恢复 = 快照前缀 + WAL 尾部；内存里仍然只保留尾部。
    core_.log_.ResetToBase(base_index, base_term);
    core_.log_.Append(tail);
    core_.persisted_index_ = base_index + static_cast<int>(tail.size());
    // 快照覆盖的部分是已提交的；尾部提交点由 leader 后续的 AppendEntries 告知。
    core_.commit_index_ = base_index;
    // 尾部还没提交，所以状态机只到 base_index 为止。
    core_.last_applied_ = base_index;
  }
  (void)state_restored;
  core_.wal_base_index_ = base_index;
  // 恢复完成后再启动组提交线程，避免 writer 与恢复并发访问同一个文件。
  if (deps_.wal_writer != nullptr && !deps_.wal_writer->Start(error)) {
    return false;
  }
  return true;
}

void RaftNode::ApplyCommitted() {
  // R-INV-08：三个调用点都会并发进入本函数——raft 线程的 ReplicateOnce()、客户端
  // Propose() 线程、worker 线程的 Apply()/AppendEntries。只把 entries 拷贝放在
  // core_.latch_ 里、ApplyBatch 放在锁外，会让两个调用者都读到同一个 core_.last_applied_ = k，各自
  // Apply 同一批 (k, target] → 非幂等状态机重复生效。因此用独立的 core_.apply_mutex_ 把
  // "读 target/core_.last_applied_ → 取 entries → ApplyBatch → 写回 core_.last_applied_" 包成一个临界区。
  //
  // 为什么不复用现有锁（详见 tcp_transport.h 字段注释）：
  //   - core_.latch_：ApplyBatch 必须留在 core_.latch_ 外（apply 慢不阻塞选举/心跳/复制）；
  //   - core_.apply_latch_：只覆盖 follower 的 AppendEntries，leader 侧调用点不受保护，而且 Apply()
  //     已持有它，再取会自死锁。
  // 锁序：core_.apply_latch_ → core_.apply_mutex_ → core_.latch_ → StateMachineHost::latch_（没有反方向路径）。
  // 持锁期间不调用任何 RPC / 快照：只有一次内存 ApplyBatch 和两次极短的 core_.latch_ 区间。
  std::scoped_lock apply_serial(core_.apply_mutex_);
  if ((deps_.state_machine_host == nullptr || !deps_.state_machine_host->HasStateMachine())) {
    return;
  }
  // 与 TakeSnapshot 互斥：快照必须拍在"某个确定下标"的完整状态上（ApplyBatch 与 Serialize 的
  // 互斥由 StateMachineHost::latch_ 负责；core_.apply_mutex_ 只负责 applier 之间串行）。
  std::vector<WalEntry> entries;
  int target = 0;
  {
    std::scoped_lock lock(core_.latch_);
    target = core_.commit_index_;
    if (target <= core_.last_applied_) {
      return;
    }
    entries.reserve(static_cast<std::size_t>(target - core_.last_applied_));
    for (int index = core_.last_applied_ + 1; index <= target; ++index) {
      auto entry = core_.log_.EntryAt(index);
      entry.index = index;
      entries.push_back(std::move(entry));
    }
  }
  // 状态机 Apply 放在 raft 锁外：apply 慢不阻塞选举/心跳/复制。
  deps_.state_machine_host->ApplyBatch(entries);
  std::scoped_lock lock(core_.latch_);
  core_.last_applied_ = std::max(core_.last_applied_, target);
}

auto RaftNode::InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply {
  std::scoped_lock apply_lock(core_.apply_latch_);
  SnapshotReply reply;

  {
    std::scoped_lock lock(core_.latch_);
    reply.term = core_.raft_state_.CurrentTerm();
    if (request.last_index <= 0 || request.entries.size() != static_cast<std::size_t>(request.last_index)) {
      reply.success = false;  // 只接受"1..last_index 的完整前缀"
      return reply;
    }
    if (request.last_index <= core_.log_.LastIndex()) {
      reply.success = true;  // 本地已经不比快照旧：幂等
      return reply;
    }
    // 关键：前缀不再保留在内存里，只记住 base 的 index/term。
    core_.log_.ResetToBase(request.last_index, request.last_term);
    core_.commit_index_ = request.last_index;
  }

  // 快照落盘：前缀写进 SnapshotFile；WAL 只保留快照之后的尾部（这里是空的）。
  if (deps_.snapshot_file != nullptr) {
    if (!deps_.snapshot_file->Write(request.last_index, request.last_term, request.entries, nullptr)) {
      core_.persist_errors_++;
      std::scoped_lock lock(core_.latch_);
      reply.success = false;
      return reply;
    }
  }
  if (deps_.wal_writer != nullptr) {
    // base_index 必须先挪：Reset 会新建一个从 base+1 开始的段。
    if (!deps_.wal_writer->ResetAtBase(request.last_index, {}, nullptr)) {
      core_.persist_errors_++;
      std::scoped_lock lock(core_.latch_);
      reply.success = false;
      return reply;
    }
  }

  {
    std::scoped_lock lock(core_.latch_);
    core_.persisted_index_ = request.last_index;
    core_.wal_base_index_ = request.last_index;
    core_.last_applied_ = request.last_index;
    if (deps_.snapshot_service != nullptr) {
      deps_.snapshot_service->SetPosition(request.last_index, 0);
    }
    reply.success = true;
  }
  // 状态机用快照里的前缀重建（v1 协议里前缀就是日志条目，重放即"恢复状态"）。
  if (deps_.state_machine_host != nullptr && deps_.state_machine_host->HasStateMachine()) {
    deps_.state_machine_host->Reset();
    for (const auto &entry : request.entries) {
      deps_.state_machine_host->Apply(entry);
    }
  }
  if (deps_.install_snapshots_total != nullptr) {
    deps_.install_snapshots_total->Inc();
  }
  return reply;
}

void RaftNode::ResetElectionDeadlineLocked() {
  // S3/B2：算法收敛到 RaftNode 纯函数（线程局部 RNG + 每节点 id*47ms 偏置 +
  // 非法配置夹紧），这里只负责写回 core_.election_deadline_。
  core_.election_deadline_ =
      RaftNode::ResetElectionDeadline(std::chrono::steady_clock::now(), node_id_, core_.election_timeout_ms_);
}

auto RaftNode::MajorityIndexLocked() -> int {
  // S3/B2：算法收敛到 RaftNode 纯函数。n 取 core_.match_index_ 的大小（SetClusterPorts 保证与
  // core_.cluster_ports_ 同尺寸），自身进度用 core_.log_.LastIndex() 覆盖；n == 0 时纯函数直接返回
  // self_last_index，等价于旧实现的单节点分支。
  return RaftNode::MajorityIndex(node_id_, core_.log_.LastIndex(), core_.match_index_);
}

void RaftNode::AdvanceCommitLocked() {
  // S3/B2：算法收敛到 RaftNode 纯函数（Raft §5.4.2）。两处刻意保留的语义：
  //   1) 纯函数把扫描起点夹到 LastIndex()，follower 回包 match 虚高时不再越界读日志；
  //   2) core_.commit_index_ 只增不减（扫描只可能找到更大的下标），且只提交 current_term 的条目；
  //      core_.current_term_committed_ 与 core_.commit_index_ 一起由返回值覆盖，避免只更新其中一个。
  const int candidate = MajorityIndexLocked();
  const CommitAdvance progress =
      RaftNode::AdvanceCommitIndex(core_.log_, core_.raft_state_.CurrentTerm(), candidate,
                                   CommitAdvance{core_.commit_index_, core_.current_term_committed_});
  core_.commit_index_ = progress.commit_index;
  core_.current_term_committed_ = progress.current_term_committed;
}

//===----------------------------------------------------------------------===//
// follower 入站（S5c：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 / 错误路径逐字保留，
// 只把状态前缀 raft_core_ 换成 core_、ReplicaServer 成员依赖换成 deps_ 借来的指针）
//===----------------------------------------------------------------------===//

/**
 * R-INV-04：所有"没有更高 term"的降级收口（调用方必须持有 core_.latch_）。
 *
 * 与 StepDownLocked 的区别：term / votedFor 不变，所以不落盘；但 leader 相关的
 * 易失状态必须一起清理，避免 follower 上残留 leader 契约：
 *   - role = FOLLOWER（candidate / leader 一律退回 follower）；
 *   - leader_id = 传入值（-1 = 未知 leader）；
 *   - core_.current_term_committed_ = false（本任期不再代表"已提交过日志"）；
 *   - lease 失效（core_.lease_term_ = -1）；
 *   - 重置选举 deadline（给新 leader 留出第一轮心跳的时间）。
 *
 * 使用路径：CheckQuorum 退位、PreVote / 正式投票失败、选举 hard-state 落盘失败、
 * no-op 落盘失败、同 term AppendEntries 让位、同 term 快照 adopt 等。
 */
void RaftNode::BecomeFollowerLocked(int leader_id) {
  core_.raft_state_.SetRole(Role::FOLLOWER);
  core_.raft_state_.SetLeaderId(leader_id);
  core_.current_term_committed_ = false;  // 降级后本节点不再能代表"本任期已提交过日志"
  InvalidateLeaseLocked();
  ResetElectionDeadlineLocked();
}

/**
 * P0-1：收到更高 term 时统一的降级收口（调用方必须持有 core_.latch_）。
 *
 * 做齐 Raft Figure 2 的 term 变更语义：core_.raft_state_.StepDown(term, leader_id)
 * 一次收口 currentTerm/votedFor/role/leaderId（votedFor 清 -1、role 降 FOLLOWER），
 * 再清 core_.current_term_committed_、失效 lease、重置选举 deadline；返回 false 表示
 * hard state 没落盘——调用方绝不能把 granted=true / 成功回复发出去。
 *
 * 调用契约：term 必须严格大于当前 term；同 term 降级请用 BecomeFollowerLocked。
 */
auto RaftNode::StepDownLocked(int term, int leader_id) -> bool {
  assert(term > core_.raft_state_.CurrentTerm());
  core_.raft_state_.StepDown(term, leader_id);
  // StepDown 已写 role/leaderId；再走一遍统一清理是幂等的，保证两条降级路径语义一致。
  BecomeFollowerLocked(leader_id);
  return PersistHardStateLocked();
}

auto RaftNode::Vote(const RequestVoteRequest &request) -> RequestVoteReply {
  std::scoped_lock lock(core_.latch_);
  RequestVoteReply reply;

  if (request.pre_vote) {
    // PreVote 只回答"如果你真来拉票我会不会投你"：不抬任期、不落盘、不记票。
    reply.term = core_.raft_state_.CurrentTerm();
    if (request.term < core_.raft_state_.CurrentTerm()) {
      return reply;
    }
    const int last_index = core_.log_.LastIndex();
    const int last_term = core_.log_.LastTerm();
    reply.granted = request.last_log_term > last_term ||
                    (request.last_log_term == last_term && request.last_log_index >= last_index);
    return reply;
  }

  if (request.term < core_.raft_state_.CurrentTerm()) {
    reply.term = core_.raft_state_.CurrentTerm();
    return reply;  // 过期候选人：拒绝
  }
  if (request.term > core_.raft_state_.CurrentTerm()) {
    // P0-1：抬 term 必须同时降级成 follower。旧实现只改 term/vote，
    // 被隔离的旧 leader 会继续以 LEADER 身份用新 term 发 AppendEntries，覆盖已提交条目。
    // 落盘失败就不投票（granted 保持 false），绝不能先把 granted=true 发出去。
    if (!StepDownLocked(request.term, -1)) {
      reply.term = core_.raft_state_.CurrentTerm();
      return reply;
    }
  }
  reply.term = core_.raft_state_.CurrentTerm();

  // §5.4.1：候选人日志必须至少和我一样新，否则不投票。
  const int last_index = core_.log_.LastIndex();
  const int last_term = core_.log_.LastTerm();
  const bool up_to_date =
      request.last_log_term > last_term || (request.last_log_term == last_term && request.last_log_index >= last_index);
  if (!up_to_date) {
    return reply;
  }
  if (core_.raft_state_.VotedFor() != -1 && core_.raft_state_.VotedFor() != request.candidate_id) {
    return reply;  // 本任期已经投给别人
  }

  // 关键顺序：先 fsync 投票记录，再把 granted=true 发出去。
  const int previous_vote = core_.raft_state_.VotedFor();
  core_.raft_state_.SetVotedFor(request.candidate_id);
  if (!PersistHardStateLocked()) {
    core_.raft_state_.SetVotedFor(previous_vote);  // 落盘失败就回滚，绝不能假装投过
    return reply;
  }
  reply.granted = true;
  ResetElectionDeadlineLocked();  // 投了票就重置选举计时，给候选人时间拉票
  return reply;
}

/** Apply one AppendEntries request to the local log (paper Figure 2, follower side). */
auto RaftNode::AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply {
  // T05/C15-6：停机中快速失败——不再截断/追加日志、不再写 WAL，让 Stop() 的 worker join
  // 尽快返回。reply.success=false 是安全的：leader 会把这条当丢包，恢复后重发。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    AppendEntriesReply reply;
    std::scoped_lock lock(core_.latch_);
    reply.term = core_.raft_state_.CurrentTerm();
    reply.success = false;
    return reply;
  }
  // 整条请求串行化：日志落盘要被排在同一顺序上（follower 只有一个 leader，不会成为瓶颈）。
  std::scoped_lock apply_lock(core_.apply_latch_);

  AppendEntriesReply reply;
  std::vector<WalEntry> to_persist;
  int rewind_records = -1;

  {
    std::scoped_lock lock(core_.latch_);
    if (request.term < core_.raft_state_.CurrentTerm()) {
      reply.term = core_.raft_state_.CurrentTerm();
      return reply;
    }
    if (request.term > core_.raft_state_.CurrentTerm()) {
      // P0-1：更高任期统一降级（清票 / 失效 lease / 清 core_.current_term_committed_ / 落盘）。
      // 落盘失败就不认这个 leader：后面的截断/追加也不能做，否则会用未持久化的 term 回 ACK。
      if (!StepDownLocked(request.term, request.leader_id)) {
        reply.term = core_.raft_state_.CurrentTerm();
        return reply;
      }
    } else {
      // 同 term 的合法 leader AE：candidate（或同 term 双 leader）必须退位。
      // 不能清票——本任期可能已经投给别人，清票会破坏"一任期一票"；
      // 但 leader 易失状态（core_.current_term_committed_ / lease）必须统一清掉（R-INV-04）。
      BecomeFollowerLocked(request.leader_id);
    }
    reply.term = core_.raft_state_.CurrentTerm();

    const int last = core_.log_.LastIndex();
    if (request.prev_log_index > last) {
      reply.x_len = last + 1;
      return reply;
    }
    if (request.prev_log_index >= core_.log_.BaseIndex() &&
        core_.log_.TermAt(request.prev_log_index) != request.prev_log_term) {
      const int x_term = core_.log_.TermAt(request.prev_log_index);
      int x_index = request.prev_log_index;
      while (x_index > core_.log_.BaseIndex() && core_.log_.TermAt(x_index - 1) == x_term) {
        x_index--;
      }
      reply.x_term = x_term;
      reply.x_index = x_index;
      return reply;
    }

    int truncated_at = -1;
    for (size_t i = 0; i < request.entries.size(); i++) {
      const int index = request.prev_log_index + 1 + static_cast<int>(i);
      if (index <= core_.log_.BaseIndex()) {
        continue;  // 已经压进快照的前缀：跳过，不重复写
      }
      const auto &entry = request.entries[i];
      if (index <= core_.log_.LastIndex()) {
        if (core_.log_.TermAt(index) != entry.term) {
          core_.log_.TruncateFrom(index);
          truncated_at = index;
          core_.log_.Append(entry);
        }
      } else {
        core_.log_.Append(entry);
      }
    }

    if (deps_.wal_writer != nullptr) {
      if (truncated_at > 0) {
        rewind_records = truncated_at - 1;
      }
      const int start_index = std::max(
          {(truncated_at > 0) ? truncated_at : core_.persisted_index_ + 1, core_.log_.BaseIndex() + 1});
      for (int index = start_index; index <= core_.log_.LastIndex(); ++index) {
        to_persist.push_back(core_.log_.EntryAt(index));
      }
    }
  }

  // ---- 锁外落盘：一次组提交把这一批记录 fsync 掉 ----
  if (deps_.wal_writer != nullptr) {
    const auto wal_started = std::chrono::steady_clock::now();
    bool ok = true;
    if (rewind_records >= 0) {
      ok = deps_.wal_writer->RewindTo(static_cast<std::size_t>(rewind_records), nullptr);
    }
    if (ok && !to_persist.empty()) {
      ok = deps_.wal_writer->AppendBatch(to_persist, nullptr);
    }
    core_.wal_append_latency_.Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - wal_started).count());
    if (!ok) {
      core_.persist_errors_++;
      Logger::Event(LogLevel::kError, "persist_fail",
                    {{"op", "append_entries"}, {"match_index", std::to_string(core_.log_.LastIndex())}});
      std::scoped_lock lock(core_.latch_);
      reply.success = false;
      return reply;
    }
  }

  {
    std::scoped_lock lock(core_.latch_);
    if (deps_.wal_writer != nullptr) {
      core_.persisted_index_ = core_.log_.LastIndex();
    }
    if (request.leader_commit > core_.commit_index_) {
      core_.commit_index_ = std::min(request.leader_commit, core_.log_.LastIndex());
    }
    reply.success = true;
    reply.match_index = core_.log_.LastIndex();
  }
  // ACK 之前把提交点推进到状态机：客户端看到 success 时，状态已经可见。
  ApplyCommitted();
  return reply;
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
