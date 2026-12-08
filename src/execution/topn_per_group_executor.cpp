//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// topn_per_group_executor.cpp
//
// Identification: src/execution/topn_per_group_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/topn_per_group_executor.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "common/config.h"
#include "execution/execution_common.h"

namespace bustub {

namespace {

/** 分组键字典序比较（输出时按组排序用；NULL 视为最小，nulls-first） */
struct SortKeyLess {
  auto operator()(const SortKey &lhs, const SortKey &rhs) const -> bool {
    const size_t common = std::min(lhs.size(), rhs.size());
    for (size_t i = 0; i < common; i++) {
      const bool l_null = lhs[i].IsNull();
      const bool r_null = rhs[i].IsNull();
      if (l_null || r_null) {
        if (l_null && r_null) {
          continue;
        }
        return l_null;  // NULL < 非 NULL
      }
      if (lhs[i].CompareEquals(rhs[i]) == CmpBool::CmpTrue) {
        continue;
      }
      return lhs[i].CompareLessThan(rhs[i]) == CmpBool::CmpTrue;
    }
    return lhs.size() < rhs.size();
  }
};

}  // namespace

/**
 * Construct a new TopNPerGroupExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The TopNPerGroup plan to be executed
 * @param child_executor The child executor from which tuples are pulled
 */
TopNPerGroupExecutor::TopNPerGroupExecutor(ExecutorContext *exec_ctx, const TopNPerGroupPlanNode *plan,
                                           std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx),
      plan_(plan),
      cmp_(plan->GetOrderBy()),
      child_executor_(std::move(child_executor)) {}

/** Initialize the TopNPerGroup: group all child tuples and keep a size-bounded heap per group. */
void TopNPerGroupExecutor::Init() {
  // 重置状态（Init 可重复调用）
  heaps_.clear();
  output_entries_.clear();
  cursor_ = 0;

  child_executor_->Init();

  // 构建阶段：按组维护独立的大小受限堆（TopNPerGroup 无 check 约束，可整批拉取）
  std::vector<Tuple> tuples;
  std::vector<RID> rids;
  while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE)) {
    for (auto &tuple : tuples) {
      // 1. 计算分组键：group-bys 表达式在子节点输出 schema 上求值
      SortKey group_key;
      group_key.reserve(plan_->GetGroupBy().size());
      for (const auto &group_by : plan_->GetGroupBy()) {
        group_key.emplace_back(group_by->Evaluate(&tuple, child_executor_->GetOutputSchema()));
      }

      // 2. 取出（或新建）该组的堆。注意 priority_queue 以 TupleComparator 为模板参数，
      //    而 TupleComparator 没有默认构造函数，不能使用 operator[]（会要求默认构造），
      //    必须用 try_emplace 显式传入比较器 cmp_ 构造新堆。
      auto it = heaps_.try_emplace(group_key, cmp_).first;
      auto &heap = it->second;

      // 3. 插入该元组；若超过每组的 n，弹出最差者（top() 即排序最后者）
      heap.emplace(GenerateSortKey(tuple, plan_->GetOrderBy(), child_executor_->GetOutputSchema()), std::move(tuple));
      if (heap.size() > plan_->GetN()) {
        heap.pop();
      }
    }
  }

  // 倾倒阶段：为保证输出确定、可预期，按分组键升序输出各组
  // （组内弹出顺序为 最差->最好，反转后为 最好->最差）。
  std::vector<SortKey> group_keys;
  group_keys.reserve(heaps_.size());
  for (const auto &[key, heap] : heaps_) {
    group_keys.push_back(key);
  }
  std::sort(group_keys.begin(), group_keys.end(), SortKeyLess{});

  for (const auto &key : group_keys) {
    auto &heap = heaps_.at(key);
    std::vector<SortEntry> group_entries;
    group_entries.reserve(heap.size());
    while (!heap.empty()) {
      group_entries.push_back(heap.top());
      heap.pop();
    }
    std::reverse(group_entries.begin(), group_entries.end());
    output_entries_.insert(output_entries_.end(), std::make_move_iterator(group_entries.begin()),
                           std::make_move_iterator(group_entries.end()));
  }
  cursor_ = 0;
}

/**
 * Yield the next tuple batch from the TopNPerGroup.
 * @param[out] tuple_batch The next tuple batch produced by the TopNPerGroup
 * @param[out] rid_batch The next tuple RID batch produced by the TopNPerGroup
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
auto TopNPerGroupExecutor::Next(std::vector<Tuple> *tuple_batch, std::vector<RID> *rid_batch, size_t batch_size)
    -> bool {
  tuple_batch->clear();
  rid_batch->clear();

  while (tuple_batch->size() < batch_size && cursor_ < output_entries_.size()) {
    tuple_batch->push_back(output_entries_[cursor_].second);
    rid_batch->push_back(output_entries_[cursor_].second.GetRid());
    cursor_++;
  }
  return !tuple_batch->empty();
}

}  // namespace bustub
