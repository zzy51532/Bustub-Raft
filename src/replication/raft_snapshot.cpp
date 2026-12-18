//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_snapshot.cpp
//
// Identification: src/replication/raft_snapshot.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S7（49b §3.9）：RaftNode 的快照安装 / SnapshotContext 回调 / FENCE 路径（从 raft_node.cpp 拆出）。
// 11 个成员函数定义逐字搬自拆分前 raft_node.cpp 第 308-385 / 399-413 / 420-508 行：
//   InstallSnapshot（v1 安装：内存 base → SnapshotFile → WAL reset，doc34 I-7 三阶段）；
//   SnapshotTermAt / SnapshotBaseIndex / CompactRaftLog（快照上下文查询 + 日志 GC）；
//   OnHigherTerm / OnSnapshotSent / AdoptLeader（安装期 term / match / leader 回调）；
//   InstallBase / FenceInstall / InstallFenced / InstallFenceReason（v2 安装 base + FENCE）。
// 只改文件位置：不改函数体 / 锁序（latch_ / apply_latch_）/ SnapshotService 交互 / 崩溃点钩子；
// InstallBase 的 WAL reset 失败 → FenceInstall 路径（R-SNAP-03/04）仍集中在本文件可见。
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <cstddef>
#include <mutex>  // NOLINT
#include <string>

#include "raft_node_internal.h"
#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/state_machine_host.h"
#include "replication/wal_writer.h"

namespace bustub::replication {
using raft_internal::ApplyEntriesToStateMachine;
using raft_internal::InvokeTestHook;  // P1-S4 起模板在 raft_node_internal.h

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
    if (IsRetiredLocked()) {
      reply.success = false;  // M3: retired nodes ignore snapshot installs and higher terms
      return reply;
    }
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
    if (membership_enabled_) {
      RebuildConfigsFromV1PrefixLocked(request.entries, request.last_index);
    }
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
    ApplyEntriesToStateMachine(deps_.state_machine_host, request.entries);
  }
  if (deps_.install_snapshots_total != nullptr) {
    deps_.install_snapshots_total->Inc();
  }
  return reply;
}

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
  if (IsRetiredLocked()) {
    return false;  // M3: retired nodes ignore snapshot chunks/terms (no term bump, no install)
  }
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

}  // namespace bustub::replication
