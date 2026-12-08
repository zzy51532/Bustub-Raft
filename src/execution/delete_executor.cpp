//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// delete_executor.cpp
//
// Identification: src/execution/delete_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <memory>
#include <utility>
#include "common/macros.h"

#include "common/exception.h"
#include "concurrency/transaction_manager.h"
#include "execution/execution_common.h"
#include "execution/executors/delete_executor.h"
#include "type/value_factory.h"

namespace bustub {

/**
 * Construct a new DeleteExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The delete plan to be executed
 * @param child_executor The child executor that feeds the delete
 */
DeleteExecutor::DeleteExecutor(ExecutorContext *exec_ctx, const DeletePlanNode *plan,
                               std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), child_executor_(std::move(child_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "DeleteExecutor requires plan and child");
  table_info_ = exec_ctx_->GetCatalog()->GetTable(plan_->GetTableOid());
  BUSTUB_ENSURE(table_info_ != nullptr, "delete table does not exist");
}

/** Initialize the delete */
void DeleteExecutor::Init() {
  deleted_count_ = 0;
  emitted_ = false;
  child_executor_->Init();
}

/**
 * Yield the number of rows deleted from the table.
 * @param[out] tuple_batch The tuple batch with one integer indicating the number of rows deleted from the table
 * @param[out] rid_batch The next tuple RID batch produced by the delete (ignore, not used)
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 *
 * NOTE: DeleteExecutor::Next() does not use the `rid_batch` out-parameter.
 * NOTE: DeleteExecutor::Next() returns true with the number of deleted rows produced only once.
 */
auto DeleteExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                          size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  if (emitted_ || batch_size == 0) {
    return false;
  }

  std::vector<Tuple> child_tuples;
  std::vector<RID> child_rids;
  auto *txn = exec_ctx_->GetTransaction();
  BUSTUB_ENSURE(txn != nullptr, "delete requires a transaction");
  auto *txn_mgr = exec_ctx_->GetTransactionManager();
  auto taint = [](Transaction *transaction, const std::string &message) -> void {
    transaction->SetTainted();
    throw ExecutionException(message);
  };

  while (child_executor_->Next(&child_tuples, &child_rids, BUSTUB_BATCH_SIZE)) {
    const auto count = std::min(child_tuples.size(), child_rids.size());
    for (size_t i = 0; i < count; i++) {
      const auto rid = child_rids[i];
      auto [meta, tuple, old_link] = GetTupleAndUndoLink(txn_mgr, table_info_->table_.get(), rid);
      if (meta.ts_ != txn->GetTransactionTempTs() && meta.ts_ > txn->GetReadTs()) {
        taint(txn, "write-write conflict during delete");
      }
      if (meta.is_deleted_) {
        continue;
      }

      std::optional<UndoLink> new_link = old_link;
      if (meta.ts_ == txn->GetTransactionTempTs()) {
        if (old_link.has_value() && old_link->prev_txn_ == txn->GetTransactionId()) {
          auto log = txn->GetUndoLog(old_link->prev_log_idx_);
          txn->ModifyUndoLog(old_link->prev_log_idx_,
                             GenerateUpdatedUndoLog(&table_info_->schema_, &tuple, nullptr, log));
        }
      } else {
        auto log = GenerateNewUndoLog(&table_info_->schema_, &tuple, nullptr, meta.ts_, old_link.value_or(UndoLink{}));
        new_link = txn->AppendUndoLog(std::move(log));
      }

      const auto updated = UpdateTupleAndUndoLink(
          txn_mgr, rid, new_link, table_info_->table_.get(), txn, TupleMeta{txn->GetTransactionTempTs(), true}, tuple,
          [expected_ts = meta.ts_](const TupleMeta &current_meta, const Tuple &, RID, std::optional<UndoLink>) {
            return current_meta.ts_ == expected_ts && !current_meta.is_deleted_;
          });
      if (!updated) {
        taint(txn, "concurrent delete conflict");
      }
      txn->AppendWriteSet(plan_->GetTableOid(), rid);
      deleted_count_++;
    }
  }

  tuple_batch->emplace_back(std::vector<Value>{ValueFactory::GetIntegerValue(static_cast<int32_t>(deleted_count_))},
                            &GetOutputSchema());
  emitted_ = true;
  return true;
}

}  // namespace bustub
