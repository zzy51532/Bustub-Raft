//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// nested_index_join_executor.cpp
//
// Identification: src/execution/nested_index_join_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/nested_index_join_executor.h"
#include <utility>
#include "catalog/catalog.h"
#include "common/macros.h"
#include "type/value_factory.h"

namespace bustub {

namespace {

auto MakeJoinedTuple(const Tuple &left, const Schema &left_schema, const Tuple *right, const Schema &right_schema,
                     const Schema &output_schema) -> Tuple {
  std::vector<Value> values;
  values.reserve(output_schema.GetColumnCount());
  for (uint32_t i = 0; i < left_schema.GetColumnCount(); i++) {
    values.emplace_back(left.GetValue(&left_schema, i));
  }
  for (uint32_t i = 0; i < right_schema.GetColumnCount(); i++) {
    values.emplace_back(right == nullptr ? ValueFactory::GetNullValueByType(right_schema.GetColumn(i).GetType())
                                         : right->GetValue(&right_schema, i));
  }
  return Tuple{std::move(values), &output_schema};
}

}  // namespace

/**
 * Creates a new nested index join executor.
 * @param exec_ctx the context that the nested index join should be performed in
 * @param plan the nested index join plan to be executed
 * @param child_executor the outer table
 */
NestedIndexJoinExecutor::NestedIndexJoinExecutor(ExecutorContext *exec_ctx, const NestedIndexJoinPlanNode *plan,
                                                 std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), child_executor_(std::move(child_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "NestedIndexJoinExecutor requires a plan and child");
  if (plan->GetJoinType() != JoinType::LEFT && plan->GetJoinType() != JoinType::INNER) {
    // Note for Spring 2025: You ONLY need to implement left join and inner join.
    throw bustub::NotImplementedException(fmt::format("join type {} not supported", plan->GetJoinType()));
  }
  table_info_ = exec_ctx_->GetCatalog()->GetTable(plan_->GetInnerTableOid());
  index_info_ = exec_ctx_->GetCatalog()->GetIndex(plan_->GetIndexOid());
  BUSTUB_ENSURE(table_info_ != nullptr && index_info_ != nullptr, "nested index join metadata does not exist");
}

void NestedIndexJoinExecutor::Init() {
  output_tuples_.clear();
  cursor_ = 0;
  child_executor_->Init();

  std::vector<Tuple> outer_tuples;
  std::vector<Tuple> batch;
  std::vector<RID> rid_batch;
  while (child_executor_->Next(&batch, &rid_batch, BUSTUB_BATCH_SIZE)) {
    outer_tuples.insert(outer_tuples.end(), batch.begin(), batch.end());
  }

  const auto &outer_schema = child_executor_->GetOutputSchema();
  for (const auto &outer_tuple : outer_tuples) {
    bool matched = false;
    auto key_value = plan_->KeyPredicate()->Evaluate(&outer_tuple, outer_schema);
    if (!key_value.IsNull()) {
      Tuple key{std::vector<Value>{std::move(key_value)}, &index_info_->key_schema_};
      std::vector<RID> rids;
      index_info_->index_->ScanKey(key, &rids, exec_ctx_->GetTransaction());
      for (const auto rid : rids) {
        auto [meta, inner_tuple] = table_info_->table_->GetTuple(rid);
        if (meta.is_deleted_) {
          continue;
        }
        matched = true;
        output_tuples_.push_back(
            MakeJoinedTuple(outer_tuple, outer_schema, &inner_tuple, table_info_->schema_, plan_->OutputSchema()));
      }
    }
    if (!matched && plan_->GetJoinType() == JoinType::LEFT) {
      output_tuples_.push_back(
          MakeJoinedTuple(outer_tuple, outer_schema, nullptr, table_info_->schema_, plan_->OutputSchema()));
    }
  }
}

auto NestedIndexJoinExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                                   size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  while (tuple_batch->size() < batch_size && cursor_ < output_tuples_.size()) {
    tuple_batch->push_back(output_tuples_[cursor_++]);
    rid_batch->emplace_back(RID{});
  }
  return !tuple_batch->empty();
}

}  // namespace bustub
