//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_node_internal.h
//
// Identification: src/replication/raft_node_internal.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S4（49b §3.6）：RaftNode 拆分的内部共享声明层。
//
// 只放跨 TU 共用的测试崩溃点钩子转发模板 InvokeTestHook（原 raft_node.cpp 匿名命名
// 空间里的 TU 级模板）。S4 后 raft_node.cpp（12 处调用）与 raft_apply.cpp（2 处调用）
// 共用；后续 S6/S7 把 replication/snapshot 定义搬出后仍由本头提供。模板在头里必须
// inline（否则每个 TU 复制一份），且不 include test/support/crash_point.h（doc33 §1.3
// 硬边界）；钩子指针仍来自 RaftDeps::test_hooks，默认全 nullptr，生产零行为变化。
//
// 内部层：不属于 61 条兼容 API（src/include/replication/raft_node.h 零改动）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <vector>

namespace bustub::replication {
class StateMachineHost;
struct WalEntry;
namespace raft_internal {

/**
 * 方向一 C2/C5：调用测试崩溃点钩子（默认 nullptr = 生产零行为变化）。
 *
 * 调用点必须在**锁外 / 短临界区**，且回调实现不得重入 RaftNode（只允许记录或崩溃）；
 * 详见 raft_test_hooks.h 的 RaftTestHooks 注释。生产代码不 include test/support/crash_point.h。
 */
template <typename Hook, typename... Args>
inline void InvokeTestHook(Hook hook, Args... args) {
  if (hook != nullptr) {
    hook(args...);
  }
}

/** 把一批日志条目交付状态机；成员配置条目（保留前缀）不进业务状态机（SQL/log/kv 均跳过）。 */
void ApplyEntriesToStateMachine(StateMachineHost *host, const std::vector<WalEntry> &entries);

}  // namespace raft_internal
}  // namespace bustub::replication
