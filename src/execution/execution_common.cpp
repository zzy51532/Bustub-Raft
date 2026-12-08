//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// execution_common.cpp
//
// Identification: src/execution/execution_common.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/execution_common.h"

#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/column.h"
#include "common/macros.h"
#include "concurrency/transaction_manager.h"
#include "fmt/core.h"
#include "storage/table/table_heap.h"

namespace bustub {

namespace {

auto MakePartialSchema(const Schema *schema, const std::vector<bool> &modified_fields) -> Schema {
  BUSTUB_ENSURE(schema != nullptr, "schema must not be null");
  BUSTUB_ENSURE(modified_fields.size() == schema->GetColumnCount(), "undo log schema does not match tuple schema");

  std::vector<Column> columns;
  columns.reserve(schema->GetColumnCount());
  for (uint32_t column_idx = 0; column_idx < schema->GetColumnCount(); column_idx++) {
    if (modified_fields[column_idx]) {
      columns.emplace_back(schema->GetColumn(column_idx));
    }
  }
  return Schema{columns};
}

auto ValuesExactlyEqual(const Value &lhs, const Value &rhs) -> bool {
  if (lhs.IsNull() || rhs.IsNull()) {
    return lhs.IsNull() && rhs.IsNull();
  }
  return lhs.CompareExactlyEquals(rhs);
}

}  // namespace

TupleComparator::TupleComparator(std::vector<OrderBy> order_bys) : order_bys_(std::move(order_bys)) {}

/** TODO(P3): Implement the comparison method */
auto TupleComparator::operator()(const SortEntry &entry_a, const SortEntry &entry_b) const -> bool {
  for (size_t i = 0; i < order_bys_.size(); i++) {
    const auto [order_type, null_type, expression] = order_bys_[i];
    const auto &lhs = entry_a.first[i];
    const auto &rhs = entry_b.first[i];
    const bool lhs_null = lhs.IsNull();
    const bool rhs_null = rhs.IsNull();
    if (lhs_null || rhs_null) {
      if (lhs_null && rhs_null) {
        continue;
      }
      bool nulls_first;
      if (null_type == OrderByNullType::NULLS_FIRST) {
        nulls_first = true;
      } else if (null_type == OrderByNullType::NULLS_LAST) {
        nulls_first = false;
      } else {
        // The default NULL placement follows the sort direction: NULLS FIRST
        // for ascending order and NULLS LAST for descending order.
        nulls_first = order_type != OrderByType::DESC;
      }
      return lhs_null ? nulls_first : !nulls_first;
    }

    const bool descending = order_type == OrderByType::DESC;
    if (lhs.CompareEquals(rhs) == CmpBool::CmpTrue) {
      continue;
    }
    if (descending) {
      return lhs.CompareGreaterThan(rhs) == CmpBool::CmpTrue;
    }
    return lhs.CompareLessThan(rhs) == CmpBool::CmpTrue;
  }
  return false;
}

/**
 * Generate sort key for a tuple based on the order by expressions.
 *
 * TODO(P3): Implement this method.
 */
auto GenerateSortKey(const Tuple &tuple, const std::vector<OrderBy> &order_bys, const Schema &schema) -> SortKey {
  SortKey key;
  key.reserve(order_bys.size());
  for (const auto &[order_type, null_type, expression] : order_bys) {
    key.emplace_back(expression->Evaluate(&tuple, schema));
  }
  return key;
}

/**
 * Above are all you need for P3.
 * You can ignore the remaining part of this file until P4.
 */

/**
 * @brief Reconstruct a tuple by applying the provided undo logs from the base tuple. All logs in the undo_logs are
 * applied regardless of the timestamp
 *
 * @param schema The schema of the base tuple and the returned tuple.
 * @param base_tuple The base tuple to start the reconstruction from.
 * @param base_meta The metadata of the base tuple.
 * @param undo_logs The list of undo logs to apply during the reconstruction, the front is applied first.
 * @return An optional tuple that represents the reconstructed tuple. If the tuple is deleted as the result, returns
 * std::nullopt.
 */
auto ReconstructTuple(const Schema *schema, const Tuple &base_tuple, const TupleMeta &base_meta,
                      const std::vector<UndoLog> &undo_logs) -> std::optional<Tuple> {
  BUSTUB_ENSURE(schema != nullptr, "schema must not be null");

  std::vector<Value> values;
  values.reserve(schema->GetColumnCount());
  for (uint32_t column_idx = 0; column_idx < schema->GetColumnCount(); column_idx++) {
    values.emplace_back(base_tuple.GetValue(schema, column_idx));
  }

  bool is_deleted = base_meta.is_deleted_;
  for (const auto &undo_log : undo_logs) {
    is_deleted = undo_log.is_deleted_;
    const auto partial_schema = MakePartialSchema(schema, undo_log.modified_fields_);
    uint32_t partial_column_idx = 0;
    for (uint32_t column_idx = 0; column_idx < schema->GetColumnCount(); column_idx++) {
      if (!undo_log.modified_fields_[column_idx]) {
        continue;
      }
      values[column_idx] = undo_log.tuple_.GetValue(&partial_schema, partial_column_idx++);
    }
  }

  if (is_deleted) {
    return std::nullopt;
  }

  Tuple reconstructed{std::move(values), schema};
  reconstructed.SetRid(base_tuple.GetRid());
  return reconstructed;
}

/**
 * @brief Collects the undo logs sufficient to reconstruct the tuple w.r.t. the txn.
 *
 * @param rid The RID of the tuple.
 * @param base_meta The metadata of the base tuple.
 * @param base_tuple The base tuple.
 * @param undo_link The undo link to the latest undo log.
 * @param txn The transaction.
 * @param txn_mgr The transaction manager.
 * @return An optional vector of undo logs to pass to ReconstructTuple(). std::nullopt if the tuple did not exist at the
 * time.
 */
auto CollectUndoLogs(RID rid, const TupleMeta &base_meta, const Tuple &base_tuple, std::optional<UndoLink> undo_link,
                     Transaction *txn, TransactionManager *txn_mgr) -> std::optional<std::vector<UndoLog>> {
  BUSTUB_ENSURE(txn != nullptr && txn_mgr != nullptr, "transaction context must not be null");

  // A transaction always sees its own uncommitted writes. The caller handles
  // the deleted flag separately, so no undo log is needed for this case.
  if (base_meta.ts_ == txn->GetTransactionTempTs()) {
    return std::vector<UndoLog>{};
  }

  const auto read_ts = txn->GetReadTs();
  if (base_meta.ts_ <= read_ts) {
    if (base_meta.is_deleted_) {
      return std::nullopt;
    }
    return std::vector<UndoLog>{};
  }

  std::vector<UndoLog> undo_logs;
  auto current_link = undo_link;
  while (current_link.has_value() && current_link->IsValid()) {
    auto undo_log = txn_mgr->GetUndoLogOptional(*current_link);
    if (!undo_log.has_value()) {
      return std::nullopt;
    }

    undo_logs.emplace_back(*undo_log);
    if (undo_log->ts_ <= read_ts) {
      return undo_logs;
    }
    current_link = undo_log->prev_version_;
  }

  // No version in the chain is visible to the transaction. This includes an
  // insert by another uncommitted transaction with no previous version.
  return std::nullopt;
}

/**
 * @brief Generates a new undo log as the transaction tries to modify this tuple at the first time.
 *
 * @param schema The schema of the table.
 * @param base_tuple The base tuple before the update, the one retrieved from the table heap. nullptr if the tuple is
 * deleted.
 * @param target_tuple The target tuple after the update. nullptr if this is a deletion.
 * @param ts The timestamp of the base tuple.
 * @param prev_version The undo link to the latest undo log of this tuple.
 * @return The generated undo log.
 */
auto GenerateNewUndoLog(const Schema *schema, const Tuple *base_tuple, const Tuple *target_tuple, timestamp_t ts,
                        UndoLink prev_version) -> UndoLog {
  BUSTUB_ENSURE(schema != nullptr, "schema must not be null");

  std::vector<bool> modified_fields(schema->GetColumnCount(), false);
  std::vector<Value> values;
  values.reserve(schema->GetColumnCount());
  if (base_tuple == nullptr) {
    // The current table value is a deletion marker. There is no tuple data
    // to preserve; the undo log only needs to restore the deleted state.
    return UndoLog{true, std::move(modified_fields), Tuple::Empty(), ts, prev_version};
  }

  for (uint32_t column_idx = 0; column_idx < schema->GetColumnCount(); column_idx++) {
    const auto base_value = base_tuple->GetValue(schema, column_idx);
    const bool modified = target_tuple == nullptr ||
                          !ValuesExactlyEqual(base_value, target_tuple->GetValue(schema, column_idx));
    modified_fields[column_idx] = modified;
    if (modified) {
      values.emplace_back(base_value);
    }
  }

  const auto partial_schema = MakePartialSchema(schema, modified_fields);
  return UndoLog{false, std::move(modified_fields),
                 Tuple{std::move(values), &partial_schema}, ts, prev_version};
}

/**
 * @brief Generate the updated undo log to replace the old one, whereas the tuple is already modified by this txn once.
 *
 * @param schema The schema of the table.
 * @param base_tuple The base tuple before the update, the one retrieved from the table heap. nullptr if the tuple is
 * deleted.
 * @param target_tuple The target tuple after the update. nullptr if this is a deletion.
 * @param log The original undo log.
 * @return The updated undo log.
 */
auto GenerateUpdatedUndoLog(const Schema *schema, const Tuple *base_tuple, const Tuple *target_tuple,
                            const UndoLog &log) -> UndoLog {
  BUSTUB_ENSURE(schema != nullptr, "schema must not be null");

  auto modified_fields = log.modified_fields_;
  BUSTUB_ENSURE(modified_fields.size() == schema->GetColumnCount(), "undo log schema does not match tuple schema");
  const auto old_partial_schema = MakePartialSchema(schema, modified_fields);

  std::vector<Value> original_values(schema->GetColumnCount());
  uint32_t old_partial_column_idx = 0;
  for (uint32_t column_idx = 0; column_idx < schema->GetColumnCount(); column_idx++) {
    if (modified_fields[column_idx]) {
      original_values[column_idx] = log.tuple_.GetValue(&old_partial_schema, old_partial_column_idx++);
    }
  }

  if (base_tuple != nullptr) {
    for (uint32_t column_idx = 0; column_idx < schema->GetColumnCount(); column_idx++) {
      const auto base_value = base_tuple->GetValue(schema, column_idx);
      const bool changed = target_tuple == nullptr ||
                           !ValuesExactlyEqual(base_value, target_tuple->GetValue(schema, column_idx));
      if (!modified_fields[column_idx] && changed) {
        modified_fields[column_idx] = true;
        original_values[column_idx] = base_value;
      }
    }
  }

  std::vector<Value> values;
  values.reserve(schema->GetColumnCount());
  for (uint32_t column_idx = 0; column_idx < schema->GetColumnCount(); column_idx++) {
    if (modified_fields[column_idx]) {
      values.emplace_back(original_values[column_idx]);
    }
  }
  const auto partial_schema = MakePartialSchema(schema, modified_fields);
  return UndoLog{log.is_deleted_, std::move(modified_fields), Tuple{std::move(values), &partial_schema}, log.ts_,log.prev_version_};
}

void TxnMgrDbg(const std::string &info, TransactionManager *txn_mgr, const TableInfo *table_info,
               TableHeap *table_heap) {
  // always use stderr for printing logs...
  fmt::println(stderr, "debug_hook: {}", info);

  if (txn_mgr == nullptr || table_info == nullptr || table_heap == nullptr) {
    return;
  }
  const auto &schema = table_info->schema_;

  auto iter = table_heap->MakeEagerIterator();
  while (!iter.IsEnd()) {
    const auto rid = iter.GetRID();
    auto [meta, tuple] = iter.GetTuple();

    // ---- 基版本 ----
    // ts >= TXN_START_ID 表示未提交事务的临时时间戳，按人类可读 ID 打印 txnX
    const auto ts_str = meta.ts_ >= TXN_START_ID ? fmt::format("ts=txn{}", meta.ts_ ^ TXN_START_ID)
                                                 : fmt::format("ts={}", meta.ts_);
    if (meta.is_deleted_) {
      fmt::println(stderr, "RID={}/{} {} <del marker> tuple={}", rid.GetPageId(), rid.GetSlotNum(), ts_str,
                   tuple.ToString(&schema));
    } else {
      fmt::println(stderr, "RID={}/{} {} tuple={}", rid.GetPageId(), rid.GetSlotNum(), ts_str,
                   tuple.ToString(&schema));
    }

    // ---- undo 链上的历史版本 ----
    auto link = txn_mgr->GetUndoLink(rid);
    while (link.has_value() && link->IsValid()) {
      const auto undo_log = txn_mgr->GetUndoLogOptional(*link);
      if (!undo_log.has_value()) {
        break;  // 悬空链接（指向低于历史 GC 水印的位置），停止回溯
      }
      const auto txn_id = link->prev_txn_;
      const auto txn_str = fmt::format("txn{}@{}", txn_id ^ TXN_START_ID, link->prev_log_idx_);
      if (undo_log->is_deleted_) {
        fmt::println(stderr, "  {} <del> ts={}", txn_str, undo_log->ts_);
      } else {
        // 构造仅含被修改列的局部 schema，打印形如 (2, _, _) 的部分元组
        std::vector<Column> columns;
        for (uint32_t i = 0; i < schema.GetColumnCount(); i++) {
          if (undo_log->modified_fields_[i]) {
            columns.push_back(schema.GetColumn(i));
          }
        }
        const Schema partial_schema{columns};
        std::string values = "(";
        uint32_t col_idx = 0;
        for (uint32_t i = 0; i < schema.GetColumnCount(); i++) {
          if (i > 0) {
            values += ", ";
          }
          if (undo_log->modified_fields_[i]) {
            values += undo_log->tuple_.GetValue(&partial_schema, col_idx).ToString();
            col_idx++;
          } else {
            values += "_";
          }
        }
        values += ")";
        fmt::println(stderr, "  {} {} ts={}", txn_str, values, undo_log->ts_);
      }
      link = undo_log->prev_version_;
    }
    ++iter;
  }
}

}  // namespace bustub
