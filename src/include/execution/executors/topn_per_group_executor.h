//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// topn_per_group_executor.h
//
// Identification: src/include/execution/executors/topn_per_group_executor.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/util/hash_util.h"
#include "execution/execution_common.h"
#include "execution/executor_context.h"
#include "execution/executors/abstract_executor.h"
#include "execution/plans/seq_scan_plan.h"
#include "execution/plans/topn_per_group_plan.h"
#include "storage/table/tuple.h"

namespace bustub {

/** 分组键（SortKey）哈希：NULL 值不参与哈希（与 std::hash<AggregateKey> 同一套实现） */
struct SortKeyHash {
  auto operator()(const SortKey &key) const -> std::size_t {
    std::size_t curr_hash = 0;
    for (const auto &value : key) {
      if (!value.IsNull()) {
        curr_hash = HashUtil::CombineHashes(curr_hash, HashUtil::HashValue(&value));
      }
    }
    return curr_hash;
  }
};

/** 分组键相等比较：逐列 CompareExactlyEquals，两个 NULL 视为相等（与 GROUP BY 语义一致） */
struct SortKeyEqual {
  auto operator()(const SortKey &lhs, const SortKey &rhs) const -> bool {
    if (lhs.size() != rhs.size()) {
      return false;
    }
    for (size_t i = 0; i < lhs.size(); i++) {
      if (lhs[i].IsNull() || rhs[i].IsNull()) {
        if (!(lhs[i].IsNull() && rhs[i].IsNull())) {
          return false;
        }
        continue;
      }
      if (!lhs[i].CompareExactlyEquals(rhs[i])) {
        return false;
      }
    }
    return true;
  }
};

/**
 * The TopNPerGroupExecutor executor executes a topn.
 */
class TopNPerGroupExecutor : public AbstractExecutor {
 public:
  TopNPerGroupExecutor(ExecutorContext *exec_ctx, const TopNPerGroupPlanNode *plan,
                       std::unique_ptr<AbstractExecutor> &&child_executor);

  void Init() override;
  auto Next(std::vector<Tuple> *tuple_batch, std::vector<RID> *rid_batch, size_t batch_size) -> bool override;

  auto GetOutputSchema() const -> const Schema & override { return plan_->OutputSchema(); }

 private:
  /** The TopNPerGroup plan node to be executed */
  [[maybe_unused]] const TopNPerGroupPlanNode *plan_;
  /** The child executor from which tuples are obtained */
  std::unique_ptr<AbstractExecutor> child_executor_;
  /** Compares two SortEntry based on the plan's order-bys */
  TupleComparator cmp_;
  /** 分组键 -> 该组的大小受限堆（每组至多 n 个元素） */
  std::unordered_map<SortKey, std::priority_queue<SortEntry, std::vector<SortEntry>, TupleComparator>, SortKeyHash,
                     SortKeyEqual>
      heaps_;
  /** 倾倒后的有序输出（组按分组键升序、组内 best-first），由 Next() 逐批发出 */
  std::vector<SortEntry> output_entries_;
  /** 输出游标 */
  size_t cursor_{0};
};
}  // namespace bustub
