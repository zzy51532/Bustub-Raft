//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sort_limit_as_topn.cpp
//
// Identification: src/optimizer/sort_limit_as_topn.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "optimizer/optimizer.h"

#include <memory>
#include <utility>
#include <vector>

#include "common/macros.h"
#include "execution/plans/limit_plan.h"
#include "execution/plans/sort_plan.h"
#include "execution/plans/topn_plan.h"

namespace bustub {

/**
 * @brief optimize sort + limit as top N
 *
 * `LIMIT n` on top of `ORDER BY ...` only needs the n extreme rows. Instead of
 * fully sorting the child output and then discarding everything past the n-th
 * row, rewrite the pair into a single TopN plan node, whose executor keeps a
 * size-n heap and never materializes the whole sorted result.
 */
auto Optimizer::OptimizeSortLimitAsTopN(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  // 1. Post-order traversal: optimize every child subtree first, so that nested
  //    Sort+Limit pairs deep inside the tree are rewritten before the current
  //    node is examined.
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeSortLimitAsTopN(child));
  }

  // 2. Clone the current node with the optimized children. All plan nodes are
  //    immutable in BusTub, so cloning is the standard way to rebuild a tree.
  auto optimized_plan = plan->CloneWithChildren(std::move(children));

  // 3. The rewrite only fires on a Limit whose single child is a Sort.
  if (optimized_plan->GetType() == PlanType::Limit) {
    const auto &limit_plan = dynamic_cast<const LimitPlanNode &>(*optimized_plan);
    BUSTUB_ASSERT(optimized_plan->children_.size() == 1, "Limit should have exactly one child.");
    const auto &child_plan = *optimized_plan->children_[0];

    if (child_plan.GetType() == PlanType::Sort) {
      const auto &sort_plan = dynamic_cast<const SortPlanNode &>(child_plan);
      // Sort + Limit(n) == TopN(n): reuse the Limit's output schema (identical
      // to the Sort's), forward the sort keys/directions unchanged, and take
      // the limit as the heap size n. The Sort node (and its full sort) is
      // dropped from the tree.
      return std::make_shared<TopNPlanNode>(limit_plan.output_schema_, sort_plan.GetChildPlan(),
                                            sort_plan.GetOrderBy(), limit_plan.GetLimit());
    }
  }

  // 4. Anything else (other node types, Limit over non-Sort child, ...) passes
  //    through untouched.
  return optimized_plan;
}

}  // namespace bustub
