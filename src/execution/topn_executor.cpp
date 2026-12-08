//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// topn_executor.cpp
//
// Identification: src/execution/topn_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/topn_executor.h"

#include <algorithm>  // std::reverse

#include "common/macros.h"  // BUSTUB_ENSURE
#include "execution/execution_common.h"

namespace bustub {

/**
 * Construct a new TopNExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The TopN plan to be executed
 * @param child_executor The child executor from which tuples are pulled
 */
TopNExecutor::TopNExecutor(ExecutorContext *exec_ctx, const TopNPlanNode *plan, std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx),
      plan_(plan),
      cmp_(plan->GetOrderBy()),
      child_executor_(std::move(child_executor)),
      top_entries_(cmp_) {}

/** Initialize the TopN: stream all child tuples through a size-bounded heap, then drain it. */
void TopNExecutor::Init() {
  // 重置状态：priority_queue 不能整体清空比较器，直接重新构造一个空堆最干净
  top_entries_ = std::priority_queue<SortEntry, std::vector<SortEntry>, TupleComparator>(cmp_);
  output_entries_.clear();
  cursor_ = 0;

  BUSTUB_ENSURE(child_executor_ != nullptr, "TopNExecutor requires a child executor");
  child_executor_->Init();

  // 构建阶段（流水式维护大小为 n 的堆）：
  // 以 batch_size=1 逐条拉取子节点输入 —— 满足 TopNCheckExecutor 的检查不变量：
  // 每次子节点 Next() 后 GetNumInHeap() 恰好 +1（堆未满时），且始终 <= n。
  std::vector<Tuple> tuples;
  std::vector<RID> rids;
  while (child_executor_->Next(&tuples, &rids, 1)) {
    for (auto &tuple : tuples) {
      // 比较器为 TupleComparator（"排序在前"为小），因此 priority_queue::top()
      // 返回"最差"（排序最后）的元素；push 后若超过 n 就弹出最差者，
      // 堆中始终保留"最好的 n 个"。
      top_entries_.emplace(GenerateSortKey(tuple, plan_->GetOrderBy(), child_executor_->GetOutputSchema()),std::move(tuple));
      if (top_entries_.size() > plan_->GetN()) {
        top_entries_.pop();
      }
    }
  }

  // 子节点已耗尽：把堆中剩余 min(n, 输入规模) 个元素倾倒进 output_entries_。
  // 弹出顺序是 最差 -> 最好，反转后即 最好 -> 最差（最终输出顺序）。
  output_entries_.reserve(top_entries_.size());
  while (!top_entries_.empty()) {
    output_entries_.push_back(top_entries_.top());
    top_entries_.pop();
  }
  std::reverse(output_entries_.begin(), output_entries_.end());
  cursor_ = 0;
}

/**
 * Yield the next tuple batch from the TopN.
 * @param[out] tuple_batch The next tuple batch produced by the TopN
 * @param[out] rid_batch The next tuple RID batch produced by the TopN
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
auto TopNExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch, size_t batch_size)
    -> bool {
  tuple_batch->clear();
  rid_batch->clear();

  // 构建已在 Init() 完成，这里只负责从已排序的输出缓冲中逐批发出元组
  while (tuple_batch->size() < batch_size && cursor_ < output_entries_.size()) {
    tuple_batch->push_back(output_entries_[cursor_].second);
    rid_batch->push_back(output_entries_[cursor_].second.GetRid());
    cursor_++;
  }
  return !tuple_batch->empty();
}

/** @return The size of top_entries_ container, which will be called on each child_executor->Next(). */
auto TopNExecutor::GetNumInHeap() -> size_t { return top_entries_.size(); }

}  // namespace bustub
