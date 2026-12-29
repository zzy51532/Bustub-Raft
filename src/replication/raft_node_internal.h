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
// RaftNode 的内部共享声明层。
//
// 只放跨 TU 共用的测试崩溃点钩子转发模板 InvokeTestHook，由 raft_node.cpp（12 处调用）
// 与 raft_apply.cpp（2 处调用）共用。模板在头里必须 inline（否则每个 TU 复制一份），且
// 不 include test/support/crash_point.h（硬边界）；钩子指针来自 RaftDeps::test_hooks，
// 默认全 nullptr，生产零行为变化。
//
// 内部层：不属于公开兼容 API（src/include/replication/raft_node.h 为公开访问面）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <vector>

namespace bustub::replication {
class StateMachineHost;
struct WalEntry;
namespace raft_internal {

/**
 * 调用测试崩溃点钩子（默认 nullptr = 生产零行为变化）。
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
