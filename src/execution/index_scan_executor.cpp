//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// index_scan_executor.cpp
//
// Identification: src/execution/index_scan_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/index_scan_executor.h"
#include <algorithm>
#include <unordered_set>
#include <utility>
#include "catalog/catalog.h"
#include "common/macros.h"
#include "concurrency/transaction_manager.h"
#include "execution/execution_common.h"
#include "storage/index/b_plus_tree_index.h"
#include "type/value_factory.h"

namespace bustub {

namespace {

template <size_t KeySize>
void CollectBPlusTreeEntries(IndexInfo *index_info, std::vector<RID> *rids, std::vector<Tuple> *keys) {
  using Index = BPlusTreeIndex<GenericKey<KeySize>, RID, GenericComparator<KeySize>>;
  auto *index = dynamic_cast<Index *>(index_info->index_.get());
  BUSTUB_ENSURE(index != nullptr, "index type and key size do not match");
  auto iter = index->GetBeginIterator();
  const auto end = index->GetEndIterator();
  for (; iter != end; ++iter) {
    const auto [key, rid] = *iter;
    std::vector<Value> values;
    values.reserve(index_info->key_schema_.GetColumnCount());
    for (uint32_t column_idx = 0; column_idx < index_info->key_schema_.GetColumnCount(); column_idx++) {
      values.emplace_back(key.ToValue(&index_info->key_schema_, column_idx));
    }
    keys->emplace_back(std::move(values), &index_info->key_schema_);
    rids->push_back(rid);
  }
}

void CollectBPlusTreeEntries(IndexInfo *index_info, std::vector<RID> *rids, std::vector<Tuple> *keys) {
  switch (index_info->key_size_) {
    case 4:
      CollectBPlusTreeEntries<4>(index_info, rids, keys);
      break;
    case 8:
      CollectBPlusTreeEntries<8>(index_info, rids, keys);
      break;
    case 16:
      CollectBPlusTreeEntries<16>(index_info, rids, keys);
      break;
    case 32:
      CollectBPlusTreeEntries<32>(index_info, rids, keys);
      break;
    case 64:
      CollectBPlusTreeEntries<64>(index_info, rids, keys);
      break;
    default:
      throw NotImplementedException("unsupported B+Tree index key size");
  }
}

}  // namespace

/**
 * Creates a new index scan executor.
 * @param exec_ctx the executor context
 * @param plan the index scan plan to be executed
 */
IndexScanExecutor::IndexScanExecutor(ExecutorContext *exec_ctx, const IndexScanPlanNode *plan)
    : AbstractExecutor(exec_ctx), plan_(plan) {
  BUSTUB_ENSURE(plan_ != nullptr, "IndexScanExecutor requires a plan");
  table_info_ = exec_ctx_->GetCatalog()->GetTable(plan_->table_oid_);
  index_info_ = exec_ctx_->GetCatalog()->GetIndex(plan_->index_oid_);
  BUSTUB_ENSURE(table_info_ != nullptr && index_info_ != nullptr, "index scan metadata does not exist");
}

void IndexScanExecutor::Init() {
  tuples_.clear();
  rids_.clear();
  std::vector<Tuple> index_keys;
  cursor_ = 0;

  if (plan_->pred_keys_.empty()) {
    if (index_info_->index_type_ != IndexType::BPlusTreeIndex) {
      throw NotImplementedException("full scan is only supported for B+Tree indexes");
    }
    CollectBPlusTreeEntries(index_info_.get(), &rids_, &index_keys);
  } else {
    std::unordered_set<RID> seen;
    const auto key_count = index_info_->index_->GetKeyAttrs().size();
    if (key_count > 1 && plan_->pred_keys_.size() == key_count) {
      std::vector<Value> values;
      values.reserve(key_count);
      for (const auto &key_expr : plan_->pred_keys_) {
        values.emplace_back(key_expr->Evaluate(nullptr, Schema({})));
      }
      Tuple key{std::move(values), &index_info_->key_schema_};
      std::vector<RID> matches;
      index_info_->index_->ScanKey(key, &matches, exec_ctx_->GetTransaction());
      for (const auto rid : matches) {
        if (seen.insert(rid).second) {
          rids_.push_back(rid);
        }
      }
    } else {
      for (const auto &key_expr : plan_->pred_keys_) {
        auto value = key_expr->Evaluate(nullptr, Schema({}));
        Tuple key{std::vector<Value>{std::move(value)}, &index_info_->key_schema_};
        std::vector<RID> matches;
        index_info_->index_->ScanKey(key, &matches, exec_ctx_->GetTransaction());
        for (const auto rid : matches) {
          if (seen.insert(rid).second) {
            rids_.push_back(rid);
          }
        }
      }
    }
  }

  for (size_t entry_idx = 0; entry_idx < rids_.size(); entry_idx++) {
    const auto rid = rids_[entry_idx];
    auto [meta, tuple, undo_link] = GetTupleAndUndoLink(exec_ctx_->GetTransactionManager(), table_info_->table_.get(), rid);
    auto *txn = exec_ctx_->GetTransaction();
    std::optional<Tuple> visible_tuple;
    if (txn == nullptr) {
      if (!meta.is_deleted_) {
        visible_tuple = std::move(tuple);
      }
    } else if (meta.ts_ == txn->GetTransactionTempTs()) {
      if (!meta.is_deleted_) {
        visible_tuple = std::move(tuple);
      }
    } else {
      auto undo_logs = CollectUndoLogs(rid, meta, tuple, undo_link, txn, exec_ctx_->GetTransactionManager());
      if (undo_logs.has_value()) {
        visible_tuple = ReconstructTuple(&table_info_->schema_, tuple, meta, *undo_logs);
      }
    }
    if (!visible_tuple.has_value()) {
      continue;
    }
    if (!index_keys.empty()) {
      const auto visible_key = visible_tuple->KeyFromTuple(table_info_->schema_, index_info_->key_schema_, index_info_->index_->GetKeyAttrs());
      // A retained historical index entry may point to the same RID after the
      // tuple's key changes. It is only valid for this snapshot if its key
      // matches the reconstructed tuple version.
      if (!IsTupleContentEqual(index_keys[entry_idx], visible_key)) {
        continue;
      }
    }
    if (plan_->filter_predicate_ != nullptr) {
      auto value = plan_->filter_predicate_->Evaluate(&*visible_tuple, table_info_->schema_);
      if (value.IsNull() || !value.GetAs<bool>()) {
        continue;
      }
    }
    visible_tuple->SetRid(rid);
    tuples_.push_back(std::move(*visible_tuple));
  }
}

auto IndexScanExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                             size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  while (tuple_batch->size() < batch_size && cursor_ < tuples_.size()) {
    tuple_batch->push_back(tuples_[cursor_]);
    rid_batch->push_back(tuples_[cursor_].GetRid());
    cursor_++;
  }
  return !tuple_batch->empty();
}

}  // namespace bustub
