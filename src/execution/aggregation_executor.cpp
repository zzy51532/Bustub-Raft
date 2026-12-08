//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// aggregation_executor.cpp
//
// Identification: src/execution/aggregation_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <memory>
#include <utility>
#include "common/macros.h"

#include "execution/executors/aggregation_executor.h"

namespace bustub {

/**
 * Construct a new AggregationExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The insert plan to be executed
 * @param child_executor The child executor from which inserted tuples are pulled (may be `nullptr`)
 */
AggregationExecutor::AggregationExecutor(ExecutorContext *exec_ctx, const AggregationPlanNode *plan,
                                         std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx),
      plan_(plan),
      child_executor_(std::move(child_executor)),
      aht_(plan_->GetAggregates(), plan_->GetAggregateTypes()) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "AggregationExecutor requires plan and child");
}

/** Initialize the aggregation */
void AggregationExecutor::Init() {
  aht_.Clear();
  child_executor_->Init();

  std::vector<Tuple> tuples;
  std::vector<RID> rids;
  while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE)) {
    for (const auto &tuple : tuples) {
      aht_.InsertCombine(MakeAggregateKey(&tuple), MakeAggregateValue(&tuple));
    }
  }

  if (aht_.Begin() == aht_.End() && plan_->GetGroupBys().empty()) {
    // 空输入时也要产出与 schema 类型一致的 NULL，否则序列化宽度不匹配会读出错值
    const auto &empty_agg_types = plan_->GetAggregateTypes();
    const auto &empty_agg_exprs = plan_->GetAggregates();
    std::vector<Value> empty_values;
    empty_values.reserve(empty_agg_types.size());
    for (size_t i = 0; i < empty_agg_types.size(); i++) {
      if (empty_agg_types[i] == AggregationType::CountStarAggregate) {
        empty_values.emplace_back(ValueFactory::GetIntegerValue(0));
      } else if (empty_agg_types[i] == AggregationType::CountAggregate) {
        empty_values.emplace_back(ValueFactory::GetNullValueByType(TypeId::INTEGER));
      } else {
        empty_values.emplace_back(ValueFactory::GetNullValueByType(empty_agg_exprs[i]->GetReturnType().GetType()));
      }
    }
    aht_.InsertCombine(AggregateKey{}, AggregateValue{std::move(empty_values)});
  }
  aht_iterator_ = aht_.Begin();
}

/**
 * Yield the next tuple batch from the aggregation.
 * @param[out] tuple_batch The next batch of tuples produced by the aggregation
 * @param[out] rid_batch The next batch of tuple RIDs produced by the aggregation
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if any tuples were produced, `false` if there are no more tuples
 */

auto AggregationExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                               size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  if (batch_size == 0 || !aht_iterator_.has_value()) {
    return false;
  }

  while (tuple_batch->size() < batch_size && *aht_iterator_ != aht_.End()) {
    const auto &key = aht_iterator_->Key();
    const auto &value = aht_iterator_->Val();
    std::vector<Value> values;
    values.reserve(key.group_bys_.size() + value.aggregates_.size());
    values.insert(values.end(), key.group_bys_.begin(), key.group_bys_.end());
    values.insert(values.end(), value.aggregates_.begin(), value.aggregates_.end());
    tuple_batch->emplace_back(std::move(values), &GetOutputSchema());
    rid_batch->emplace_back(RID{});
    ++(*aht_iterator_);
  }
  return !tuple_batch->empty();
}

/** Do not use or remove this function; otherwise, you will get zero points. */
auto AggregationExecutor::GetChildExecutor() const -> const AbstractExecutor * { return child_executor_.get(); }

}  // namespace bustub
