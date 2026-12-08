//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// seqscan_as_indexscan.cpp
//
// Identification: src/optimizer/seqscan_as_indexscan.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "optimizer/optimizer.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "execution/expressions/column_value_expression.h"
#include "execution/expressions/comparison_expression.h"
#include "execution/expressions/constant_value_expression.h"
#include "execution/expressions/logic_expression.h"
#include "execution/plans/index_scan_plan.h"
#include "execution/plans/seq_scan_plan.h"

namespace bustub {

namespace {

struct IndexPredicateCandidate {
  std::vector<std::pair<uint32_t, AbstractExpressionRef>> equalities;
};

auto ExtractEquality(const AbstractExpressionRef &expr) -> std::optional<IndexPredicateCandidate> {
  const auto *comparison = dynamic_cast<const ComparisonExpression *>(expr.get());
  if (comparison == nullptr || comparison->comp_type_ != ComparisonType::Equal) {
    return std::nullopt;
  }

  const auto *left_column = dynamic_cast<const ColumnValueExpression *>(comparison->GetChildAt(0).get());
  const auto *right_constant = dynamic_cast<const ConstantValueExpression *>(comparison->GetChildAt(1).get());
  if (left_column != nullptr && right_constant != nullptr && left_column->GetTupleIdx() == 0) {
    return IndexPredicateCandidate{{{left_column->GetColIdx(), comparison->GetChildAt(1)}}};
  }

  const auto *right_column = dynamic_cast<const ColumnValueExpression *>(comparison->GetChildAt(1).get());
  const auto *left_constant = dynamic_cast<const ConstantValueExpression *>(comparison->GetChildAt(0).get());
  if (right_column != nullptr && left_constant != nullptr && right_column->GetTupleIdx() == 0) {
    return IndexPredicateCandidate{{{right_column->GetColIdx(), comparison->GetChildAt(0)}}};
  }
  return std::nullopt;
}

// An OR can use an index only when every disjunct is an equality on the same
// indexed column. For an AND, one safe equality is enough; the original
// predicate remains attached to the index scan as a residual filter.
auto ExtractIndexCandidate(const AbstractExpressionRef &expr) -> std::optional<IndexPredicateCandidate> {
  if (auto equality = ExtractEquality(expr); equality.has_value()) {
    return equality;
  }

  const auto *logic = dynamic_cast<const LogicExpression *>(expr.get());
  if (logic == nullptr) {
    return std::nullopt;
  }

  auto left = ExtractIndexCandidate(logic->GetChildAt(0));
  auto right = ExtractIndexCandidate(logic->GetChildAt(1));
  if (logic->logic_type_ == LogicType::Or) {
    if (!left.has_value() || !right.has_value() || left->equalities.empty() || right->equalities.empty()) {
      return std::nullopt;
    }
    const auto column_idx = left->equalities.front().first;
    for (const auto &[idx, expr_ref] : left->equalities) {
      if (idx != column_idx) {
        return std::nullopt;
      }
    }
    for (const auto &[idx, expr_ref] : right->equalities) {
      if (idx != column_idx) {
        return std::nullopt;
      }
    }
    left->equalities.insert(left->equalities.end(), right->equalities.begin(), right->equalities.end());
    return left;
  }
  if (left.has_value()) {
    if (right.has_value()) {
      left->equalities.insert(left->equalities.end(), right->equalities.begin(), right->equalities.end());
    }
    return left;
  }
  return right;
}

}  // namespace

/**
 * @brief Optimizes seq scan as index scan if there's an index on a table
 */
auto Optimizer::OptimizeSeqScanAsIndexScan(const bustub::AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  std::vector<AbstractPlanNodeRef> children;
  children.reserve(plan->GetChildren().size());
  for (const auto &child : plan->GetChildren()) {
    children.emplace_back(OptimizeSeqScanAsIndexScan(child));
  }
  auto optimized_plan = plan->CloneWithChildren(std::move(children));

  if (optimized_plan->GetType() != PlanType::SeqScan) {
    return optimized_plan;
  }
  const auto &seq_scan = dynamic_cast<const SeqScanPlanNode &>(*optimized_plan);
  if (seq_scan.filter_predicate_ == nullptr) {
    return optimized_plan;
  }

  auto candidate = ExtractIndexCandidate(seq_scan.filter_predicate_);
  if (!candidate.has_value() || candidate->equalities.empty()) {
    return optimized_plan;
  }

  const auto table_info = catalog_.GetTable(seq_scan.GetTableOid());
  if (table_info == nullptr) {
    return optimized_plan;
  }

  // 谓词里的等值条件是否全部落在同一列上（形如 `c = 1` 或 `c = 1 or c = 2`）。
  //
  // 只有"同一列的等值（组）"才允许用**单列索引**——那是一次真正的点查。
  // 一旦等值条件跨了多列（形如 `a = 1 and b = 2`），任何单列索引都必然留下残余谓词，
  // 用索引反而要先扫一遍索引再回表再过滤，代价不低于顺序扫描，因此只允许
  // "复合索引 + 前缀匹配"这一种情况。这与 2023 秋季版参考实现的注释一致：
  //   "如果 filter_pre 是一个逻辑谓词 例如 v1 = 1 AND v2 = 2, 则直接返回,
  //    因为 bustub 的索引都是单列的, 两者不可能匹配"
  const uint32_t first_column = candidate->equalities.front().first;
  const bool single_column_predicate =std::all_of(candidate->equalities.begin(), candidate->equalities.end(), [first_column](const auto &equality) { return equality.first == first_column; });

  for (const auto &index_info : catalog_.GetTableIndexes(table_info->name_)) {
    const auto &key_attrs = index_info->index_->GetKeyAttrs();
    if (key_attrs.empty()) {
      continue;
    }
    if (key_attrs.size() == 1 && !single_column_predicate) {
      continue;  // 单列索引 + 多列等值谓词 → 不值得用索引
    }

    // 索引的第一个键列必须被等值条件约束，否则根本无法定位到桶/子树
    const bool leading_column_constrained =std::any_of(candidate->equalities.begin(), candidate->equalities.end(),[&key_attrs](const auto &equality) { return equality.first == key_attrs[0]; });
    if (!leading_column_constrained) {
      continue;
    }

    // 逐列收集能覆盖的索引键前缀
    std::vector<AbstractExpressionRef> pred_keys;
    bool fully_covered = true;
    for (const auto key_attr : key_attrs) {
      std::vector<AbstractExpressionRef> matching_keys;
      for (const auto &[column_idx, key_expr] : candidate->equalities) {
        if (column_idx == key_attr) {
          matching_keys.emplace_back(key_expr);
        }
      }
      if (matching_keys.empty()) {
        // 前缀在此中断。本仓库的公开 Index API 没有"部分复合键的范围扫描"，
        // 因此退化为"整棵索引扫描 + 残余谓词"，由执行器保证结果正确。
        fully_covered = false;
        break;
      }
      pred_keys.insert(pred_keys.end(), matching_keys.begin(), matching_keys.end());
    }
    if (!fully_covered) {
      pred_keys.clear();
    }
    return std::make_shared<IndexScanPlanNode>(seq_scan.output_schema_, seq_scan.GetTableOid(),index_info->index_oid_, seq_scan.filter_predicate_,std::move(pred_keys));
  }
  return optimized_plan;
}

}  // namespace bustub
