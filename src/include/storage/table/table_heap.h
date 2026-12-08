//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// table_heap.h
//
// Identification: src/include/storage/table/table_heap.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <mutex>  // NOLINT
#include <optional>
#include <utility>

#include "buffer/buffer_pool_manager.h"
#include "common/config.h"
#include "concurrency/lock_manager.h"
#include "concurrency/transaction.h"
#include "recovery/log_manager.h"
#include "storage/page/page_guard.h"
#include "storage/page/table_page.h"
#include "storage/table/table_iterator.h"
#include "storage/table/tuple.h"

namespace bustub {

class TablePage;

/**
 * TableHeap represents a physical table on disk.
 * This is just a doubly-linked list of pages.
 */
class TableHeap {
  friend class TableIterator;

 public:
  ~TableHeap() = default;

  explicit TableHeap(BufferPoolManager *bpm);

  /** Reopen an existing table heap from a checkpoint root page. */
  TableHeap(BufferPoolManager *bpm, page_id_t first_page_id);

  auto InsertTuple(const TupleMeta &meta, const Tuple &tuple, LockManager *lock_mgr = nullptr,
                   Transaction *txn = nullptr, table_oid_t oid = 0) -> std::optional<RID>;

  void UpdateTupleMeta(const TupleMeta &meta, RID rid);

  auto GetTuple(RID rid) -> std::pair<TupleMeta, Tuple>;

  auto GetTupleMeta(RID rid) -> TupleMeta;

  auto MakeIterator() -> TableIterator;

  auto MakeEagerIterator() -> TableIterator;

  /** @return the id of the first page of this table of this table */
  inline auto GetFirstPageId() const -> page_id_t { return first_page_id_; }

  /**
   * @brief 绑定日志管理器，使表堆的写操作走 WAL（write-ahead logging）。
   *
   * 只有 `enable_logging == true` 时才会真正产生日志记录，因此默认行为完全不变。
   * `Catalog::CreateTable` 在创建表堆时会自动调用它。
   */
  void SetLogManager(LogManager *log_manager) { log_manager_ = log_manager; }

  /**
   * @brief 绑定统计回调，使每一次物理插入都顺带更新表的统计信息。
   *
   * 挂在表堆而不是执行器上，是因为 mock 表（`TableGenerator`）也直接调用
   * `TableHeap::InsertTuple` 而不经过执行器；挂在这里才能覆盖两条写入路径。
   * `Catalog::CreateTable` 在创建表堆时会自动调用它。
   */
  void SetStatisticsSink(std::function<void(const Tuple &)> sink) { statistics_sink_ = std::move(sink); }

  auto UpdateTupleInPlace(const TupleMeta &meta, const Tuple &tuple, RID rid,
                          std::function<bool(const TupleMeta &meta, const Tuple &table, RID rid)> &&check = nullptr)
      -> bool;

  /** For binder tests */
  static auto CreateEmptyHeap(bool create_table_heap = false) -> std::unique_ptr<TableHeap> {
    // The input parameter should be false in order to generate an empty heap
    assert(!create_table_heap);
    return std::unique_ptr<TableHeap>(new TableHeap(create_table_heap));
  }

  // The below functions are useful only when you want to implement abort in a way that removes an undo log from the
  // version chain. DO NOT USE THEM if you are unsure what they are supposed to do.
  //
  // And if you decide to use the below functions, DO NOT use the normal ones like `GetTuple`. Having two read locks
  // on the same thing in one thread might cause deadlocks.

  auto AcquireTablePageReadLock(RID rid) -> ReadPageGuard;

  auto AcquireTablePageWriteLock(RID rid) -> WritePageGuard;

  void UpdateTupleInPlaceWithLockAcquired(const TupleMeta &meta, const Tuple &tuple, RID rid, TablePage *page);

  auto GetTupleWithLockAcquired(RID rid, const TablePage *page) -> std::pair<TupleMeta, Tuple>;

  auto GetTupleMetaWithLockAcquired(RID rid, const TablePage *page) -> TupleMeta;

 private:
  /** Used for binder tests */
  explicit TableHeap(bool create_table_heap = false);

  BufferPoolManager *bpm_;
  page_id_t first_page_id_{INVALID_PAGE_ID};

  /** 日志管理器（可为 nullptr）。由 `Catalog::CreateTable` 注入，用于写 WAL。 */
  LogManager *log_manager_{nullptr};

  /** 统计回调（可为空）。由 `Catalog::CreateTable` 注入，用于维护 `TableStatistics`。 */
  std::function<void(const Tuple &)> statistics_sink_{nullptr};

  std::mutex latch_;
  page_id_t last_page_id_{INVALID_PAGE_ID}; /* protected by latch_ */
};

}  // namespace bustub
