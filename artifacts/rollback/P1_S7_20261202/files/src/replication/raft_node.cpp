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
#include "replication/raft_node_internal.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

namespace bustub::replication {
// P1-S4（49b §3.6）：InvokeTestHook 模板移入 raft_node_internal.h；
// 显式 using 保持其余 12 处调用点逐字不变。
using raft_internal::InvokeTestHook;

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

auto RaftNode::QuorumAckedInCurrentTermLocked(int term, int acked_in_term) -> bool {
  if (raft_state_.RoleValue() != Role::LEADER || raft_state_.CurrentTerm() != term) {
    return false;
  }
  return HasQuorum(acked_in_term, static_cast<int>(cluster_ports_.size()));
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

void RaftNode::InvalidateLeaseLocked() { lease_term_ = -1; }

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
  if (deps_.monotonic_now) {
    return deps_.monotonic_now();
  }
  return std::chrono::steady_clock::now();
}

auto RaftNode::InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply {
  SnapshotReply reply;
  // 方向一 C3/C4：安装失败已 fence：拒绝任何后续安装（半安装状态只能靠重启恢复）。
  if (install_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    return reply;
  }
  std::scoped_lock apply_lock(apply_latch_);

  {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    if (request.last_index <= 0 || request.entries.size() != static_cast<std::size_t>(request.last_index)) {
      reply.success = false;  // 只接受"1..last_index 的完整前缀"
      return reply;
    }
    if (request.last_index <= log_.LastIndex()) {
      reply.success = true;  // 本地已经不比快照旧：幂等
      return reply;
    }
    // 关键：前缀不再保留在内存里，只记住 base 的 index/term。
    log_.ResetToBase(request.last_index, request.last_term);
    commit_index_ = request.last_index;
  }
  // doc34 I-7（v1）：内存 base 已重置、SnapshotFile::Write 尚未开始（崩溃后磁盘仍是旧状态）。
  InvokeTestHook(deps_.test_hooks.on_install_stage, 1);

  // 快照落盘：前缀写进 SnapshotFile；WAL 只保留快照之后的尾部（v1 安装后尾部为空）。
  if (deps_.snapshot_file != nullptr) {
    if (!deps_.snapshot_file->Write(request.last_index, request.last_term, request.entries, nullptr)) {
      persist_errors_++;
      std::scoped_lock lock(latch_);
      reply.success = false;
      return reply;
    }
  }
  // doc34 I-7（v1）：SnapshotFile 已落盘、WAL reset 尚未开始。
  InvokeTestHook(deps_.test_hooks.on_install_stage, 2);
  if (deps_.wal_writer != nullptr) {
    // base_index 必须先挪：Reset 会新建一个从 base+1 开始的段。
    if (!deps_.wal_writer->ResetAtBase(request.last_index, {}, nullptr)) {
      persist_errors_++;
      Logger::Event(LogLevel::kError, "install_fail",
                    {{"stage", "wal_reset"}, {"index", std::to_string(request.last_index)}});
      // 方向一 C3/C4（doc34 I-7）：内存 log 已 ResetToBase、WAL 没重置 → 半安装。
      // 不得返回"失败但继续服务"：fence 到重启（重启从磁盘旧 WAL + 旧快照恢复）。
      FenceInstall("install snapshot wal reset failed at index " + std::to_string(request.last_index));
      std::scoped_lock lock(latch_);
      reply.success = false;
      return reply;
    }
  }
  // doc34 I-7（v1）：WAL reset 已完成、reply.success 尚未发出（崩溃后重启自洽，重装幂等）。
  InvokeTestHook(deps_.test_hooks.on_install_stage, 3);

  {
    std::scoped_lock lock(latch_);
    persisted_index_ = request.last_index;
    wal_base_index_ = request.last_index;
    last_applied_ = request.last_index;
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

//===----------------------------------------------------------------------===//
// S5e：Facade 去别名后的访问器 / 命令
// （ReplicaServer 删除引用别名、S6 解散过渡聚合结构后，原先直接读写 Raft 状态的内联代码与
//   快照回调收敛到本段；每个方法都是原临界区的等价封装，不引入新锁、不改变临界区范围）
//===----------------------------------------------------------------------===//

auto RaftNode::Latch() -> std::mutex & { return latch_; }

auto RaftNode::ApplyLatch() -> std::mutex & { return apply_latch_; }

auto RaftNode::ApplyMutex() -> std::mutex & { return apply_mutex_; }

auto RaftNode::SnapshotTermAt(int index) -> int {
  std::scoped_lock lock(latch_);
  // 快照 base 下标没有对应的日志条目，按原 SnapshotContext::term_at 回调约定返回 0。
  return log_.BaseIndex() == index ? 0 : log_.TermAt(index);
}

auto RaftNode::SnapshotBaseIndex() -> int {
  std::scoped_lock lock(latch_);
  return log_.BaseIndex();
}

void RaftNode::CompactRaftLog(int index) {
  std::scoped_lock lock(latch_);
  log_.CompactTo(index);
}

auto RaftNode::ClusterSize() -> int {
  std::scoped_lock lock(latch_);
  return static_cast<int>(cluster_ports_.size());
}

auto RaftNode::OnHigherTerm(int term) -> bool {
  std::scoped_lock lock(latch_);
  if (term <= raft_state_.CurrentTerm()) {
    // 并发的另一条路径已经把 term 抬到 >= reply.term：无需重复降级，视为已处理。
    return true;
  }
  // P0-1 / B4（C4）：快照块回复里的更高 term 同样必须"抬 term = 降级"，并把 hard state
  // 的落盘结果返回给调用方；false 表示降级没落盘，发送方必须计 persist_errors 并让本轮失败。
  return StepDownLocked(term, -1);
}

void RaftNode::OnSnapshotSent(int peer, int index) {
  std::scoped_lock lock(latch_);
  if (peer >= 0 && peer < static_cast<int>(match_index_.size())) {
    match_index_[peer] = std::max(match_index_[peer], index);
    next_index_[peer] = std::max(next_index_[peer], index + 1);
    last_ack_[peer] = MonotonicNow();
  }
}

auto RaftNode::AdoptLeader(int term, int leader_id) -> bool {
  std::scoped_lock lock(latch_);
  if (term < raft_state_.CurrentTerm()) {
    return false;
  }
  if (term > raft_state_.CurrentTerm()) {
    // P0-1：更高任期统一降级（含清票、失效 lease、清 current_term_committed_、落盘）。
    return StepDownLocked(term, leader_id);
  }
  // 同任期认 leader：不能清票——本任期可能已经投过别人，清票会破坏 §5.2 一任期一票。
  // 但 leader 易失状态（current_term_committed_ / lease）必须清（R-INV-04）：
  // 否则被同 term 快照 adopt 收编后仍对外报告"本任期已提交"。
  BecomeFollowerLocked(leader_id);
  // R-SNAP-02：SnapshotService 只在 stage 起点或 term 变化时调用本回调，因此本回调的
  // hard-state fsync 从"每块一次"降到"每个安装 stage ≤1 次（term 变化时再 +1）"。
  return PersistHardStateLocked();
}

auto RaftNode::InstallBase(int index, int term) -> bool {
  // R-SNAP-03：这是安装路径里唯一可能失败的落盘步骤（LogStore::ResetToBase 是纯内存操作，
  // 不会失败）。先 Reset WAL（可能阻塞，必须在 latch_ 之外），成功之后才推进内存 base；
  // 失败时 log_/commit/persisted/last_applied/wal_base 全部保持原值（等价于回滚内存 base），
  // 由 SnapshotService 报 reply.success=false 并让上层重试。
  if (deps_.wal_writer != nullptr && !deps_.wal_writer->ResetAtBase(index, {}, nullptr)) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "install_fail", {{"stage", "wal_reset"}, {"index", std::to_string(index)}});
    // 方向一 C3/C4（doc34 I-5）：本分支说明 restore 已经成功（状态机内存里已是新快照状态），
    // 但 WAL reset 失败 = 内存新、磁盘 base 旧。这不是"可重试的普通失败"：继续服务会继续
    // apply/响应读，重启后又按旧 base 恢复，必然错乱。必须 fence 到重启：
    //   - Propose / Query / AppendEntries / InstallSnapshot / ApplyCommitted 全部拒绝；
    //   - 上层 SQL 入口（ReplicaServer::HandleSql）同样拒绝；
    //   - 重启后 RecoverFromWal 以磁盘为真相恢复（publish 已落盘时按快照 base 自洽）。
    FenceInstall("install_base wal reset failed at index " + std::to_string(index));
    return false;
  }
  std::scoped_lock lock(latch_);
  // 安装快照：base 必须推进到快照下标（本路径只处理快照比本地日志新的情况，见 InstallChunk 前置检查）。
  log_.ResetToBase(index, term);
  // R-SNAP-01：提交点/应用点只允许前进。调用方（ReplicaServer::InstallSnapshotChunk）已持
  // apply_latch_，正常不会有更旧的 ACK 在途；这里仍按"只在 index > 当前值时设置"收口，
  // 杜绝任何路径把 commit_index_/last_applied_ 写回退（回退会让 ApplyCommitted 重复 apply）。
  commit_index_ = std::max(commit_index_, index);
  persisted_index_ = std::max(persisted_index_, index);
  last_applied_ = std::max(last_applied_, index);
  wal_base_index_ = std::max(wal_base_index_.load(), index);
  return true;
}

void RaftNode::FenceInstall(const std::string &reason) {
  // 幂等：只有第一次置位时记录原因并打事件；调用方不得持 latch_（本方法自己取）。
  // install_fenced_ 用 release 存储，保证锁内写好的 reason 对读到 true 的线程可见
  // （InstallFenceReason 会再加锁拷贝，双保险）。
  bool expected = false;
  if (!install_fenced_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::scoped_lock lock(latch_);
    install_fence_reason_ = reason;
  }
  Logger::Event(LogLevel::kError, "install_fenced", {{"reason", reason}});
}

auto RaftNode::InstallFenced() const -> bool { return install_fenced_.load(std::memory_order_acquire); }

auto RaftNode::InstallFenceReason() -> std::string {
  std::scoped_lock lock(latch_);
  return install_fence_reason_;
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
