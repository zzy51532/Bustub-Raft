//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// column_pruning.cpp
//
// Identification: src/optimizer/column_pruning.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "optimizer/optimizer.h"

#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "catalog/schema.h"
#include "common/macros.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/plans/projection_plan.h"
#include "execution/plans/seq_scan_plan.h"

namespace bustub {

/**
 * @brief column pruning for child plan following a projection plan
 * @param plan the plan to optimize
 * @return the new plan with column pruning
 *
 * Rewrites a `Projection` sitting directly on top of a `SeqScan`: when every
 * projection expression is a plain column reference, the scan only needs to
 * produce the referenced columns. The SeqScan's output schema is replaced by a
 * pruned schema holding exactly those columns and the projection expressions
 * are remapped onto the compacted column indices, cutting tuple width (and
 * with it scan IO / memory / downstream expression work).
 *
 * Fork-specific soundness note: in this fork `SeqScanExecutor::Next()` emits
 * the FULL table tuple regardless of `OutputSchema()`, while `ProjectionExecutor`
 * evaluates expressions against the child's output schema using schema-derived
 * offsets (`Tuple::GetValue` reads at `Column::GetOffset()`). A pruned schema is
 * therefore only offset-compatible with the emitted tuple when the kept columns
 * form a prefix {0, 1, ..., k-1} of the original schema; for any other column
 * set the offsets would not match the tuple layout and the rewrite would
 * silently produce wrong values. This implementation only rewrites prefix
 * column sets, and only when the SeqScan carries no filter predicate (whose
 * column indices would also be invalidated by re-indexing).
 */
auto Optimizer::OptimizeColumnPruning(const bustub::AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  // 1. Post-order traversal: optimize every child subtree first.
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeColumnPruning(child));
  }

  // 2. Clone the current node with the optimized children.
  auto optimized_plan = plan->CloneWithChildren(std::move(children));

  // 3. Only a Projection with exactly one child is a rewrite candidate.
  if (optimized_plan->GetType() == PlanType::Projection) {
    const auto &projection_plan = dynamic_cast<const ProjectionPlanNode &>(*optimized_plan);
    BUSTUB_ENSURE(optimized_plan->children_.size() == 1, "Projection with multiple children?? That's weird!");
    const auto &child_plan = optimized_plan->children_[0];

    // 3.1 The child must be a bare SeqScan. A scan that already carries a
    //     filter predicate is left alone: the predicate references columns by
    //     their full-schema indices and would be broken by re-indexing.
    if (child_plan->GetType() == PlanType::SeqScan) {
      const auto &seq_scan_plan = dynamic_cast<const SeqScanPlanNode &>(*child_plan);
      if (seq_scan_plan.filter_predicate_ != nullptr) {
        return optimized_plan;
      }

      const auto &child_schema = child_plan->OutputSchema();
      const uint32_t child_column_cnt = child_schema.GetColumnCount();

      // 3.2 Collect the columns referenced by the projection expressions. Every
      //     expression must be a top-level ColumnValueExpression bound to the
      //     child tuple (tuple_idx == 0) with an in-range column index; any
      //     other expression shape (arithmetic, constants, ...) makes us bail
      //     out conservatively.
      std::vector<uint32_t> used_cols;            // original indices, in first-use order
      std::unordered_set<uint32_t> used_col_set;  // dedup set
      bool can_prune = true;
      for (const auto &expr : projection_plan.GetExpressions()) {
        const auto *col_expr = dynamic_cast<const ColumnValueExpression *>(expr.get());
        if (col_expr == nullptr || col_expr->GetTupleIdx() != 0 || col_expr->GetColIdx() >= child_column_cnt) {
          can_prune = false;
          break;
        }
        if (used_col_set.insert(col_expr->GetColIdx()).second) {
          used_cols.push_back(col_expr->GetColIdx());
        }
      }

      // 3.3 Soundness guards: at least one column must be dropped (otherwise
      //     there is nothing to prune), and the kept columns must form the
      //     prefix {0, 1, ..., used_cols.size()-1} in increasing order — see
      //     the fork-specific note above about schema offsets.
      if (!can_prune || used_cols.empty() || used_cols.size() == child_column_cnt) {
        return optimized_plan;
      }
      bool is_prefix = true;
      for (size_t i = 0; i < used_cols.size(); i++) {
        if (used_cols[i] != i) {
          is_prefix = false;
          break;
        }
      }
      if (!is_prefix) {
        return optimized_plan;
      }

      // 3.4 Build the pruned schema: keep only the used columns, in the same
      //     relative order as in the original schema.
      std::vector<Column> new_columns;
      new_columns.reserve(used_cols.size());
      for (uint32_t col_idx : used_cols) {
        new_columns.emplace_back(child_schema.GetColumn(col_idx));
      }
      auto pruned_schema = std::make_shared<Schema>(new_columns);

      // 3.5 Remap the projection expressions onto the compacted indices and
      //     rebuild the SeqScan with the pruned output schema. The projection's
      //     own output schema is unchanged: the expressions evaluate to the
      //     same values (same return types), just read from the pruned scan.
      std::unordered_map<uint32_t, uint32_t> old_to_new;
      for (size_t i = 0; i < used_cols.size(); i++) {
        old_to_new[used_cols[i]] = static_cast<uint32_t>(i);
      }
      std::vector<AbstractExpressionRef> new_expressions;
      new_expressions.reserve(projection_plan.GetExpressions().size());
      for (const auto &expr : projection_plan.GetExpressions()) {
        const auto *col_expr = dynamic_cast<const ColumnValueExpression *>(expr.get());
        new_expressions.emplace_back(std::make_shared<ColumnValueExpression>(0, old_to_new[col_expr->GetColIdx()], col_expr->GetReturnType()));
      }

      auto pruned_scan = std::make_shared<SeqScanPlanNode>(pruned_schema, seq_scan_plan.table_oid_,seq_scan_plan.table_name_, nullptr);
      return std::make_shared<ProjectionPlanNode>(projection_plan.output_schema_, std::move(new_expressions),std::move(pruned_scan));
    }
  }

  // 4. Anything else passes through untouched.
  return optimized_plan;
}

}  // namespace bustub
