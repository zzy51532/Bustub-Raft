//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// insert_executor.cpp
//
// Identification: src/execution/insert_executor.cpp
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
#include "execution/executors/insert_executor.h"
#include "type/value_factory.h"

namespace bustub {

/**
 * Construct a new InsertExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The insert plan to be executed
 * @param child_executor The child executor from which inserted tuples are pulled
 */
InsertExecutor::InsertExecutor(ExecutorContext *exec_ctx, const InsertPlanNode *plan,
                               std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), child_executor_(std::move(child_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "InsertExecutor requires plan and child");
  table_info_ = exec_ctx_->GetCatalog()->GetTable(plan_->GetTableOid());
  BUSTUB_ENSURE(table_info_ != nullptr, "insert table does not exist");
}

/** Initialize the insert */
void InsertExecutor::Init() {
  inserted_count_ = 0;
  emitted_ = false;
  child_executor_->Init();
}

/**
 * Yield the number of rows inserted into the table.
 * @param[out] tuple_batch The tuple batch with one integer indicating the number of rows inserted into the table
 * @param[out] rid_batch The next tuple RID batch produced by the insert (ignore, not used)
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 *
 * NOTE: InsertExecutor::Next() does not use the `rid_batch` out-parameter.
 * NOTE: InsertExecutor::Next() returns true with the number of inserted rows produced only once.
 */
auto InsertExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                          size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  if (emitted_ || batch_size == 0) {
    return false;
  }

  std::vector<Tuple> child_tuples;
  std::vector<RID> child_rids;
  auto *txn = exec_ctx_->GetTransaction();
  BUSTUB_ENSURE(txn != nullptr, "insert requires a transaction");
  auto *txn_mgr = exec_ctx_->GetTransactionManager();

  auto taint = [](Transaction *transaction, const std::string &message) -> void {
    transaction->SetTainted();
    throw ExecutionException(message);
  };

  while (child_executor_->Next(&child_tuples, &child_rids, BUSTUB_BATCH_SIZE)) {
    for (auto &tuple : child_tuples) {
      std::optional<RID> reusable_rid;
      const auto &indexes = exec_ctx_->GetCatalog()->GetTableIndexes(table_info_->name_);
      const bool has_primary_index = std::any_of(indexes.begin(), indexes.end(), [](const auto &index_info) { return index_info->is_primary_key_; });

      const auto find_reusable_rid = [&](const std::shared_ptr<IndexInfo> &index_info) -> std::optional<RID> {
        auto key = tuple.KeyFromTuple(table_info_->schema_, index_info->key_schema_, index_info->index_->GetKeyAttrs());
        std::vector<RID> matches;
        index_info->index_->ScanKey(key, &matches, txn);
        for (const auto rid : matches) {
          auto [meta, base_tuple, undo_link] = GetTupleAndUndoLink(txn_mgr, table_info_->table_.get(), rid);

          // An old index entry may point to a tuple whose key has since been
          // updated. Such an entry is history, not a conflict for this key.
          bool key_matches = true;
          for (const auto table_col : index_info->index_->GetKeyAttrs()) {
            const auto lhs = base_tuple.GetValue(&table_info_->schema_, table_col);
            const auto rhs = tuple.GetValue(&table_info_->schema_, table_col);
            if (lhs.IsNull() || rhs.IsNull() ? !(lhs.IsNull() && rhs.IsNull()) :
                                               !lhs.CompareExactlyEquals(rhs)) {
              key_matches = false;
              break;
            }
          }
          if (!key_matches) {
            continue;
          }

          if (index_info->is_primary_key_) {
            if (meta.ts_ == txn->GetTransactionTempTs()) {
              if (!meta.is_deleted_) {
                taint(txn, "primary key conflict with an uncommitted tuple");
              }
              return rid;
            }
            if (meta.ts_ > txn->GetReadTs()) {
              taint(txn, "primary key conflict with a newer tuple");
            }
            if (!meta.is_deleted_) {
              taint(txn, "primary key already exists");
            }
            return rid;
          }

          // A table without a primary key can still have a unique B+Tree
          // index. Reuse its RID when the indexed tuple is a committed delete;
          // this avoids rejecting a new version because the historical index
          // entry is intentionally retained for MVCC reads.
          if (!has_primary_index && meta.ts_ <= txn->GetReadTs() && meta.is_deleted_) {
            return rid;
          }
        }
        return std::nullopt;
      };

      if (has_primary_index) {
        for (const auto &index_info : indexes) {
          if (!index_info->is_primary_key_) {
            continue;
          }
          reusable_rid = find_reusable_rid(index_info);
          if (reusable_rid.has_value()) {
            break;
          }
        }
      } else {
        for (const auto &index_info : indexes) {
          reusable_rid = find_reusable_rid(index_info);
          if (reusable_rid.has_value()) {
            break;
          }
        }
      }

      if (reusable_rid.has_value()) {
        const auto rid = *reusable_rid;
        auto [base_meta, base_tuple, old_link] = GetTupleAndUndoLink(txn_mgr, table_info_->table_.get(), rid);
        tuple.SetRid(rid);

        std::optional<UndoLink> new_link = old_link;
        if (base_meta.ts_ != txn->GetTransactionTempTs()) {
          const auto *undo_base = base_meta.is_deleted_ ? nullptr : &base_tuple;
          auto log = GenerateNewUndoLog(&table_info_->schema_, undo_base, &tuple, base_meta.ts_,
                                        old_link.value_or(UndoLink{}));
          new_link = txn->AppendUndoLog(std::move(log));
        } else if (old_link.has_value() && old_link->prev_txn_ == txn->GetTransactionId()) {
          auto log = txn->GetUndoLog(old_link->prev_log_idx_);
          txn->ModifyUndoLog(old_link->prev_log_idx_,
                             GenerateUpdatedUndoLog(&table_info_->schema_, &base_tuple, &tuple, log));
        }

        const auto updated = UpdateTupleAndUndoLink(
            txn_mgr, rid, new_link, table_info_->table_.get(), txn,
            TupleMeta{txn->GetTransactionTempTs(), false}, tuple,
            [expected_ts = base_meta.ts_](const TupleMeta &meta, const Tuple &, RID, std::optional<UndoLink>) {
              return meta.ts_ == expected_ts;
            });
        if (!updated) {
          taint(txn, "concurrent primary key reuse conflict");
        }
        txn->AppendWriteSet(plan_->GetTableOid(), rid);

        for (const auto &index_info : exec_ctx_->GetCatalog()->GetTableIndexes(table_info_->name_)) {
          auto key = tuple.KeyFromTuple(table_info_->schema_, index_info->key_schema_, index_info->index_->GetKeyAttrs());
          // The primary-key entry already points at this RID. Secondary index
          // entries are append-only in MVCC and need the new key version.
          if (!index_info->is_primary_key_) {
            index_info->index_->InsertEntry(key, rid, txn);
          }
        }
        inserted_count_++;
        continue;
      }

      auto rid = table_info_->table_->InsertTuple(TupleMeta{txn->GetTransactionTempTs(), false}, tuple,
                                                  exec_ctx_->GetLockManager(), txn, plan_->GetTableOid());
      BUSTUB_ENSURE(rid.has_value(), "failed to insert tuple");

      tuple.SetRid(*rid);
      txn->AppendWriteSet(plan_->GetTableOid(), *rid);
      for (const auto &index_info : exec_ctx_->GetCatalog()->GetTableIndexes(table_info_->name_)) {
        auto key = tuple.KeyFromTuple(table_info_->schema_, index_info->key_schema_, index_info->index_->GetKeyAttrs());
        if (!index_info->index_->InsertEntry(key, *rid, txn) && index_info->is_primary_key_) {
          taint(txn, "primary key already exists");
        }
      }
      inserted_count_++;
    }
  }

  tuple_batch->emplace_back(std::vector<Value>{ValueFactory::GetIntegerValue(static_cast<int32_t>(inserted_count_))},
                            &GetOutputSchema());
  emitted_ = true;
  return true;
}

}  // namespace bustub
