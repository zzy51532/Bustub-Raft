//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// checkpoint_manager.h
//
// Identification: src/include/recovery/checkpoint_manager.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include "buffer/buffer_pool_manager.h"
#include "concurrency/transaction_manager.h"
#include "recovery/log_manager.h"

namespace bustub {

/**
 * CheckpointManager creates consistent checkpoints by blocking all other transactions temporarily.
 */
class CheckpointManager {
 public:
  /** 借用三个管理器指针，不持锁、不刷盘；阻塞事务由 BeginCheckpoint 负责。 */
  CheckpointManager(TransactionManager *transaction_manager, LogManager *log_manager,
                    BufferPoolManager *buffer_pool_manager)
      : transaction_manager_(transaction_manager),
        log_manager_(log_manager),
        buffer_pool_manager_(buffer_pool_manager) {}

  ~CheckpointManager() = default;

  /** 进入 quiesce：持 txn_map_mutex_ 阻塞事务，先刷 WAL 再刷所有脏页。 */
  void BeginCheckpoint();
  /** 退出 quiesce：释放 BeginCheckpoint 的锁让事务恢复；须与 BeginCheckpoint 成对调用。 */
  void EndCheckpoint();

 private:
  TransactionManager *transaction_manager_ __attribute__((__unused__));
  LogManager *log_manager_ __attribute__((__unused__));
  BufferPoolManager *buffer_pool_manager_ __attribute__((__unused__));
};

}  // namespace bustub
