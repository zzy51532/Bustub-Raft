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
// P1-S4（49b §3.6）：RaftNode::ApplyCommitted（apply 串行区）从 raft_node.cpp 拆出。
// 1 个成员函数定义逐字搬自拆分前 raft_node.cpp 第 630-712 行；只改文件位置，
// 不改函数体 / 锁序 / 调用点；apply_mutex_ 串行区 + 锁外 ApplyBatch 的语义同文件可见。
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
  if (install_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  if ((deps_.state_machine_host == nullptr || !deps_.state_machine_host->HasStateMachine())) {
    // 没有状态机 = 没有 apply 义务：对 ACK 契约（W4）退化为真空成立。
    return true;
  }
  // 与 TakeSnapshot 互斥：快照必须拍在"某个确定下标"的完整状态上（ApplyBatch 与 Serialize 的
  // 互斥由 StateMachineHost::latch_ 负责；apply_mutex_ 只负责 applier 之间串行）。
  std::vector<WalEntry> entries;
  int target = 0;
  {
    std::scoped_lock lock(latch_);
    target = commit_index_;
    if (target <= last_applied_) {
      return true;  // 已经 apply 过（幂等空操作）
    }
    // M1：配置条目（保留前缀）永远不会交给业务状态机（SQL/log/kv 一律跳过）。
    CollectApplyEntriesLocked(last_applied_ + 1, target, &entries);
  }
  if (entries.empty()) {
    std::scoped_lock lock(latch_);
    last_applied_ = std::max(last_applied_, target);
    SyncAppliedConfigLocked();
    return true;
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
  last_applied_ = std::max(last_applied_, target);
  SyncAppliedConfigLocked();
  return true;
}
}  // namespace bustub::replication
