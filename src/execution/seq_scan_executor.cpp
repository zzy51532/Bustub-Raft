//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// seq_scan_executor.cpp
//
// Identification: src/execution/seq_scan_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/seq_scan_executor.h"
#include "common/macros.h"
#include "concurrency/transaction_manager.h"
#include "execution/execution_common.h"

namespace bustub {

/**
 * Construct a new SeqScanExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The sequential scan plan to be executed
 */
SeqScanExecutor::SeqScanExecutor(ExecutorContext *exec_ctx, const SeqScanPlanNode *plan) : AbstractExecutor(exec_ctx) {
  BUSTUB_ENSURE(plan != nullptr, "SeqScanExecutor requires a plan");
  plan_ = plan;
  table_info_ = exec_ctx->GetCatalog()->GetTable(plan_->GetTableOid());
  BUSTUB_ENSURE(table_info_ != nullptr, "sequential scan table does not exist");
}

/** Initialize the sequential scan */
void SeqScanExecutor::Init() { iter_.emplace(table_info_->table_->MakeEagerIterator()); }

/**
 * Yield the next tuple batch from the seq scan.
 * @param[out] tuple_batch The next tuple batch produced by the scan
 * @param[out] rid_batch The next tuple RID batch produced by the scan
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
auto SeqScanExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                           size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  if (batch_size == 0 || !iter_.has_value()) {
    return false;
  }

  while (tuple_batch->size() < batch_size && !iter_->IsEnd()) {
    auto [meta, tuple] = iter_->GetTuple();
    const auto rid = iter_->GetRID();
    ++(*iter_);

    auto *txn = exec_ctx_->GetTransaction();
    auto visible_tuple = std::optional<Tuple>{};
    if (txn == nullptr) {
      if (!meta.is_deleted_) {
        visible_tuple = std::move(tuple);
      }
    } else if (meta.ts_ == txn->GetTransactionTempTs()) {
      // A transaction sees its own writes, including an update that has not
      // received a commit timestamp yet.
      if (!meta.is_deleted_) {
        visible_tuple = std::move(tuple);
      }
    } else {
      auto undo_logs = CollectUndoLogs(rid, meta, tuple, exec_ctx_->GetTransactionManager()->GetUndoLink(rid), txn,
                                       exec_ctx_->GetTransactionManager());
      if (undo_logs.has_value()) {
        visible_tuple = ReconstructTuple(&table_info_->schema_, tuple, meta, *undo_logs);
      }
    }

    if (!visible_tuple.has_value()) {
      continue;
    }
    if (plan_->filter_predicate_ != nullptr) {
      const auto value = plan_->filter_predicate_->Evaluate(&*visible_tuple, plan_->OutputSchema());
      if (value.IsNull() || !value.GetAs<bool>()) {
        continue;
      }
    }
    if (txn != nullptr && plan_->filter_predicate_ != nullptr) {
      txn->AppendScanPredicate(plan_->GetTableOid(), plan_->filter_predicate_);
    }
    tuple_batch->push_back(std::move(*visible_tuple));
    rid_batch->push_back(rid);
  }
  return !tuple_batch->empty();
}

}  // namespace bustub
