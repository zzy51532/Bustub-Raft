//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_apply.cpp
//
// Identification: src/replication/raft_apply.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// RaftNode::ApplyCommitted（apply 串行区）：apply_mutex_ 串行化 applier，
// 状态机 ApplyBatch 在锁外执行。
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <mutex>  // NOLINT
#include <string>
#include <vector>

#include "raft_node_internal.h"
#include "replication/log.h"
#include "replication/state_machine_host.h"

namespace bustub::replication {
// P1-S4（49b §3.6）：InvokeTestHook 模板移入 raft_node_internal.h；
// 显式 using 保持原 2 处调用点（ApplyCommitted 内）逐字不变。
using raft_internal::InvokeTestHook;

auto RaftNode::ApplyCommitted() -> bool {
  // R-INV-08：三个调用点都会并发进入本函数——raft 线程的 ReplicateOnce()、客户端
  // Propose() 线程、worker 线程的 Apply()/AppendEntries。只把 entries 拷贝放在
  // latch_ 里、ApplyBatch 放在锁外，会让两个调用者都读到同一个 last_applied_ = k，各自
  // Apply 同一批 (k, target] → 非幂等状态机重复生效。因此用独立的 apply_mutex_ 把
  // "读 target/last_applied_ → 取 entries → ApplyBatch → 写回 last_applied_" 包成一个临界区。
  //
  // 为什么不复用现有锁（详见 tcp_transport.h 字段注释）：
  //   - latch_：ApplyBatch 必须留在 latch_ 外（apply 慢不阻塞选举/心跳/复制）；
  //   - apply_latch_：只覆盖 follower 的 AppendEntries，leader 侧调用点不受保护，而且 Apply()
  //     已持有它，再取会自死锁。
  // 锁序：apply_latch_ → apply_mutex_ → latch_ → StateMachineHost::latch_（没有反方向路径）。
  // 持锁期间不调用任何 RPC / 快照：只有一次内存 ApplyBatch 和两次极短的 latch_ 区间。
  std::scoped_lock apply_serial(apply_mutex_);
  // 方向一 C3/C4：安装失败已 fence（restore 之后 WAL reset 失败 = 内存状态机已换新、
  // 日志 base 未推进的半安装）。此时必须停止一切 apply，否则会把新一批日志应用到
  // 一个"不属于当前 base"的状态机上，重启后重复生效/错位。返回 false 让调用方不得 ACK。
  if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  // 与 TakeSnapshot 互斥：快照必须拍在"某个确定下标"的完整状态上（ApplyBatch 与 Serialize 的
  // 互斥由 StateMachineHost::latch_ 负责；apply_mutex_ 只负责 applier 之间串行）。
  //
  // 关键：捕获 target=commit_index_、校验 applied 配置链到该 target、收集 entries 必须在
  // 同一次 latch_ 临界区完成。commit_index_ 可被并发 AppendEntries/AdvanceCommitLocked
  // 推进；若先校验一次再释放 latch_ 重新读 commit_index_，两次锁之间新提交的非法配置会
  // 绕过校验，其后的业务条目就可能先被 ApplyBatch（fail-open）。本函数只处理自己捕获的
  // target，后续新提交由下一次 ApplyCommitted 按它捕获的 target 重新校验。
  std::vector<WalEntry> entries;
  int target = 0;
  {
    std::scoped_lock lock(latch_);
    if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
      return false;
    }
    target = commit_index_;
    // 成员配置前置校验：必须在把任何日志条目交给状态机之前确认 [applied_scanned_+1, target]
    // 的配置链可解码且可推进。无状态机的成员节点同样要校验，配置推进义务不依赖业务状态机。
    if (membership_enabled_) {
      int invalid_index = 0;
      std::string config_error;
      if (!ComputeAppliedConfigLocked(target, nullptr, nullptr, &invalid_index, &config_error)) {
        Logger::Event(LogLevel::kError, "membership_apply_invalid",
                      {{"index", std::to_string(invalid_index)}, {"error", config_error}});
        FenceMembershipLocked("applied config invalid at index " + std::to_string(invalid_index) + ": " + config_error);
        return false;
      }
    }
    if (deps_.state_machine_host == nullptr || !deps_.state_machine_host->HasStateMachine()) {
      // 没有状态机 = 没有 apply 义务：对 ACK 契约（W4）退化为真空成立（配置链仍已校验）。
      return true;
    }
    if (target <= last_applied_) {
      return true;  // 已经 apply 过（幂等空操作）
    }
    // M1：配置条目（保留前缀）永远不会交给业务状态机（SQL/log/kv 一律跳过）。
    CollectApplyEntriesLocked(last_applied_ + 1, target, &entries);
    if (entries.empty()) {
      // 只含配置条目的 apply：仍在同一临界区内推进 last_applied_ 与 applied 配置；
      // 失败时回滚 last_applied_，确保水位不越过非法条目。
      const int previous_last_applied = last_applied_;
      last_applied_ = std::max(last_applied_, target);
      if (!SyncAppliedConfigLocked()) {
        last_applied_ = previous_last_applied;
        return false;
      }
      return true;
    }
  }
  // 状态机 Apply 放在 raft 锁外：apply 慢不阻塞选举/心跳/复制。
  //
  // WHY 返回 bool：异常若穿出 Propose / raft 线程，调用方无法判断"这条到底 apply 了没有"；
  // 返回 false 让失败可传播——异常 ⇒ apply_errors_++ + `apply_fail` 事件，且**不推进
  // last_applied_**。Propose 据此不返回 success；AppendEntries/ReplicateOnce 保持复制 ACK
  // （只看落盘）但 apply 失败可观测。
  // INVARIANT：异常发生在批次中途时状态机可能已 apply 了前缀，本函数不推进 last_applied_，
  // 后续重试可能重复应用该前缀——状态机异常属"不可恢复故障"，调用方不得 ACK。
  try {
    if (deps_.test_hooks.mid_apply_batch == nullptr) {
      // 生产路径：一次 ApplyBatch（Host 锁只取一次）。
      deps_.state_machine_host->ApplyBatch(entries);
    } else {
      // 测试模式（doc34 §6 A-1）：逐条 apply 暴露崩溃点指令边界；仅探针非空时走本分支，
      // 生产装配方永不设置该钩子（C1 静态门禁检查）。
      int applied_in_batch = 0;
      for (const auto &entry : entries) {
        deps_.state_machine_host->Apply(entry);
        ++applied_in_batch;
        InvokeTestHook(deps_.test_hooks.mid_apply_batch, entry.index, applied_in_batch);
      }
    }
  } catch (const std::exception &e) {
    apply_errors_++;
    Logger::Event(
        LogLevel::kError, "apply_fail",
        {{"target", std::to_string(target)}, {"last_applied", std::to_string(last_applied_)}, {"error", e.what()}});
    return false;
  } catch (...) {
    apply_errors_++;
    Logger::Event(
        LogLevel::kError, "apply_fail",
        {{"target", std::to_string(target)}, {"last_applied", std::to_string(last_applied_)}, {"error", "unknown"}});
    return false;
  }
  // 方向一 C5（doc34 §6 A-2）：ApplyBatch 成功、last_applied_ 尚未写回。
  // 锁外调用（当前持 apply_mutex_，不持 latch_）；默认 nullptr 生产零行为变化。
  InvokeTestHook(deps_.test_hooks.after_apply_before_last_applied, target);
  std::scoped_lock lock(latch_);
  if (install_fenced_.load(std::memory_order_acquire) || membership_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  last_applied_ = std::max(last_applied_, target);
  return SyncAppliedConfigLocked();
}
}  // namespace bustub::replication
