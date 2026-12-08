//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sort_executor.cpp
//
// Identification: src/execution/sort_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/sort_executor.h"

#include <algorithm>  // std::stable_sort

#include "common/config.h"  // BUSTUB_BATCH_SIZE
#include "execution/execution_common.h"

namespace bustub {

/**
 * Construct a new SortExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The sort plan to be executed
 * @param child_executor The child executor from which tuples are pulled
 */
SortExecutor::SortExecutor(ExecutorContext *exec_ctx, const SortPlanNode *plan,
                           std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), cmp_(plan->GetOrderBy()), child_executor_(std::move(child_executor)) {}

/** Initialize the sort: pull all child tuples, compute sort keys, and sort them. */
void SortExecutor::Init() {
  // 重置上一轮执行的状态（Init 可能被多次调用，须可重入）
  sorted_entries_.clear();
  cursor_ = 0;

  // 初始化子执行器
  child_executor_->Init();

  // 1. 逐批拉取子节点的全部输入，并为每个元组预计算排序键
  //    SortEntry = std::pair<SortKey, Tuple>；排序键 = order-bys 表达式在子节点输出 schema 上求值的结果
  std::vector<Tuple> tuples;
  std::vector<RID> rids;
  while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE)) {
    for (auto &tuple : tuples) {
      sorted_entries_.emplace_back(GenerateSortKey(tuple, plan_->GetOrderBy(), child_executor_->GetOutputSchema()),std::move(tuple));
    }
  }

  // 2. 稳定排序：TupleComparator 已处理 DESC / NULLS FIRST|LAST / 默认空值方向
  std::stable_sort(sorted_entries_.begin(), sorted_entries_.end(), cmp_);

  // 3. cursor_ 已归零，Next() 从 sorted_entries_[0] 开始输出
}

/**
 * Yield the next tuple batch from the sort.
 * @param[out] tuple_batch The next tuple batch produced by the sort
 * @param[out] rid_batch The next tuple RID batch produced by the sort
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
auto SortExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch, size_t batch_size)
    -> bool {
  // 批量接口约定：每次 Next 自行清空输出容器（顶层 PollExecutor 复用同一对 vector）
  tuple_batch->clear();
  rid_batch->clear();

  while (tuple_batch->size() < batch_size && cursor_ < sorted_entries_.size()) {
    tuple_batch->push_back(sorted_entries_[cursor_].second);
    rid_batch->push_back(sorted_entries_[cursor_].second.GetRid());
    cursor_++;
  }

  return !tuple_batch->empty();
}

}  // namespace bustub
