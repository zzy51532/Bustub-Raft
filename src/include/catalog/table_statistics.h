//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// table_statistics.h
//
// Identification: src/include/catalog/table_statistics.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "catalog/schema.h"
#include "fmt/format.h"
#include "primer/hyperloglog.h"
#include "storage/table/tuple.h"
#include "type/type_id.h"
#include "type/value.h"

namespace bustub {

/**
 * @brief 单列的统计信息。
 *
 * 这一层是 P0 的 HyperLogLog 在数据库引擎里的真正落地点：
 * HLL 用"分桶取最大前导零 + 调和平均"在 O(桶数) 内存里估计 distinct 值个数，
 * 优化器拿它做选择率估计（本文只把行数用于代价模型，distinct 作为可选能力保留）。
 *
 * 数值列（TINYINT/SMALLINT/INTEGER/BIGINT/BOOLEAN）走 int64 的 HLL；
 * 其余可打印类型（VARCHAR/TIMESTAMP/DECIMAL）走字符串 HLL，且按需惰性创建。
 */
class ColumnStatistics {
 public:
  /** 桶数 = 2^n_bits；10 位桶 ≈ 1024 个计数器（8 KB），标准误差 ~3.2%。 */
  static constexpr int16_t DEFAULT_HLL_BITS = 10;

  explicit ColumnStatistics(int16_t n_bits = DEFAULT_HLL_BITS)
      : n_bits_(n_bits), numeric_hll_(std::make_unique<HyperLogLog<int64_t>>(n_bits)) {}

  ColumnStatistics(const ColumnStatistics &) = delete;
  auto operator=(const ColumnStatistics &) -> ColumnStatistics & = delete;
  ColumnStatistics(ColumnStatistics &&) = delete;
  auto operator=(ColumnStatistics &&) -> ColumnStatistics & = delete;

  ~ColumnStatistics() = default;

  /** 记录一个数值（NULL 不计入非空计数）。 */
  void AddNumeric(int64_t value) {
    non_null_count_.fetch_add(1, std::memory_order_relaxed);
    numeric_count_.fetch_add(1, std::memory_order_relaxed);
    numeric_hll_->AddElem(value);
  }

  /** 记录一个字符串值（用于 VARCHAR / TIMESTAMP / DECIMAL 等）。 */
  void AddString(const std::string &value) {
    non_null_count_.fetch_add(1, std::memory_order_relaxed);
    string_count_.fetch_add(1, std::memory_order_relaxed);
    if (string_hll_ == nullptr) {
      string_hll_ = std::make_unique<HyperLogLog<std::string>>(n_bits_);
    }
    string_hll_->AddElem(value);
  }

  void AddNull() { null_count_.fetch_add(1, std::memory_order_relaxed); }

  /**
   * @return distinct 值个数的 HLL 估计（数值与字符串两类分别估计后相加）。
   *
   * 注意：基础 HLL 公式对**空集合**会返回 `α·m`（m = 桶数，n_bits=10 时约 813），
   * 那是个伪影而不是估计值，所以这里按"真正喂过值的桶"来算，空的一侧直接记 0。
   */
  auto GetDistinctCount() -> size_t {
    size_t total = 0;
    if (numeric_count_.load(std::memory_order_relaxed) > 0) {
      numeric_hll_->ComputeCardinality();
      total += numeric_hll_->GetCardinality();
    }
    if (string_hll_ != nullptr && string_count_.load(std::memory_order_relaxed) > 0) {
      string_hll_->ComputeCardinality();
      total += string_hll_->GetCardinality();
    }
    return total;
  }

  auto GetNonNullCount() const -> size_t { return non_null_count_.load(std::memory_order_relaxed); }
  auto GetNullCount() const -> size_t { return null_count_.load(std::memory_order_relaxed); }

 private:
  int16_t n_bits_;
  std::unique_ptr<HyperLogLog<int64_t>> numeric_hll_;
  std::unique_ptr<HyperLogLog<std::string>> string_hll_{nullptr};
  std::atomic<size_t> numeric_count_{0};
  std::atomic<size_t> string_count_{0};
  std::atomic<size_t> non_null_count_{0};
  std::atomic<size_t> null_count_{0};
};

/**
 * @brief 一张表的统计信息：精确行数 + 每列的 distinct 估计。
 *
 * 维护方式与真实系统一致：**写入时顺带更新**（不做全表扫描），
 * 因此 `__mock_t5_1m` 这类百万行表也能在毫秒级维护出统计，
 * 不需要像 "ANALYZE" 那样扫表。
 *
 * 已知取舍（写在类型注释里而不是藏着）：
 * - 只统计**物理插入**，删除不回退行数（代价模型允许高估，与多数系统的 stale stats 一致）；
 * - 更新不改变行数，也不重算被覆盖列的 distinct（HLL 不可减）。
 */
class TableStatistics {
 public:
  explicit TableStatistics(const Schema &schema, int16_t n_bits = ColumnStatistics::DEFAULT_HLL_BITS)
      : schema_(schema) {
    const auto &columns = schema_.GetColumns();
    column_types_.reserve(columns.size());
    numeric_columns_.reserve(columns.size());
    columns_.reserve(columns.size());
    for (const auto &col : columns) {
      column_types_.push_back(col.GetType());
      numeric_columns_.push_back(IsNumeric(col.GetType()));
      columns_.push_back(std::make_unique<ColumnStatistics>(n_bits));
    }
  }

  TableStatistics(const TableStatistics &) = delete;
  auto operator=(const TableStatistics &) -> TableStatistics & = delete;
  ~TableStatistics() = default;

  /** 记录一次物理插入：行数 +1，并把它喂给每一列的 HLL。线程安全。 */
  void OnTupleInserted(const Tuple &tuple) {
    row_count_.fetch_add(1, std::memory_order_relaxed);
    for (size_t i = 0; i < columns_.size(); i++) {
      const auto value = tuple.GetValue(&schema_, static_cast<uint32_t>(i));
      if (value.IsNull()) {
        columns_[i]->AddNull();
        continue;
      }
      if (numeric_columns_[i]) {
        columns_[i]->AddNumeric(AsNumeric(value, column_types_[i]));
      } else if (column_types_[i] == TypeId::VARCHAR || column_types_[i] == TypeId::TIMESTAMP ||
                 column_types_[i] == TypeId::DECIMAL) {
        columns_[i]->AddString(value.ToString());
      }
      // VECTOR 等其它类型暂不统计（ToString 代价过高）
    }
  }

  /** @return 已插入的行数（删除不回退，见类型注释）。 */
  auto GetRowCount() const -> size_t { return row_count_.load(std::memory_order_relaxed); }

  auto GetColumnCount() const -> size_t { return columns_.size(); }

  auto GetColumn(size_t col_idx) -> ColumnStatistics * {
    return col_idx < columns_.size() ? columns_[col_idx].get() : nullptr;
  }

  /** @return 形如 `rows=4, cols=[distinct=4 null=0, ...]` 的可读描述。 */
  auto ToString() -> std::string {
    std::string result = fmt::format("rows={}", GetRowCount());
    for (size_t i = 0; i < columns_.size(); i++) {
      result += fmt::format(", col{}[distinct={} null={}]", i, columns_[i]->GetDistinctCount(),
                            columns_[i]->GetNullCount());
    }
    return result;
  }

 private:
  static auto IsNumeric(TypeId type) -> bool {
    switch (type) {
      case TypeId::TINYINT:
      case TypeId::SMALLINT:
      case TypeId::INTEGER:
      case TypeId::BIGINT:
      case TypeId::BOOLEAN:
        return true;
      default:
        return false;
    }
  }

  static auto AsNumeric(const Value &value, TypeId type) -> int64_t {
    switch (type) {
      case TypeId::TINYINT:
        return static_cast<int64_t>(value.GetAs<int8_t>());
      case TypeId::SMALLINT:
        return static_cast<int64_t>(value.GetAs<int16_t>());
      case TypeId::INTEGER:
        return static_cast<int64_t>(value.GetAs<int32_t>());
      case TypeId::BIGINT:
        return value.GetAs<int64_t>();
      case TypeId::BOOLEAN:
        return value.GetAs<bool>() ? 1 : 0;
      default:
        return 0;
    }
  }

  Schema schema_;  // 自持一份副本，避免依赖 TableInfo 的生命周期
  std::vector<TypeId> column_types_;
  std::vector<bool> numeric_columns_;
  std::atomic<size_t> row_count_{0};
  std::vector<std::unique_ptr<ColumnStatistics>> columns_;
};

}  // namespace bustub
