//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// checkpoint_manager.cpp
//
// Identification: src/recovery/checkpoint_manager.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "recovery/checkpoint_manager.h"

namespace bustub {

void CheckpointManager::BeginCheckpoint() {
  // 1. 阻塞所有事务：txn_map_mutex_ 被 TransactionManager::Begin/Commit/Abort
  //    独占锁定（见 transaction_manager.cpp），此处以独占方式持有它，新事务无法开始、
  //    已有事务无法提交/中止，系统进入 quiesce 状态。
  //    注意：锁要一直持有到 EndCheckpoint 才释放（评测要求事务在 EndCheckpoint 之后才恢复）。
  transaction_manager_->txn_map_mutex_.lock();

  // 2. 先把 WAL 落盘（WAL 先于数据页，保证"页的 LSN <= persistent_lsn_"，
  //    崩溃后可用日志重做/回滚到一致状态）。ForceFlush 唤醒刷盘线程并等待
  //    persistent_lsn_ 追上 next_lsn_ - 1。
  log_manager_->ForceFlush();

  // 3. 再把所有脏页刷盘（BufferPoolManager::FlushAllPages 对页表中每个页调用
  //    FlushPage：写盘成功后清除 is_dirty_）。此后内存页与磁盘页一致，
  //    且所有已提交变更都已持久化，构成一致性检查点。
  buffer_pool_manager_->FlushAllPages();
}

void CheckpointManager::EndCheckpoint() {
  // 释放 BeginCheckpoint 中持有的 txn_map_mutex_，事务恢复执行，检查点完成。
  // 与 BeginCheckpoint 成对调用（Begin 未调用就调 End 是未定义行为）。
  transaction_manager_->txn_map_mutex_.unlock();
}

}  // namespace bustub
