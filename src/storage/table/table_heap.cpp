//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// table_heap.cpp
//
// Identification: src/storage/table/table_heap.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <cassert>
#include <mutex>  // NOLINT
#include <utility>

#include "common/config.h"
#include "common/exception.h"
#include "common/logger.h"
#include "common/macros.h"
#include "common/trace.h"
#include "concurrency/transaction.h"
#include "fmt/format.h"
#include "recovery/log_record.h"
#include "storage/page/page_guard.h"
#include "storage/page/table_page.h"
#include "storage/table/table_heap.h"
#include <cstdio>

namespace bustub {

namespace {

/**
 * @brief 是否应该为这次写操作产生 WAL 记录。
 *
 * `enable_logging` 默认是 false（见 config.cpp），只有显式启动日志线程
 * （`LogManager::RunFlushThread()`）之后才会真正写日志，因此不影响默认行为。
 */
inline auto ShouldLog(LogManager *log_manager) -> bool { return log_manager != nullptr && enable_logging; }

}  // namespace

/**
 * Create a table heap without a transaction. (open table)
 * @param buffer_pool_manager the buffer pool manager
 * @param first_page_id the id of the first page
 */
TableHeap::TableHeap(BufferPoolManager *bpm) : bpm_(bpm) {
  // Initialize the first table page.
  first_page_id_ = bpm->NewPage();
  last_page_id_ = first_page_id_;

  auto guard = bpm->WritePage(first_page_id_);
  auto first_page = guard.AsMut<TablePage>();
  BUSTUB_ASSERT(first_page != nullptr,
                "Couldn't create a page for the table heap. Have you completed the buffer pool manager project?");

  first_page->Init();
}

TableHeap::TableHeap(BufferPoolManager *bpm, page_id_t first_page_id) : bpm_(bpm) {
  first_page_id_ = first_page_id;
  last_page_id_ = first_page_id;
  auto page_id = first_page_id;
  while (page_id != INVALID_PAGE_ID) {
    auto guard = bpm_->ReadPage(page_id);
    auto *page = guard.As<TablePage>();
    last_page_id_ = page_id;
    page_id = page->GetNextPageId();
  }
}

TableHeap::TableHeap(bool create_table_heap) : bpm_(nullptr) {}

/**
 * Insert a tuple into the table. If the tuple is too large (>= page_size), return std::nullopt.
 * @param meta tuple meta
 * @param tuple tuple to insert
 * @return rid of the inserted tuple
 */
auto TableHeap::InsertTuple(const TupleMeta &meta, const Tuple &tuple, LockManager *lock_mgr, Transaction *txn,
                            table_oid_t oid) -> std::optional<RID> {
  BUSTUB_TRACE_DETAIL_SCOPE("TableHeap::InsertTuple(len={})", tuple.GetLength());
  std::unique_lock<std::mutex> guard(latch_);
  auto page_guard = bpm_->WritePage(last_page_id_);

  while (true) {
    auto page = page_guard.AsMut<TablePage>();
    if (page->GetNextTupleOffset(meta, tuple) != std::nullopt) {
      break;
    }

    // if there's no tuple in the page, and we can't insert the tuple, then this tuple is too large.
    BUSTUB_ENSURE(page->GetNumTuples() != 0, "tuple is too large, cannot insert");

    page_id_t next_page_id = bpm_->NewPage();
    page->SetNextPageId(next_page_id);

    // WAL：先记一条 NEWPAGE，恢复时才知道这个页是表堆的一部分
    if (ShouldLog(log_manager_) && txn != nullptr) {
      LogRecord record(txn->GetTransactionId(), INVALID_LSN, LogRecordType::NEWPAGE, last_page_id_, next_page_id);
      log_manager_->AppendLogRecord(&record);
    }

    auto next_page_guard = bpm_->WritePage(next_page_id);
    auto next_page = next_page_guard.AsMut<TablePage>();
    next_page->Init();
    last_page_id_ = next_page_id;

    page_guard.Drop();
    page_guard = std::move(next_page_guard);
  }

  auto last_page_id = last_page_id_;

  auto page = page_guard.AsMut<TablePage>();
  auto slot_id = *page->InsertTuple(meta, tuple);  // NOLINT

  // WAL：记录这次插入，恢复时按 RID 重放（页还没刷盘也不会丢）
  if (ShouldLog(log_manager_) && txn != nullptr) {
    LogRecord record(txn->GetTransactionId(), INVALID_LSN, LogRecordType::INSERT, RID(last_page_id, slot_id), tuple);
    log_manager_->AppendLogRecord(&record);
  }

  // only allow one insertion at a time; otherwise, it will deadlock.
  guard.unlock();

#ifndef DISABLE_LOCK_MANAGER
  if (lock_mgr != nullptr) {
    BUSTUB_ENSURE(lock_mgr->LockRow(txn, LockManager::LockMode::EXCLUSIVE, oid, RID{last_page_id, slot_id}),
                  "failed to lock when inserting new tuple");
  }
#endif

  page_guard.Drop();

  // 统计：页闩已释放，再更新 TableStatistics（内部是原子量 + HLL 自带的 mutex）。
  // 放在最后是为了不在持页闩时去拿统计锁，避免与其它路径形成反向锁序。
  if (statistics_sink_ != nullptr) {
    statistics_sink_(tuple);
  }

  BUSTUB_TRACE_DETAIL("TableHeap::InsertTuple 完成 -> RID({},{})", last_page_id, slot_id);
  return RID(last_page_id, slot_id);
}

/**
 * Update the meta of a tuple.
 * @param meta new tuple meta
 * @param rid the rid of the inserted tuple
 */
void TableHeap::UpdateTupleMeta(const TupleMeta &meta, RID rid) {
  BUSTUB_TRACE_DETAIL_SCOPE("TableHeap::UpdateTupleMeta(RID({},{}), is_deleted={})", rid.GetPageId(), rid.GetSlotNum(),
                     meta.is_deleted_);
  auto page_guard = bpm_->WritePage(rid.GetPageId());
  auto page = page_guard.AsMut<TablePage>();
  const auto old_meta = page->GetTupleMeta(rid);
  page->UpdateTupleMeta(meta, rid);

  // WAL：只有"删除标记发生变化"时才需要记录（MARKDELETE / ROLLBACKDELETE）
  if (ShouldLog(log_manager_) && old_meta.is_deleted_ != meta.is_deleted_) {
    LogRecord record(INVALID_TXN_ID, INVALID_LSN,
                     meta.is_deleted_ ? LogRecordType::MARKDELETE : LogRecordType::ROLLBACKDELETE, rid,
                     page->GetTuple(rid).second);
    log_manager_->AppendLogRecord(&record);
  }
}

/**
 * Read a tuple from the table.
 * @param rid rid of the tuple to read
 * @return the meta and tuple
 */
auto TableHeap::GetTuple(RID rid) -> std::pair<TupleMeta, Tuple> {
  BUSTUB_TRACE_DETAIL("TableHeap::GetTuple(RID({},{}))", rid.GetPageId(), rid.GetSlotNum());
  auto page_guard = bpm_->ReadPage(rid.GetPageId());
  auto page = page_guard.As<TablePage>();
  auto [meta, tuple] = page->GetTuple(rid);
  tuple.rid_ = rid;
  return std::make_pair(meta, std::move(tuple));
}

/**
 * Read a tuple meta from the table. Note: if you want to get tuple and meta together, use `GetTuple` instead
 * to ensure atomicity.
 * @param rid rid of the tuple to read
 * @return the meta
 */
auto TableHeap::GetTupleMeta(RID rid) -> TupleMeta {
  auto page_guard = bpm_->ReadPage(rid.GetPageId());
  auto page = page_guard.As<TablePage>();
  return page->GetTupleMeta(rid);
}

/** @return the iterator of this table. When this iterator is created, it will record the current last tuple in the
 * table heap, and the iterator will stop at that point, in order to avoid halloween problem. You usually will need to
 * use this function for project 3. Given that you have already implemented your project 4 update executor as a
 * pipeline breaker, you may use `MakeEagerIterator` to test whether the update executor is implemented correctly.
 * There should be no difference between this function and `MakeEagerIterator` in project 4 if everything is
 * implemented correctly. */
auto TableHeap::MakeIterator() -> TableIterator {
  std::unique_lock<std::mutex> guard(latch_);
  auto last_page_id = last_page_id_;
  guard.unlock();

  auto page_guard = bpm_->ReadPage(last_page_id);
  auto page = page_guard.As<TablePage>();
  auto num_tuples = page->GetNumTuples();
  page_guard.Drop();
  return {this, {first_page_id_, 0}, {last_page_id, num_tuples}};
}

/** @return the iterator of this table. The iterator will stop at the last tuple at the time of iterating. */
auto TableHeap::MakeEagerIterator() -> TableIterator { return {this, {first_page_id_, 0}, {INVALID_PAGE_ID, 0}}; }

/**
 * Update a tuple in place. Should NOT be used in project 3. Implement your project 3 update executor as delete and
 * insert. You will need to use this function in project 4.
 * @param meta new tuple meta
 * @param tuple  new tuple
 * @param rid the rid of the tuple to be updated
 * @param check the check to run before actually update.
 */
auto TableHeap::UpdateTupleInPlace(const TupleMeta &meta, const Tuple &tuple, RID rid,
                                   std::function<bool(const TupleMeta &meta, const Tuple &table, RID rid)> &&check)
    -> bool {
  BUSTUB_TRACE_DETAIL_SCOPE("TableHeap::UpdateTupleInPlace(RID({},{}))", rid.GetPageId(), rid.GetSlotNum());
  auto page_guard = bpm_->WritePage(rid.GetPageId());
  auto page = page_guard.AsMut<TablePage>();
  auto [old_meta, old_tup] = page->GetTuple(rid);
  if (check == nullptr || check(old_meta, old_tup, rid)) {
    page->UpdateTupleInPlaceUnsafe(meta, tuple, rid);
    // WAL：记录新元组（老元组写入 undo 侧，便于回滚）
    if (ShouldLog(log_manager_)) {
      LogRecord record(INVALID_TXN_ID, INVALID_LSN, LogRecordType::UPDATE, rid, old_tup, tuple);
      log_manager_->AppendLogRecord(&record);
    }
    return true;
  }
  return false;
}

auto TableHeap::AcquireTablePageReadLock(RID rid) -> ReadPageGuard { return bpm_->ReadPage(rid.GetPageId()); }

auto TableHeap::AcquireTablePageWriteLock(RID rid) -> WritePageGuard { return bpm_->WritePage(rid.GetPageId()); }

void TableHeap::UpdateTupleInPlaceWithLockAcquired(const TupleMeta &meta, const Tuple &tuple, RID rid,
                                                   TablePage *page) {
  BUSTUB_TRACE_DETAIL_SCOPE("TableHeap::UpdateTupleInPlaceWithLockAcquired(RID({},{}))", rid.GetPageId(), rid.GetSlotNum());
  if (ShouldLog(log_manager_)) {
    // 调用方已经持有表页写锁，这里可以安全地取出旧元组一起写进日志（供 UNDO 使用）
    const auto old_tup = page->GetTuple(rid).second;
    page->UpdateTupleInPlaceUnsafe(meta, tuple, rid);
    LogRecord record(INVALID_TXN_ID, INVALID_LSN, LogRecordType::UPDATE, rid, old_tup, tuple);
    log_manager_->AppendLogRecord(&record);
    return;
  }
  page->UpdateTupleInPlaceUnsafe(meta, tuple, rid);
}

auto TableHeap::GetTupleWithLockAcquired(RID rid, const TablePage *page) -> std::pair<TupleMeta, Tuple> {
  auto [meta, tuple] = page->GetTuple(rid);
  tuple.rid_ = rid;
  return std::make_pair(meta, std::move(tuple));
}

auto TableHeap::GetTupleMetaWithLockAcquired(RID rid, const TablePage *page) -> TupleMeta {
  return page->GetTupleMeta(rid);
}

}  // namespace bustub
