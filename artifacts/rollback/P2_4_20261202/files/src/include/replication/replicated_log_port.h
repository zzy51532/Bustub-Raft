//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replicated_log_port.h
//
// Identification: src/include/replication/replicated_log_port.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

#include "common/config.h"

namespace bustub::replication {

/**
 * 生产侧（`LogManager`）对"可复制日志"的最小端口。
 *
 * P4b 引入本接口的唯一目的：把 legacy 的进程内 Raft harness `ReplicatedWal` 从生产
 * 静态库 `bustub` 的链接依赖里摘出去。
 *
 *   - 生产代码（`src/recovery/log_manager.cpp`、`TransactionManager`）只依赖本头文件
 *     的虚接口，不再 include / 调用 `replicated_wal.h`；
 *   - `ReplicatedWal`（`src/replication/replicated_wal.cpp`，已标 [[deprecated]]）
 *     实现本接口，被编进独立的 `bustub_legacy_replication` 静态库，只有测试/演示目标
 *     显式链接它；
 *   - 因此 `bustub`（生产 target）不含 `ReplicatedWal` 的任何符号，也不链接 legacy 库。
 *
 * 接口刻意只保留 `LogManager` 实际用到的两个方法（Append / CommittedLsn），避免复制层
 * 的测试语义（选举、快照、传输）泄进生产头文件。wire / disk / ReplicaServer 61 API
 * 均不受影响。
 */
class ReplicatedLogPort {
 public:
  virtual ~ReplicatedLogPort() = default;

  /**
   * 追加一条序列化后的 WAL 记录；返回日志下标，失败返回 -1。
   * 语义与原 `ReplicatedWal::Append(payload, lsn)` 完全一致。
   */
  virtual auto Append(const std::string &payload, lsn_t lsn) -> int = 0;

  /** 多数派已提交的最大 LSN（未提交时返回 INVALID_LSN）。 */
  virtual auto CommittedLsn() -> lsn_t = 0;
};

}  // namespace bustub::replication
