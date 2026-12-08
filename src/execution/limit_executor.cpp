//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// limit_executor.cpp
//
// Identification: src/execution/limit_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/limit_executor.h"
#include <algorithm>
#include <utility>
#include "common/macros.h"

namespace bustub {

/**
 * Construct a new LimitExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The limit plan to be executed
 * @param child_executor The child executor from which limited tuples are pulled
 */
LimitExecutor::LimitExecutor(ExecutorContext *exec_ctx, const LimitPlanNode *plan,
                             std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), child_executor_(std::move(child_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "LimitExecutor requires plan and child");
}

/** Initialize the limit */
void LimitExecutor::Init() {
  remaining_ = plan_->GetLimit();
  child_executor_->Init();
}

/**
 * Yield the next tuple batch from the limit.
 * @param[out] tuple_batch The next tuple batch produced by the limit
 * @param[out] rid_batch The next tuple RID batch produced by the limit
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
auto LimitExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                         size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  if (remaining_ == 0 || batch_size == 0) {
    return false;
  }

  std::vector<Tuple> child_tuples;
  std::vector<RID> child_rids;
  const auto request_size = std::min(batch_size, remaining_);
  const bool active = child_executor_->Next(&child_tuples, &child_rids, request_size);
  const auto count = std::min({request_size, child_tuples.size(), child_rids.size()});
  tuple_batch->insert(tuple_batch->end(), child_tuples.begin(), child_tuples.begin() + count);
  rid_batch->insert(rid_batch->end(), child_rids.begin(), child_rids.begin() + count);
  remaining_ -= count;
  if (!active && count == 0) {
    remaining_ = 0;
  }
  return !tuple_batch->empty();
}

}  // namespace bustub
