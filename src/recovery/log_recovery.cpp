//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_recovery.cpp
//
// Identification: src/recovery/log_recovery.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "recovery/log_recovery.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/config.h"
#include "storage/page/table_page.h"
#include "storage/table/tuple.h"

namespace bustub {

namespace {

/**
 * @brief 判断一个表页是不是"从未初始化过"（崩溃前还没被刷盘）。
 *
 * 崩溃后重新打开数据库时，磁盘上可能出现全 0 的页。已初始化的 `TablePage`
 * 头部第一个字段是 `next_page_id_`，`Init()` 会把它写成 `INVALID_PAGE_ID`(-1)，
 * 因此"头部若干字节全 0"可以可靠地区分未初始化页。
 */
auto PageLooksUninitialized(const char *data) -> bool {
  for (size_t i = 0; i < TABLE_PAGE_HEADER_SIZE; i++) {
    if (data[i] != 0) {
      return false;
    }
  }
  return true;
}

}  // namespace

/**
 * @brief 读取 offset 处的一条完整日志记录。
 *
 * 先读 24 字节定长头部拿到 size_，再按 size_ 读取整条记录 —— 这样既不依赖缓冲区
 * 对齐，也能正确处理跨读取边界的记录，并且天然支持"读到文件末尾就停"。
 */
auto LogRecovery::ReadLogRecord(int offset, LogRecord *log_record) -> bool {
  char header[LogRecord::HEADER_SIZE];
  if (!disk_manager_->ReadLog(header, LogRecord::HEADER_SIZE, offset)) {
    return false;  // 已经到日志文件末尾
  }
  int32_t size = 0;
  memcpy(&size, header, sizeof(size));
  if (size < LogRecord::HEADER_SIZE) {
    return false;  // 尾部补 0 / 记录不完整
  }
  if (!disk_manager_->ReadLog(log_buffer_, size, offset)) {
    return false;
  }
  return DeserializeLogRecord(log_buffer_, log_record);
}

/**
 * @brief 把缓冲区里的一条日志记录反序列化成 LogRecord。
 *
 * 布局与 LogManager::AppendLogRecord 的写入侧严格对应：
 *   头部（24 字节）：size_ | lsn_ | txn_id_ | prev_lsn_ | log_record_type_
 *   INSERT / *DELETE ：rid | tuple（size + data）
 *   UPDATE           ：rid | old_tuple | new_tuple
 *   NEWPAGE          ：prev_page_id | page_id
 *   BEGIN/COMMIT/ABORT：无负载
 */
auto LogRecovery::DeserializeLogRecord(const char *data, LogRecord *log_record) -> bool {
  memcpy(log_record, data, LogRecord::HEADER_SIZE);
  if (log_record->size_ < LogRecord::HEADER_SIZE) {
    log_record->size_ = 0;
    return false;
  }

  int pos = LogRecord::HEADER_SIZE;
  switch (log_record->log_record_type_) {
    case LogRecordType::INSERT: {
      memcpy(&log_record->insert_rid_, data + pos, sizeof(RID));
      pos += sizeof(RID);
      log_record->insert_tuple_.DeserializeFrom(data + pos);
      break;
    }
    case LogRecordType::MARKDELETE:
    case LogRecordType::APPLYDELETE:
    case LogRecordType::ROLLBACKDELETE: {
      memcpy(&log_record->delete_rid_, data + pos, sizeof(RID));
      pos += sizeof(RID);
      log_record->delete_tuple_.DeserializeFrom(data + pos);
      break;
    }
    case LogRecordType::UPDATE: {
      memcpy(&log_record->update_rid_, data + pos, sizeof(RID));
      pos += sizeof(RID);
      log_record->old_tuple_.DeserializeFrom(data + pos);
      pos += static_cast<int>(sizeof(int32_t)) + static_cast<int>(log_record->old_tuple_.GetLength());
      log_record->new_tuple_.DeserializeFrom(data + pos);
      break;
    }
    case LogRecordType::NEWPAGE: {
      memcpy(&log_record->prev_page_id_, data + pos, sizeof(page_id_t));
      pos += sizeof(page_id_t);
      memcpy(&log_record->page_id_, data + pos, sizeof(page_id_t));
      break;
    }
    case LogRecordType::BEGIN:
    case LogRecordType::COMMIT:
    case LogRecordType::ABORT:
    case LogRecordType::INVALID:
      break;  // 无负载
  }
  return true;
}

/**
 * @brief ARIES 风格的 REDO：从日志开头顺序重放**所有**操作（repeating history）。
 *
 * 做两件事：
 *   1. 把每一条变更重新应用回表堆（崩溃时脏页可能还没落盘）；
 *   2. 建立 lsn → 日志文件偏移 的映射，并维护"崩溃时仍然活跃的事务"集合，
 *      供 Undo 阶段沿 prev_lsn 链回溯。
 *
 * 恢复出来的元组统一使用 `TupleMeta{0, ...}`：时间戳 0 比任何真实 commit_ts 都小，
 * 因此对之后启动的所有事务都是可见的。
 */
void LogRecovery::Redo() {
  active_txn_.clear();
  lsn_mapping_.clear();
  offset_ = 0;

  while (true) {
    LogRecord log_record;
    if (!ReadLogRecord(offset_, &log_record)) {
      break;
    }
    lsn_mapping_[log_record.GetLSN()] = offset_;
    ApplyRedo(&log_record);
    offset_ += log_record.GetSize();
  }

  offset_ = 0;
}

/** 重放一条记录。 */
void LogRecovery::ApplyRedo(LogRecord *log_record) {
  const lsn_t lsn = log_record->GetLSN();
  const txn_id_t txn_id = log_record->GetTxnId();

  switch (log_record->GetLogRecordType()) {
    case LogRecordType::BEGIN: {
      active_txn_[txn_id] = lsn;
      return;
    }
    case LogRecordType::COMMIT:
    case LogRecordType::ABORT: {
      active_txn_.erase(txn_id);
      return;
    }
    default:
      break;
  }

  // 除事务控制记录以外，其余记录都表示该事务仍然活跃
  active_txn_[txn_id] = lsn;

  switch (log_record->GetLogRecordType()) {                              
    case LogRecordType::INSERT: {
      const RID rid = log_record->GetInsertRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (PageLooksUninitialized(guard.GetData())) {
        page->Init();
      }
      // 重放插入：按日志顺序追加，槽位会自然地与崩溃前保持一致
      if (!page->InsertTuple(TupleMeta{0, false}, log_record->GetInsertTuple()).has_value()) {
        LOG_DEBUG("redo: failed to re-insert tuple into page %d", rid.GetPageId());
      }
      guard.Drop();
      break;
    }
    case LogRecordType::MARKDELETE:
    case LogRecordType::APPLYDELETE: {
      const RID rid = log_record->GetDeleteRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (rid.GetSlotNum() < page->GetNumTuples()) {
        page->UpdateTupleMeta(TupleMeta{page->GetTupleMeta(rid).ts_, true}, rid);
      }
      guard.Drop();
      break;
    }
    case LogRecordType::ROLLBACKDELETE: {
      const RID rid = log_record->GetDeleteRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (rid.GetSlotNum() < page->GetNumTuples()) {
        page->UpdateTupleMeta(TupleMeta{page->GetTupleMeta(rid).ts_, false}, rid);
      }
      guard.Drop();
      break;
    }
    case LogRecordType::UPDATE: {
      const RID rid = log_record->GetUpdateRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (rid.GetSlotNum() < page->GetNumTuples()) {
        const auto &new_tuple = log_record->GetUpdateTuple();
        if (page->GetTuple(rid).second.GetLength() == new_tuple.GetLength()) {
          page->UpdateTupleInPlaceUnsafe(TupleMeta{0, false}, new_tuple, rid);
        } else {
          // 长度变了无法原地覆盖：把当前版本标记删除，再追加新版本
          page->UpdateTupleMeta(TupleMeta{0, true}, rid);
          page->InsertTuple(TupleMeta{0, false}, new_tuple);
        }
      }
      guard.Drop();
      break;
    }
    case LogRecordType::NEWPAGE: {
      // 新建页：初始化它，并把前一页的 next 指针接上
      const page_id_t new_page_id = log_record->page_id_;
      const page_id_t prev_page_id = log_record->prev_page_id_;
      {
        auto guard = buffer_pool_manager_->WritePage(new_page_id);
        auto *page = guard.AsMut<TablePage>();
        if (PageLooksUninitialized(guard.GetData())) {
          page->Init();
        }
      }
      if (prev_page_id != INVALID_PAGE_ID) {
        auto guard = buffer_pool_manager_->WritePage(prev_page_id);
        auto *page = guard.AsMut<TablePage>();
        if (PageLooksUninitialized(guard.GetData())) {
          page->Init();
        }
        page->SetNextPageId(new_page_id);
      }
      break;
    }
    default:
      break;
  }
}

/**
 * @brief ARIES 风格的 UNDO：回滚崩溃时仍然活跃（未提交）的事务。
 *
 * 本实现按 **LSN 从大到小** 扫描整份日志（而不是依赖每条记录的 prev_lsn 链），
 * 这样即使写侧没有维护 prev_lsn（`Transaction` 里没有该字段）也能正确回滚：
 * 同一个事务的记录天然是"新的先被撤销"，符合 undo 的顺序要求。
 *
 * 对属于活跃事务的记录：
 *   - INSERT   → 标记为已删除（保留物理槽位，保证 RID 与索引项稳定）
 *   - *DELETE  → 取消删除标记
 *   - UPDATE   → 用 old_tuple 覆盖回去
 */
void LogRecovery::Undo() {
  std::vector<lsn_t> lsns;
  lsns.reserve(lsn_mapping_.size());
  for (const auto &[lsn, offset] : lsn_mapping_) {
    lsns.push_back(lsn);
  }
  std::sort(lsns.begin(), lsns.end(), std::greater<lsn_t>());

  for (const auto lsn : lsns) {
    LogRecord log_record;
    if (!ReadLogRecord(lsn_mapping_[lsn], &log_record)) {
      continue;
    }
    if (active_txn_.find(log_record.GetTxnId()) == active_txn_.end()) {
      continue;  // 这个事务已经提交/中止，不需要回滚
    }
    ApplyUndo(&log_record);
  }
}

/** 回滚一条记录。 */
void LogRecovery::ApplyUndo(LogRecord *log_record) {
  switch (log_record->GetLogRecordType()) {
    case LogRecordType::INSERT: {
      const RID rid = log_record->GetInsertRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (rid.GetSlotNum() < page->GetNumTuples()) {
        page->UpdateTupleMeta(TupleMeta{page->GetTupleMeta(rid).ts_, true}, rid);
      }
      guard.Drop();
      break;
    }
    case LogRecordType::MARKDELETE:
    case LogRecordType::APPLYDELETE: {
      const RID rid = log_record->GetDeleteRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (rid.GetSlotNum() < page->GetNumTuples()) {
        page->UpdateTupleMeta(TupleMeta{page->GetTupleMeta(rid).ts_, false}, rid);
      }
      guard.Drop();
      break;
    }
    case LogRecordType::ROLLBACKDELETE: {
      const RID rid = log_record->GetDeleteRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (rid.GetSlotNum() < page->GetNumTuples()) {
        page->UpdateTupleMeta(TupleMeta{page->GetTupleMeta(rid).ts_, true}, rid);
      }
      guard.Drop();
      break;
    }
    case LogRecordType::UPDATE: {
      const RID rid = log_record->GetUpdateRID();
      auto guard = buffer_pool_manager_->WritePage(rid.GetPageId());
      auto *page = guard.AsMut<TablePage>();
      if (rid.GetSlotNum() < page->GetNumTuples()) {
        const auto &old_tuple = log_record->GetOriginalTuple();
        if (page->GetTuple(rid).second.GetLength() == old_tuple.GetLength()) {
          page->UpdateTupleInPlaceUnsafe(TupleMeta{page->GetTupleMeta(rid).ts_, false}, old_tuple, rid);
        } else {
          page->UpdateTupleMeta(TupleMeta{0, true}, rid);
          page->InsertTuple(TupleMeta{page->GetTupleMeta(rid).ts_, false}, old_tuple);
        }
      }
      guard.Drop();
      break;
    }
    default:
      break;
  }
}

}  // namespace bustub
