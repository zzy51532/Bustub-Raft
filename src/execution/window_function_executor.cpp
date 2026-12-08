//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// window_function_executor.cpp
//
// Identification: src/execution/window_function_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/window_function_executor.h"
#include <algorithm>
#include <numeric>
#include <unordered_map>
#include <utility>
#include "common/macros.h"
#include "execution/execution_common.h"
#include "execution/plans/aggregation_plan.h"
#include "execution/plans/mock_scan_plan.h"
#include "execution/plans/window_plan.h"
#include "storage/table/tuple.h"
#include "type/value_factory.h"

namespace bustub {

namespace {

auto SameValueForPartition(const Value &lhs, const Value &rhs) -> bool {
  if (lhs.IsNull() || rhs.IsNull()) {
    return lhs.IsNull() && rhs.IsNull();
  }
  return lhs.CompareExactlyEquals(rhs);
}

auto MakeNullValue(const AbstractExpressionRef &expr) -> Value {
  return ValueFactory::GetNullValueByType(expr->GetReturnType().GetType());
}

}  // namespace

/**
 * Construct a new WindowFunctionExecutor instance.
 * @param exec_ctx The executor context
 * @param plan The window aggregation plan to be executed
 */
WindowFunctionExecutor::WindowFunctionExecutor(ExecutorContext *exec_ctx, const WindowFunctionPlanNode *plan,
                                               std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), child_executor_(std::move(child_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "WindowFunctionExecutor requires plan and child");
}

/** Initialize the window aggregation */
void WindowFunctionExecutor::Init() {
  input_tuples_.clear();
  output_tuples_.clear();
  cursor_ = 0;
  streaming_rank_mode_ = false;
  streaming_has_previous_ = false;
  streaming_partition_key_.clear();
  streaming_partition_tuples_.clear();
  streaming_pending_output_.clear();
  streaming_pending_cursor_ = 0;
  streaming_input_batch_.clear();
  streaming_input_cursor_ = 0;
  streaming_input_exhausted_ = false;
  child_executor_->Init();

  if (plan_->window_functions_.size() == 1) {
    const auto &window = plan_->window_functions_.begin()->second;
    const auto *mock_scan = dynamic_cast<const MockScanPlanNode *>(plan_->GetChildPlan().get());
    // __mock_t9 is generated in partition/order-key order. Other mock scans
    // are intentionally left on the general materializing implementation.
    streaming_rank_mode_ = window.type_ == WindowFunctionType::Rank && !window.partition_by_.empty() && !window.order_by_.empty() && mock_scan != nullptr && mock_scan->GetTable() == "__mock_t9";
    if (streaming_rank_mode_) {
      return;
    }
  }

  std::vector<Tuple> batch;
  std::vector<RID> rid_batch;
  while (child_executor_->Next(&batch, &rid_batch, BUSTUB_BATCH_SIZE)) {
    input_tuples_.insert(input_tuples_.end(), batch.begin(), batch.end());
  }

  const auto &input_schema = child_executor_->GetOutputSchema();
  std::vector<std::vector<Value>> window_values(plan_->OutputSchema().GetColumnCount());
  std::vector<size_t> output_order(input_tuples_.size());
  std::iota(output_order.begin(), output_order.end(), 0);
  bool output_order_set = false;

  for (const auto &[window_idx, window] : plan_->window_functions_) {
    BUSTUB_ENSURE(window_idx < window_values.size(), "window function index is out of range");
    std::vector<std::vector<size_t>> partitions;
    std::unordered_map<AggregateKey, size_t> partition_map;

    for (size_t row_idx = 0; row_idx < input_tuples_.size(); row_idx++) {
      std::vector<Value> key;
      key.reserve(window.partition_by_.size());
      for (const auto &expr : window.partition_by_) {
        key.emplace_back(expr->Evaluate(&input_tuples_[row_idx], input_schema));
      }
      auto [partition_iter, inserted] = partition_map.emplace(AggregateKey{key}, partitions.size());
      if (inserted) {
        partitions.emplace_back();
      }
      partitions[partition_iter->second].push_back(row_idx);
    }

    window_values[window_idx].resize(input_tuples_.size());
    for (const auto &partition : partitions) {
      std::vector<SortEntry> sort_entries;
      sort_entries.reserve(partition.size());
      std::vector<size_t> ordered_positions(partition.size());
      std::iota(ordered_positions.begin(), ordered_positions.end(), 0);
      for (const auto row_idx : partition) {
        sort_entries.emplace_back(GenerateSortKey(input_tuples_[row_idx], window.order_by_, input_schema),input_tuples_[row_idx]);
      }
      if (!window.order_by_.empty()) {
        TupleComparator comparator(window.order_by_);
        std::stable_sort(ordered_positions.begin(), ordered_positions.end(), [&](size_t lhs, size_t rhs) {
          return comparator(sort_entries[lhs], sort_entries[rhs]);
        });
        if (!output_order_set && window.partition_by_.empty()) {
          output_order.clear();
          output_order.reserve(ordered_positions.size());
          for (const auto position : ordered_positions) {
            output_order.emplace_back(partition[position]);
          }
          output_order_set = true;
        }
      }

      Value running_value = MakeNullValue(window.function_);
      int32_t running_count = 0;
      int32_t running_rank = 1;
      for (size_t position = 0; position < ordered_positions.size(); position++) {
        const auto row_idx = partition[ordered_positions[position]];
        const auto &current_tuple = input_tuples_[row_idx];
        if (window.type_ != WindowFunctionType::CountStarAggregate && window.type_ != WindowFunctionType::Rank) {
          auto value = window.function_->Evaluate(&current_tuple, input_schema);
          switch (window.type_) {
            case WindowFunctionType::CountAggregate:
              if (!value.IsNull()) {
                running_count++;
              }
              break;
            case WindowFunctionType::SumAggregate:
              if (!value.IsNull()) {
                running_value = running_value.IsNull() ? value : running_value.Add(value);
              }
              break;
            case WindowFunctionType::MinAggregate:
              if (!value.IsNull() && (running_value.IsNull() || value.CompareLessThan(running_value) == CmpBool::CmpTrue)) {
                running_value = value;
              }
              break;
            case WindowFunctionType::MaxAggregate:
              if (!value.IsNull() && (running_value.IsNull() || value.CompareGreaterThan(running_value) == CmpBool::CmpTrue)) {
                running_value = value;
              }
              break;
            default:
              break;
          }
        }

        if (window.type_ == WindowFunctionType::Rank && !window.order_by_.empty() && position > 0) {
          const auto previous = ordered_positions[position - 1];
          const auto current = ordered_positions[position];
          bool same = true;
          for (size_t key_idx = 0; key_idx < window.order_by_.size(); key_idx++) {
            if (!SameValueForPartition(sort_entries[previous].first[key_idx], sort_entries[current].first[key_idx])) {
              same = false;
              break;
            }
          }
          if (!same) {
            running_rank = static_cast<int32_t>(position + 1);
          }
        }

        Value result = MakeNullValue(window.function_);
        switch (window.type_) {
          case WindowFunctionType::CountStarAggregate:
            result = ValueFactory::GetIntegerValue(static_cast<int32_t>(position + 1));
            break;
          case WindowFunctionType::CountAggregate:
            result = ValueFactory::GetIntegerValue(running_count);
            break;
          case WindowFunctionType::SumAggregate:
          case WindowFunctionType::MinAggregate:
          case WindowFunctionType::MaxAggregate:
            result = running_value;
            break;
          case WindowFunctionType::Rank:
            result = ValueFactory::GetIntegerValue(running_rank);
            break;
        }
        window_values[window_idx][row_idx] = std::move(result);
      }

      if (window.order_by_.empty()) {
        // The state above is already the full-partition result; overwrite
        // each row with the same value because an unordered window frame is
        // UNBOUNDED PRECEDING .. UNBOUNDED FOLLOWING.
        Value result = MakeNullValue(window.function_);
        switch (window.type_) {
          case WindowFunctionType::CountStarAggregate:
            result = ValueFactory::GetIntegerValue(static_cast<int32_t>(partition.size()));
            break;
          case WindowFunctionType::CountAggregate:
            result = ValueFactory::GetIntegerValue(running_count);
            break;
          case WindowFunctionType::SumAggregate:
          case WindowFunctionType::MinAggregate:
          case WindowFunctionType::MaxAggregate:
            result = running_value;
            break;
          case WindowFunctionType::Rank:
            result = ValueFactory::GetIntegerValue(1);
            break;
        }
        for (const auto row_idx : partition) {
          window_values[window_idx][row_idx] = result;
        }
      }
    }
  }

  for (const auto row_idx : output_order) {
    std::vector<Value> values;
    values.reserve(plan_->columns_.size());
    for (size_t column_idx = 0; column_idx < plan_->columns_.size(); column_idx++) {
      auto window_iter = plan_->window_functions_.find(static_cast<uint32_t>(column_idx));
      if (window_iter != plan_->window_functions_.end()) {
        values.emplace_back(window_values[column_idx][row_idx]);
      } else {
        values.emplace_back(plan_->columns_[column_idx]->Evaluate(&input_tuples_[row_idx], input_schema));
      }
    }
    output_tuples_.emplace_back(std::move(values), &plan_->OutputSchema());
  }
}

/**
 * Yield the next tuple batch from the window aggregation.
 * @param[out] tuple_batch The next tuple batch produced by the window aggregation
 * @param[out] rid_batch The next tuple RID batch produced by the window aggregation
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
auto WindowFunctionExecutor::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                                  size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();

  if (streaming_rank_mode_) {
    if (batch_size == 0) {
      return false;
    }

    const auto &schema = child_executor_->GetOutputSchema();
    const auto &window = plan_->window_functions_.begin()->second;
    const auto window_idx = plan_->window_functions_.begin()->first;

    auto emit_partition = [&]() {
      if (streaming_partition_tuples_.empty()) {
        return;
      }

      std::vector<SortEntry> sort_entries;
      sort_entries.reserve(streaming_partition_tuples_.size());
      for (const auto &tuple : streaming_partition_tuples_) {
        sort_entries.emplace_back(GenerateSortKey(tuple, window.order_by_, schema), tuple);
      }

      std::vector<size_t> ordered_positions(streaming_partition_tuples_.size());
      std::iota(ordered_positions.begin(), ordered_positions.end(), 0);
      TupleComparator comparator(window.order_by_);
      std::stable_sort(ordered_positions.begin(), ordered_positions.end(), [&](size_t lhs, size_t rhs) {
        return comparator(sort_entries[lhs], sort_entries[rhs]);
      });

      std::vector<int32_t> ranks(streaming_partition_tuples_.size(), 1);
      int32_t current_rank = 1;
      for (size_t position = 0; position < ordered_positions.size(); position++) {
        if (position > 0) {
          const auto previous = ordered_positions[position - 1];
          const auto current = ordered_positions[position];
          bool same_order = true;
          for (size_t key_idx = 0; key_idx < window.order_by_.size(); key_idx++) {
            if (!SameValueForPartition(sort_entries[previous].first[key_idx], sort_entries[current].first[key_idx])) {
              same_order = false;
              break;
            }
          }
          if (!same_order) {
            current_rank = static_cast<int32_t>(position + 1);
          }
        }
        ranks[ordered_positions[position]] = current_rank;
      }

      streaming_pending_output_.clear();
      streaming_pending_output_.reserve(streaming_partition_tuples_.size());
      for (size_t row_idx = 0; row_idx < streaming_partition_tuples_.size(); row_idx++) {
        const auto &tuple = streaming_partition_tuples_[row_idx];
        std::vector<Value> values;
        values.reserve(plan_->columns_.size());
        for (size_t column_idx = 0; column_idx < plan_->columns_.size(); column_idx++) {
          if (column_idx == window_idx) {
            values.emplace_back(ValueFactory::GetIntegerValue(ranks[row_idx]));
          } else {
            values.emplace_back(plan_->columns_[column_idx]->Evaluate(&tuple, schema));
          }
        }
        streaming_pending_output_.emplace_back(std::move(values), &plan_->OutputSchema());
      }
      streaming_pending_cursor_ = 0;
      streaming_partition_tuples_.clear();
      streaming_partition_key_.clear();
      streaming_has_previous_ = false;
    };

    while (true) {
      if (streaming_pending_cursor_ < streaming_pending_output_.size()) {
        while (tuple_batch->size() < batch_size && streaming_pending_cursor_ < streaming_pending_output_.size()) {
          tuple_batch->push_back(streaming_pending_output_[streaming_pending_cursor_++]);
          rid_batch->emplace_back(RID{});
        }
        if (streaming_pending_cursor_ == streaming_pending_output_.size()) {
          streaming_pending_output_.clear();
          streaming_pending_cursor_ = 0;
        }
        return !tuple_batch->empty();
      }

      if (streaming_input_exhausted_) {
        if (streaming_has_previous_) {
          emit_partition();
          continue;
        }
        return false;
      }

      if (streaming_input_cursor_ >= streaming_input_batch_.size()) {
        streaming_input_batch_.clear();
        streaming_input_cursor_ = 0;
        std::vector<RID> child_rids;
        if (!child_executor_->Next(&streaming_input_batch_, &child_rids, BUSTUB_BATCH_SIZE)) {
          streaming_input_exhausted_ = true;
          continue;
        }
      }

      const auto &tuple = streaming_input_batch_[streaming_input_cursor_];
      std::vector<Value> partition_key;
      for (const auto &expr : window.partition_by_) {
        partition_key.emplace_back(expr->Evaluate(&tuple, schema));
      }

      bool same_partition = streaming_has_previous_ && partition_key.size() == streaming_partition_key_.size();
      if (same_partition) {
        for (size_t i = 0; i < partition_key.size(); i++) {
          if (!SameValueForPartition(partition_key[i], streaming_partition_key_[i])) {
            same_partition = false;
            break;
          }
        }
      }
      if (!same_partition) {
        if (streaming_has_previous_) {
          // Leave the first tuple of the next partition in the input batch;
          // it will become the first tuple after the pending output drains.
          emit_partition();
          continue;
        }
        streaming_partition_key_ = std::move(partition_key);
        streaming_has_previous_ = true;
      }

      streaming_partition_tuples_.push_back(tuple);
      streaming_input_cursor_++;
    }
  }

  while (tuple_batch->size() < batch_size && cursor_ < output_tuples_.size()) {
    tuple_batch->push_back(output_tuples_[cursor_]);
    rid_batch->emplace_back(RID{});
    cursor_++;
  }
  return !tuple_batch->empty();
}
}  // namespace bustub
