//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// nlj_as_hash_join.cpp
//
// Identification: src/optimizer/nlj_as_hash_join.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/config.h"
#include "common/exception.h"
#include "common/macros.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/plans/abstract_plan.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/hash_join_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "execution/plans/projection_plan.h"
#include "optimizer/optimizer.h"
#include "type/type_id.h"

namespace bustub {

namespace {

enum class PredicateSide : uint8_t { NONE = 0, LEFT = 1, RIGHT = 2, BOTH = 3 };

auto OrSide(PredicateSide lhs, PredicateSide rhs) -> PredicateSide {
  return static_cast<PredicateSide>(static_cast<uint8_t>(lhs) | static_cast<uint8_t>(rhs));
}

auto GetPredicateSide(const AbstractExpressionRef &expr) -> PredicateSide {
  if (const auto *column = dynamic_cast<const ColumnValueExpression *>(expr.get()); column != nullptr) {
    return column->GetTupleIdx() == 0 ? PredicateSide::LEFT : PredicateSide::RIGHT;
  }
  auto side = PredicateSide::NONE;
  for (const auto &child : expr->GetChildren()) {
    side = OrSide(side, GetPredicateSide(child));
  }
  return side;
}

auto ContainsOr(const AbstractExpressionRef &expr) -> bool {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(expr.get()); logic != nullptr) {
    if (logic->logic_type_ == LogicType::Or) {
      return true;
    }
  }
  for (const auto &child : expr->GetChildren()) {
    if (ContainsOr(child)) {
      return true;
    }
  }
  return false;
}

void FlattenConjunctions(const AbstractExpressionRef &expr, std::vector<AbstractExpressionRef> *terms) {
  if (const auto *logic = dynamic_cast<const LogicExpression *>(expr.get()); logic != nullptr && logic->logic_type_ == LogicType::And) {
    FlattenConjunctions(logic->GetChildAt(0), terms);
    FlattenConjunctions(logic->GetChildAt(1), terms);
    return;
  }
  terms->emplace_back(expr);
}

auto CombineConjunctions(const std::vector<AbstractExpressionRef> &terms) -> AbstractExpressionRef {
  BUSTUB_ENSURE(!terms.empty(), "cannot combine an empty predicate list");
  auto result = terms.front();
  for (size_t i = 1; i < terms.size(); i++) {
    result = std::make_shared<LogicExpression>(std::move(result), terms[i], LogicType::And);
  }
  return result;
}

auto RewriteForCombinedSchema(const AbstractExpressionRef &expr, size_t left_column_count) -> AbstractExpressionRef {
  std::vector<AbstractExpressionRef> children;
  children.reserve(expr->GetChildren().size());
  for (const auto &child : expr->GetChildren()) {
    children.emplace_back(RewriteForCombinedSchema(child, left_column_count));
  }
  if (const auto *column = dynamic_cast<const ColumnValueExpression *>(expr.get()); column != nullptr) {
    const auto col_idx = column->GetTupleIdx() == 0 ? column->GetColIdx() :left_column_count + column->GetColIdx();
    return std::make_shared<ColumnValueExpression>(0, col_idx, column->GetReturnType());
  }
  return expr->CloneWithChildren(std::move(children));
}

auto RewriteForChildSchema(const AbstractExpressionRef &expr, const AbstractPlanNodeRef &child, bool is_left_child)
    -> AbstractExpressionRef {
  std::vector<AbstractExpressionRef> children;
  children.reserve(expr->GetChildren().size());
  for (const auto &subexpr : expr->GetChildren()) {
    children.emplace_back(RewriteForChildSchema(subexpr, child, is_left_child));
  }
  if (const auto *column = dynamic_cast<const ColumnValueExpression *>(expr.get()); column != nullptr) {
    if (!is_left_child || child->GetChildren().size() != 2) {
      return std::make_shared<ColumnValueExpression>(0, column->GetColIdx(), column->GetReturnType());
    }
    const auto left_column_count = child->GetChildAt(0)->OutputSchema().GetColumnCount();
    if (column->GetColIdx() < left_column_count) {
      return std::make_shared<ColumnValueExpression>(0, column->GetColIdx(), column->GetReturnType());
    }
    return std::make_shared<ColumnValueExpression>(1, column->GetColIdx() - left_column_count,column->GetReturnType());
  }
  return expr->CloneWithChildren(std::move(children));
}

auto AddPredicateToChild(const AbstractPlanNodeRef &child, const std::vector<AbstractExpressionRef> &terms,bool is_left_child) -> AbstractPlanNodeRef {
  if (terms.empty()) {
    return child;
  }
  auto predicate = RewriteForChildSchema(CombineConjunctions(terms), child, is_left_child);
  if (child->GetType() == PlanType::NestedLoopJoin) {
    const auto &child_nlj = dynamic_cast<const NestedLoopJoinPlanNode &>(*child);
    const auto *constant_predicate = child_nlj.Predicate() == nullptr ? nullptr: dynamic_cast<const ConstantValueExpression *>(child_nlj.Predicate().get());
    if (constant_predicate != nullptr && !constant_predicate->val_.IsNull() && constant_predicate->val_.GetAs<bool>()) {
      return std::make_shared<NestedLoopJoinPlanNode>(child->output_schema_, child_nlj.GetLeftPlan(),child_nlj.GetRightPlan(), std::move(predicate),child_nlj.GetJoinType());
    }
  }
  return std::make_shared<FilterPlanNode>(child->output_schema_, std::move(predicate), child);
}

auto ExtractCrossEquality(const AbstractExpressionRef &expr) -> std::optional<std::pair<AbstractExpressionRef, AbstractExpressionRef>> {
  const auto *comparison = dynamic_cast<const ComparisonExpression *>(expr.get());
  if (comparison == nullptr || comparison->comp_type_ != ComparisonType::Equal) {
    return std::nullopt;
  }
  const auto *lhs = dynamic_cast<const ColumnValueExpression *>(comparison->GetChildAt(0).get());
  const auto *rhs = dynamic_cast<const ColumnValueExpression *>(comparison->GetChildAt(1).get());
  if (lhs == nullptr || rhs == nullptr || lhs->GetTupleIdx() == rhs->GetTupleIdx()) {
    return std::nullopt;
  }
  if (lhs->GetTupleIdx() == 0 && rhs->GetTupleIdx() == 1) {
    return std::make_pair(comparison->GetChildAt(0), comparison->GetChildAt(1));
  }
  return std::make_pair(comparison->GetChildAt(1), comparison->GetChildAt(0));
}

/** 基数相差多少倍才值得为 hash join 换一次 build 侧（避免在规模相近时反复折腾）。 */
constexpr size_t kBuildSideSwapRatio = 8;

}  // namespace

/**
 * @brief optimize nested loop join into hash join.
 * In the starter code, we will check NLJs with exactly one equal condition. You can further support optimizing joins
 * with multiple eq conditions.
 */
auto Optimizer::OptimizeNLJAsHashJoin(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeNLJAsHashJoin(child));
  }
  auto optimized_plan = plan->CloneWithChildren(std::move(children));
  if (optimized_plan->GetType() != PlanType::NestedLoopJoin) {
    return optimized_plan;
  }

  const auto &nlj = dynamic_cast<const NestedLoopJoinPlanNode &>(*optimized_plan);
  if (nlj.Predicate() == nullptr || ContainsOr(nlj.Predicate())) {
    return optimized_plan;
  }

  std::vector<AbstractExpressionRef> terms;
  FlattenConjunctions(nlj.Predicate(), &terms);
  std::vector<AbstractExpressionRef> left_terms;
  std::vector<AbstractExpressionRef> right_terms;
  std::vector<AbstractExpressionRef> residual_terms;
  std::vector<AbstractExpressionRef> left_keys;
  std::vector<AbstractExpressionRef> right_keys;

  for (const auto &term : terms) {
    const auto side = GetPredicateSide(term);
    if (side == PredicateSide::LEFT) {
      left_terms.emplace_back(term);
      continue;
    }
    if (side == PredicateSide::RIGHT) {
      right_terms.emplace_back(term);
      continue;
    }
    if (side == PredicateSide::BOTH) {
      if (auto equality = ExtractCrossEquality(term); equality.has_value()) {
        left_keys.emplace_back(std::move(equality->first));
        right_keys.emplace_back(std::move(equality->second));
      } else {
        residual_terms.emplace_back(term);
      }
      continue;
    }
    residual_terms.emplace_back(term);
  }

  if (left_keys.empty()) {
    return optimized_plan;
  }

  auto left_plan = AddPredicateToChild(nlj.GetLeftPlan(), left_terms, true);
  auto right_plan = AddPredicateToChild(nlj.GetRightPlan(), right_terms, false);
  left_plan = OptimizeNLJAsHashJoin(left_plan);
  right_plan = OptimizeNLJAsHashJoin(right_plan);

  // ── 统计驱动的 build 侧选择 ────────────────────────────────────────────────
  // `HashJoinExecutor::Init` 会把**右孩子整体物化**成哈希表（用右孩子的 join key 建表），
  // 所以当右孩子基数远大于左孩子时，应该交换两侧、把哈希表建在小表上。
  // 行数估计来自 `Catalog` 中由写入路径实时维护的 `TableStatistics`
  // （行数来自插入计数，distinct 来自 P0 的 HyperLogLog）——这是 P0 结构在引擎里的落地点之一。
  //
  // 两个限制条件：
  //   * 只对 INNER join 换边：outer join 换边会改变语义（NULL 填充的一侧会变）；
  //   * 只在没有残余谓词时换边：残余谓词是按"左列 ++ 右列"的列序改写的，
  //     换边后需要额外重写，这里不引入这个复杂度。
  if (enable_statistics && residual_terms.empty() && nlj.GetJoinType() == JoinType::INNER) {
    const auto left_rows = EstimatedPlanCardinality(left_plan);
    const auto right_rows = EstimatedPlanCardinality(right_plan);
    if (left_rows.has_value() && right_rows.has_value() && *left_rows > 0 &&
        *right_rows > *left_rows * kBuildSideSwapRatio) {
      // 新左 = 旧右，新右 = 旧左。join key 表达式是按各自孩子的 schema 求值的
      // （见 HashJoinExecutor::BuildHashKey），列下标相对各自 schema 不变，因此只需对调两个向量。
      std::vector<Column> swapped_columns;
      for (const auto &col : right_plan->OutputSchema().GetColumns()) {
        swapped_columns.emplace_back(col);
      }
      for (const auto &col : left_plan->OutputSchema().GetColumns()) {
        swapped_columns.emplace_back(col);
      }
      auto swapped_schema = std::make_shared<Schema>(swapped_columns);

      auto swapped_join = std::make_shared<HashJoinPlanNode>(swapped_schema, right_plan, left_plan,std::move(right_keys), std::move(left_keys),nlj.GetJoinType());
      // 再用一层投影把列序还原成原来的"旧左 ++ 旧右"，
      // 这样上层的列引用、结果列名、EXPLAIN 输出都完全不变。
      const auto left_cols = left_plan->OutputSchema().GetColumnCount();
      const auto right_cols = right_plan->OutputSchema().GetColumnCount();
      const auto target_cols = nlj.output_schema_->GetColumnCount();
      std::vector<AbstractExpressionRef> remap;
      remap.reserve(target_cols);
      for (uint32_t i = 0; i < target_cols; i++) {
        // 目标列 i：来自旧左的列在新（右）孩子里，来自旧右的列在新（左）孩子里。
        // 第 3 个参数用目标 schema 的列定义（类型/VARCHAR 长度都一致）。
        const auto src_col = i < left_cols ? right_cols + i : i - left_cols;
        remap.emplace_back(std::make_shared<ColumnValueExpression>(0, src_col, nlj.output_schema_->GetColumn(i)));
      }
      return std::make_shared<ProjectionPlanNode>(nlj.output_schema_, std::move(remap), std::move(swapped_join));
    }
  }

  auto hash_join = std::make_shared<HashJoinPlanNode>(nlj.output_schema_, left_plan, right_plan,std::move(left_keys), std::move(right_keys), nlj.GetJoinType());
  if (residual_terms.empty()) {
    return hash_join;
  }

  auto residual = RewriteForCombinedSchema(CombineConjunctions(residual_terms),left_plan->OutputSchema().GetColumnCount());
  return std::make_shared<FilterPlanNode>(nlj.output_schema_, std::move(residual), std::move(hash_join));
}

}  // namespace bustub
