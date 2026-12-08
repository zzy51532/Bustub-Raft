//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// update_executor.cpp
//
// Identification: src/execution/update_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include "common/macros.h"

#include "common/exception.h"
#include "concurrency/transaction_manager.h"
#include "execution/execution_common.h"
#include "execution/executors/update_executor.h"
#include "type/value_factory.h"

namespace bustub {

/**
 * Construct a new UpdateExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The update plan to be executed
 * @param child_executor The child executor that feeds the update
 */
UpdateExecutor::UpdateExecutor(ExecutorContext *exec_ctx, const UpdatePlanNode *plan,
                               std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), child_executor_(std::move(child_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "UpdateExecutor requires plan and child");
  table_info_ = exec_ctx_->GetCatalog()->GetTable(plan_->GetTableOid()).get();
  BUSTUB_ENSURE(table_info_ != nullptr, "update table does not exist");
}

/** Initialize the update */
void UpdateExecutor::Init() {
  updated_count_ = 0;
  emitted_ = false;
  child_executor_->Init();
}

/**
 * Yield the number of rows updated in the table.
 * @param[out] tuple_batch The tuple batch with one integer indicating the number of rows updated in the table
 * @param[out] rid_batch The next tuple RID batch produced by the update (ignore, not used)
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 *
 * NOTE: UpdateExecutor::Next() does not use the `rid_batch` out-parameter.
 * NOTE: UpdateExecutor::Next() returns true with the number of updated rows produced only once.
 */
auto UpdateExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                          size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  if (emitted_ || batch_size == 0) {
    return false;
  }

  auto *txn = exec_ctx_->GetTransaction();
  BUSTUB_ENSURE(txn != nullptr, "update requires a transaction");
  auto *txn_mgr = exec_ctx_->GetTransactionManager();
  auto taint = [](Transaction *transaction, const std::string &message) -> void {
    transaction->SetTainted();
    throw ExecutionException(message);
  };

  struct UpdateRow {
    RID rid;
    Tuple base_tuple;
    TupleMeta base_meta;
    std::optional<UndoLink> old_link;
    Tuple target_tuple;
  };
  std::vector<UpdateRow> rows;

  std::vector<Tuple> child_tuples;
  std::vector<RID> child_rids;
  while (child_executor_->Next(&child_tuples, &child_rids, BUSTUB_BATCH_SIZE)) {
    const auto count = std::min(child_tuples.size(), child_rids.size());
    for (size_t i = 0; i < count; i++) {
      std::vector<Value> values;
      values.reserve(plan_->target_expressions_.size());
      for (const auto &expr : plan_->target_expressions_) {
        values.emplace_back(expr->Evaluate(&child_tuples[i], child_executor_->GetOutputSchema()));
      }
      Tuple target_tuple{std::move(values), &table_info_->schema_};
      target_tuple.SetRid(child_rids[i]);

      auto [base_meta, base_tuple, old_link] = GetTupleAndUndoLink(txn_mgr, table_info_->table_.get(), child_rids[i]);
      if (base_meta.ts_ != txn->GetTransactionTempTs() && base_meta.ts_ > txn->GetReadTs()) {
        taint(txn, "write-write conflict during update");
      }
      if (base_meta.ts_ == txn->GetTransactionTempTs() && base_meta.is_deleted_) {
        taint(txn, "updating a tuple deleted by the same transaction");
      }
      if (base_meta.ts_ != txn->GetTransactionTempTs() && base_meta.is_deleted_) {
        continue;
      }
      rows.push_back(UpdateRow{child_rids[i], std::move(base_tuple), base_meta, old_link, std::move(target_tuple)});
    }
  }

  const auto &indexes = exec_ctx_->GetCatalog()->GetTableIndexes(table_info_->name_);
  auto same_key = [&](const Tuple &lhs, const Tuple &rhs, const IndexInfo &index_info) {
    for (const auto column_idx : index_info.index_->GetKeyAttrs()) {
      const auto lhs_value = lhs.GetValue(&table_info_->schema_, column_idx);
      const auto rhs_value = rhs.GetValue(&table_info_->schema_, column_idx);
      if (lhs_value.IsNull() || rhs_value.IsNull()) {
        if (!(lhs_value.IsNull() && rhs_value.IsNull())) {
          return false;
        }
      } else if (!lhs_value.CompareExactlyEquals(rhs_value)) {
        return false;
      }
    }
    return true;
  };

  // Tombstone all old keys first. This permits a batch update to move a
  // unique key through another row's old key (e.g. 1,2,3 -> 2,3,4).
  for (const auto &row : rows) {
    for (const auto &index_info : indexes) {
      if (!same_key(row.base_tuple, row.target_tuple, *index_info)) {
        auto old_key = row.base_tuple.KeyFromTuple(table_info_->schema_, index_info->key_schema_,
                                                   index_info->index_->GetKeyAttrs());
        index_info->index_->DeleteEntry(old_key, row.rid, txn);
      }
    }
  }

  for (auto &row : rows) {
    std::optional<UndoLink> new_link = row.old_link;
    if (row.base_meta.ts_ == txn->GetTransactionTempTs()) {
      if (row.old_link.has_value() && row.old_link->prev_txn_ == txn->GetTransactionId()) {
        auto log = txn->GetUndoLog(row.old_link->prev_log_idx_);
        txn->ModifyUndoLog(row.old_link->prev_log_idx_,
                           GenerateUpdatedUndoLog(&table_info_->schema_, &row.base_tuple, &row.target_tuple, log));
      }
    } else {
      auto log = GenerateNewUndoLog(&table_info_->schema_, &row.base_tuple, &row.target_tuple, row.base_meta.ts_,
                                    row.old_link.value_or(UndoLink{}));
      new_link = txn->AppendUndoLog(std::move(log));
    }

    const auto updated = UpdateTupleAndUndoLink(
        txn_mgr, row.rid, new_link, table_info_->table_.get(), txn,
        TupleMeta{txn->GetTransactionTempTs(), false}, row.target_tuple,
        [expected_ts = row.base_meta.ts_](const TupleMeta &meta, const Tuple &, RID, std::optional<UndoLink>) {
          return meta.ts_ == expected_ts;
        });
    if (!updated) {
      taint(txn, "concurrent update conflict");
    }
    txn->AppendWriteSet(plan_->GetTableOid(), row.rid);

    for (const auto &index_info : indexes) {
      if (!same_key(row.base_tuple, row.target_tuple, *index_info)) {
        auto new_key = row.target_tuple.KeyFromTuple(table_info_->schema_, index_info->key_schema_,
                                                     index_info->index_->GetKeyAttrs());
        if (!index_info->index_->InsertEntry(new_key, row.rid, txn) && index_info->is_primary_key_) {
          taint(txn, "primary key conflict during update");
        }
      }
    }
    updated_count_++;
  }

  tuple_batch->emplace_back(std::vector<Value>{ValueFactory::GetIntegerValue(static_cast<int32_t>(updated_count_))},
                            &GetOutputSchema());
  emitted_ = true;
  return true;
}

}  // namespace bustub
