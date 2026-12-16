//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// merge_filter_nlj.cpp
//
// Identification: src/optimizer/merge_filter_nlj.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <memory>
#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/exception.h"
#include "common/macros.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/plans/abstract_plan.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "execution/plans/projection_plan.h"
#include "optimizer/optimizer.h"
#include "type/type_id.h"

namespace bustub {

namespace {

/** @brief 表达式树中是否包含 OR（NLJAsHashJoin 对含 OR 的谓词直接放弃 HashJoin 转换）。 */
auto ContainsOr(const AbstractExpressionRef &expr) -> bool {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(expr.get());
      logic != nullptr && logic->logic_type_ == LogicType::Or) {
    return true;
  }
  for (const auto &child : expr->GetChildren()) {
    if (ContainsOr(child)) {
      return true;
    }
  }
  return false;
}

}  // namespace

/**
 * @brief rewrite expression to be used in nested loop joins. e.g., if we have `SELECT * FROM a, b WHERE a.x = b.y`,
 * we will have `#0.x = #0.y` in the filter plan node. We will need to figure out where does `0.x` and `0.y` belong
 * in NLJ (left table or right table?), and rewrite it as `#0.x = #1.y`.
 *
 * @param expr the filter expression
 * @param left_column_cnt number of columns in the left size of the NLJ
 * @param right_column_cnt number of columns in the left size of the NLJ
 */
auto Optimizer::RewriteExpressionForJoin(const AbstractExpressionRef &expr, size_t left_column_cnt, size_t right_column_cnt) -> AbstractExpressionRef {
  std::vector<AbstractExpressionRef> children;
  for (const auto &child : expr->GetChildren()) {
    children.emplace_back(RewriteExpressionForJoin(child, left_column_cnt, right_column_cnt));
  }
  if (const auto *column_value_expr = dynamic_cast<const ColumnValueExpression *>(expr.get());
      column_value_expr != nullptr) {
    BUSTUB_ENSURE(column_value_expr->GetTupleIdx() == 0, "tuple_idx cannot be value other than 0 before this stage.")
    auto col_idx = column_value_expr->GetColIdx();
    if (col_idx < left_column_cnt) {
      return std::make_shared<ColumnValueExpression>(0, col_idx, column_value_expr->GetReturnType());
    }
    if (col_idx >= left_column_cnt && col_idx < left_column_cnt + right_column_cnt) {
      return std::make_shared<ColumnValueExpression>(1, col_idx - left_column_cnt, column_value_expr->GetReturnType());
    }
    throw bustub::Exception("col_idx not in range");
  }
  return expr->CloneWithChildren(children);
}

/** @brief check if the predicate is true::boolean */
auto Optimizer::IsPredicateTrue(const AbstractExpressionRef &expr) -> bool {
  if (expr == nullptr) {
    return false;
  }
  if (const auto *const_expr = dynamic_cast<const ConstantValueExpression *>(expr.get()); const_expr != nullptr) {
    if (const_expr->val_.IsNull()) {
      return false;
    }
    return const_expr->val_.CastAs(TypeId::BOOLEAN).GetAs<bool>();
  }
  return false;
}

/**
 * @brief merge filter condition into nested loop join.
 * In planner, we plan cross join + filter with cross product (done with nested loop join) and a filter plan node. We
 * can merge the filter condition into nested loop join to achieve better efficiency.
 *
 * With `enable_extended_rule` (default custom pipeline only), a Filter directly on top of an INNER NLJ with a
 * non-tautological predicate is also merged: the WHERE predicate is rewritten for the join and AND-ed into the NLJ
 * predicate, so the following OptimizeNLJAsHashJoin can see cross-table equalities that were hidden in WHERE and turn
 * the NLJ into a HashJoin (single-side terms get pushed into the join inputs). WHERE predicates containing OR are not
 * merged, because OptimizeNLJAsHashJoin bails out on any OR and the merge would regress an existing HashJoin to NLJ.
 * Outer joins are never merged: moving WHERE into ON changes NULL-extension semantics. The starter pipeline keeps the
 * old tautological-predicate-only behavior (`enable_extended_rule == false`).
 */
auto Optimizer::OptimizeMergeFilterNLJ(const AbstractPlanNodeRef &plan, bool enable_extended_rule)
    -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeMergeFilterNLJ(child, enable_extended_rule));
  }
  auto optimized_plan = plan->CloneWithChildren(std::move(children));

  if (optimized_plan->GetType() == PlanType::Filter) {
    const auto &filter_plan = dynamic_cast<const FilterPlanNode &>(*optimized_plan);
    // Has exactly one child
    BUSTUB_ENSURE(optimized_plan->children_.size() == 1, "Filter with multiple children?? Impossible!");
    const auto &child_plan = optimized_plan->children_[0];
    if (child_plan->GetType() == PlanType::NestedLoopJoin) {
      const auto &nlj_plan = dynamic_cast<const NestedLoopJoinPlanNode &>(*child_plan);
      // Has exactly two children
      BUSTUB_ENSURE(child_plan->GetChildren().size() == 2, "NLJ should have exactly 2 children.");

      if (nlj_plan.Predicate() == nullptr || filter_plan.GetPredicate() == nullptr) {
        return optimized_plan;
      }

      const bool inner = nlj_plan.GetJoinType() == JoinType::INNER;
      const bool nlj_is_true = IsPredicateTrue(nlj_plan.Predicate());
      const auto left_cnt = nlj_plan.GetLeftPlan()->OutputSchema().GetColumnCount();
      const auto right_cnt = nlj_plan.GetRightPlan()->OutputSchema().GetColumnCount();

      if (nlj_is_true) {
        // The old fast path: replace the tautological predicate with the rewritten WHERE predicate. In extended mode
        // this is only safe for INNER joins; for outer joins a WHERE cannot be moved into ON.
        if (!enable_extended_rule || inner) {
          return std::make_shared<NestedLoopJoinPlanNode>(
              filter_plan.output_schema_, nlj_plan.GetLeftPlan(), nlj_plan.GetRightPlan(),
              RewriteExpressionForJoin(filter_plan.GetPredicate(), left_cnt, right_cnt), nlj_plan.GetJoinType());
        }
        return optimized_plan;
      }

      if (!enable_extended_rule || !inner) {
        return optimized_plan;
      }

      // OptimizeNLJAsHashJoin gives up on any OR in the join predicate. Do not pull an OR from WHERE into an
      // otherwise OR-free join predicate, or an existing HashJoin would regress back to NLJ.
      if (ContainsOr(filter_plan.GetPredicate())) {
        return optimized_plan;
      }

      auto rewritten_filter = RewriteExpressionForJoin(filter_plan.GetPredicate(), left_cnt, right_cnt);
      auto merged_predicate = std::make_shared<LogicExpression>(nlj_plan.Predicate(), std::move(rewritten_filter),
                                                                LogicType::And);
      return std::make_shared<NestedLoopJoinPlanNode>(
          nlj_plan.output_schema_, nlj_plan.GetLeftPlan(), nlj_plan.GetRightPlan(), std::move(merged_predicate),
          nlj_plan.GetJoinType());
    }
  }
  return optimized_plan;
}

}  // namespace bustub
