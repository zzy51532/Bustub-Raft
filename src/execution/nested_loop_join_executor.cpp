//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// nested_loop_join_executor.cpp
//
// Identification: src/execution/nested_loop_join_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/nested_loop_join_executor.h"
#include <utility>
#include "binder/table_ref/bound_join_ref.h"
#include "common/exception.h"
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

auto DrainExecutor(AbstractExecutor *executor) -> std::vector<Tuple> {
  std::vector<Tuple> tuples;
  std::vector<RID> rids;
  std::vector<Tuple> batch;
  std::vector<RID> rid_batch;
  while (executor->Next(&batch, &rid_batch, BUSTUB_BATCH_SIZE)) {
    tuples.insert(tuples.end(), batch.begin(), batch.end());
  }
  return tuples;
}

}  // namespace

/**
 * Construct a new NestedLoopJoinExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The nested loop join plan to be executed
 * @param left_executor The child executor that produces tuple for the left side of join
 * @param right_executor The child executor that produces tuple for the right side of join
 */
NestedLoopJoinExecutor::NestedLoopJoinExecutor(ExecutorContext *exec_ctx, const NestedLoopJoinPlanNode *plan,
                                               std::unique_ptr<AbstractExecutor> &&left_executor,
                                               std::unique_ptr<AbstractExecutor> &&right_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), left_executor_(std::move(left_executor)),
      right_executor_(std::move(right_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && left_executor_ != nullptr && right_executor_ != nullptr,
                "NestedLoopJoinExecutor requires a plan and two children");
  if (plan->GetJoinType() != JoinType::LEFT && plan->GetJoinType() != JoinType::INNER) {
    // Note for Spring 2025: You ONLY need to implement left join and inner join.
    throw bustub::NotImplementedException(fmt::format("join type {} not supported", plan->GetJoinType()));
  }
}

/** Initialize the join */
void NestedLoopJoinExecutor::Init() {
  output_tuples_.clear();
  cursor_ = 0;
  left_executor_->Init();
  right_executor_->Init();

  auto left_tuples = DrainExecutor(left_executor_.get());
  auto right_tuples = DrainExecutor(right_executor_.get());
  const auto &left_schema = left_executor_->GetOutputSchema();
  const auto &right_schema = right_executor_->GetOutputSchema();

  for (const auto &left_tuple : left_tuples) {
    bool matched = false;
    for (const auto &right_tuple : right_tuples) {
      bool qualifies = true;
      if (plan_->Predicate() != nullptr) {
        const auto value = plan_->Predicate()->EvaluateJoin(&left_tuple, left_schema, &right_tuple, right_schema);
        qualifies = !value.IsNull() && value.GetAs<bool>();
      }
      if (qualifies) {
        matched = true;
        output_tuples_.push_back( MakeJoinedTuple(left_tuple, left_schema, &right_tuple, right_schema, plan_->OutputSchema()));
      }
    }
    if (!matched && plan_->GetJoinType() == JoinType::LEFT) {
      output_tuples_.push_back(MakeJoinedTuple(left_tuple, left_schema, nullptr, right_schema, plan_->OutputSchema()));
    }
  }
}

/**
 * Yield the next tuple batch from the join.
 * @param[out] tuple_batch The next tuple batch produced by the join
 * @param[out] rid_batch The next tuple RID batch produced by the join
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
auto NestedLoopJoinExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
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
