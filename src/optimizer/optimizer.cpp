//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// optimizer.cpp
//
// Identification: src/optimizer/optimizer.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "optimizer/optimizer.h"
#include <algorithm>
#include <optional>
#include "catalog/catalog.h"
#include "catalog/table_statistics.h"
#include "common/util/string_util.h"
#include "execution/executors/mock_scan_executor.h"
#include "execution/plans/abstract_plan.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/index_scan_plan.h"
#include "execution/plans/limit_plan.h"
#include "execution/plans/mock_scan_plan.h"
#include "execution/plans/projection_plan.h"
#include "execution/plans/seq_scan_plan.h"
#include "execution/plans/values_plan.h"

namespace bustub {

namespace {

/** 过滤/等值连接的默认选择率。没有列级直方图时，这是一个保守的通用假设。 */
constexpr double DEFAULT_FILTER_SELECTIVITY = 0.5;

/** 估不到基数时返回的最小值（避免把计划算成 0 行）。 */
constexpr size_t MIN_ESTIMATED_ROWS = 1;

}  // namespace

auto Optimizer::Optimize(const AbstractPlanNodeRef &plan) -> AbstractPlanNodeRef {
  if (force_starter_rule_) {
    // Use starter rules when `force_starter_rule_` is set to true.
    auto p = plan;
    p = OptimizeMergeProjection(p);
    p = OptimizeMergeFilterNLJ(p);
    p = OptimizeNLJAsIndexJoin(p);
    p = OptimizeOrderByAsIndexScan(p);
    p = OptimizeMergeFilterScan(p);
    p = OptimizeSeqScanAsIndexScan(p);
    return p;
  }
  // By default, use user-defined rules.
  return OptimizeCustom(plan);
}

/**
 * @brief 估算一张表的行数。
 *
 * **本函数现在消费 `Catalog` 里由写入路径实时维护的真实统计**（见 `catalog/table_statistics.h`，
 * 行数来自每次物理插入的计数，distinct 估计来自 P0 的 HyperLogLog），
 * 只有当表不存在或统计被关闭（`enable_statistics == false`）时，
 * 才回退到"按表名后缀猜"的旧启发式，以保持兼容。
 *
 * @param table_name 表名
 * @return 行数估计；完全无法估计时返回 std::nullopt
 */
auto Optimizer::EstimatedCardinality(const std::string &table_name) -> std::optional<size_t> {
  // ① 首选：读取真实统计
  const auto table_info = catalog_.GetTable(table_name);
  if (table_info != nullptr && table_info->statistics_ != nullptr) {
    const auto row_count = table_info->statistics_->GetRowCount();
    if (row_count > 0) {
      return std::make_optional(row_count);
    }
    // 统计对象存在但表是空的：这是可靠信息，直接返回 0（交给调用方决定怎么用）
    return std::make_optional(static_cast<size_t>(0));
  }

  // ② 回退：没有统计时按表名后缀猜（旧行为，例如 `__mock_t5_1m`）
  if (StringUtil::EndsWith(table_name, "_1m")) {
    return std::make_optional(1000000);
  }
  if (StringUtil::EndsWith(table_name, "_100k")) {
    return std::make_optional(100000);
  }
  if (StringUtil::EndsWith(table_name, "_50k")) {
    return std::make_optional(50000);
  }
  if (StringUtil::EndsWith(table_name, "_10k")) {
    return std::make_optional(10000);
  }
  if (StringUtil::EndsWith(table_name, "_1k")) {
    return std::make_optional(1000);
  }
  if (StringUtil::EndsWith(table_name, "_100")) {
    return std::make_optional(100);
  }
  return std::nullopt;
}

/**
 * @brief 估算某一列上不同值的个数（distinct），直接来自该列 HyperLogLog 的估计。
 *
 * 这是 P0 的 HLL 在引擎里的第二处用途：选择率估计（`distinct` 越小，等值谓词越有选择性）。
 */
auto Optimizer::EstimatedDistinctCount(const std::string &table_name, size_t col_idx) -> std::optional<size_t> {
  const auto table_info = catalog_.GetTable(table_name);
  if (table_info == nullptr || table_info->statistics_ == nullptr) {
    return std::nullopt;
  }
  auto *column = table_info->statistics_->GetColumn(col_idx);
  if (column == nullptr) {
    return std::nullopt;
  }
  return std::make_optional(column->GetDistinctCount());
}

/**
 * @brief 沿计划树向下估算"这个子树会产出多少行"。
 *
 * 主要用途是决定 join 的 build 侧：`HashJoinExecutor` 会把**右孩子整体物化**成哈希表，
 * 所以右孩子基数远大于左孩子时应该交换两侧。Base table 的基数来自真实统计，
 * 中间节点按选择率折算（Filter 0.5、Limit 取 min、Join 取等值选择率）。
 */
auto Optimizer::EstimatedPlanCardinality(const AbstractPlanNodeRef &plan) -> std::optional<size_t> {
  if (plan == nullptr) {
    return std::nullopt;
  }
  switch (plan->GetType()) {
    case PlanType::SeqScan: {
      const auto &scan = dynamic_cast<const SeqScanPlanNode &>(*plan);
      auto rows = EstimatedCardinality(scan.table_name_);
      if (!rows.has_value()) {
        return std::nullopt;
      }
      if (scan.filter_predicate_ != nullptr) {
        rows = std::make_optional(static_cast<size_t>(std::max<double>(MIN_ESTIMATED_ROWS, static_cast<double>(*rows) * DEFAULT_FILTER_SELECTIVITY)));
      }
      return rows;
    }
    case PlanType::IndexScan: {
      const auto &scan = dynamic_cast<const IndexScanPlanNode &>(*plan);
      const auto index_info = catalog_.GetIndex(scan.GetIndexOid());
      if (index_info == nullptr) {
        return std::nullopt;
      }
      auto rows = EstimatedCardinality(index_info->table_name_);
      if (!rows.has_value()) {
        return std::nullopt;
      }
      // 索引扫描通常带等值/范围条件，按 0.1 折算
      return std::make_optional(static_cast<size_t>(std::max<double>(MIN_ESTIMATED_ROWS, static_cast<double>(*rows) * 0.1)));
    }
    case PlanType::MockScan: {
      // mock 表（`__mock_*`）的数据由 `MockScanExecutor` 在运行时现场生成，表堆是空的，
      // 因此它的基数必须问 executor，而不是读 `TableStatistics`（否则会被算成 0 行）。
      // 大量 SLT 与 leaderboard 用例用的就是 mock 表。
      const auto &mock_scan = dynamic_cast<const MockScanPlanNode &>(*plan);
      const auto mock_rows = GetSizeOf(&mock_scan);
      if (mock_rows > 0) {
        return std::make_optional(mock_rows);
      }
      return EstimatedCardinality(mock_scan.GetTable());
    }
    case PlanType::Values: {
      const auto &values = dynamic_cast<const ValuesPlanNode &>(*plan);
      return std::make_optional(values.GetValues().size());
    }
    case PlanType::Projection: {
      return EstimatedPlanCardinality(plan->GetChildAt(0));
    }
    case PlanType::Filter: {
      auto child = EstimatedPlanCardinality(plan->GetChildAt(0));
      if (!child.has_value()) {
        return std::nullopt;
      }
      return std::make_optional(static_cast<size_t>( std::max<double>(MIN_ESTIMATED_ROWS, static_cast<double>(*child) * DEFAULT_FILTER_SELECTIVITY)));
    }
    case PlanType::Limit: {
      const auto &limit = dynamic_cast<const LimitPlanNode &>(*plan);
      auto child = EstimatedPlanCardinality(plan->GetChildAt(0));
      if (!child.has_value()) {
        return std::nullopt;
      }
      return std::make_optional(std::min<size_t>(limit.GetLimit(), *child));
    }
    default:
      return std::nullopt;
  }
}

}  // namespace bustub
