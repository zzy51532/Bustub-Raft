//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// external_merge_sort_executor.h
//
// Identification: src/include/execution/executors/external_merge_sort_executor.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
#include "common/config.h"
#include "common/macros.h"
#include "execution/execution_common.h"
#include "execution/executors/abstract_executor.h"
#include "execution/plans/sort_plan.h"
#include "storage/page/intermediate_result_page.h"
#include "storage/table/tuple.h"

namespace bustub {

/**
 * A data structure that holds the sorted tuples as a run during external merge sort.
 * Tuples might be stored in multiple pages, and tuples are ordered both within one page
 * and across pages.
 */
class MergeSortRun {
 public:
  MergeSortRun() = default;
  MergeSortRun(std::vector<page_id_t> pages, BufferPoolManager *bpm) : pages_(std::move(pages)), bpm_(bpm) {}

  auto GetPageCount() -> size_t { return pages_.size(); }

  /** Iterator for iterating on the sorted tuples in one run. */
  class Iterator {
    friend class MergeSortRun;

   public:
    Iterator() = default;

    /**
     * Advance the iterator to the next tuple. If the current sort page is exhausted, move to the
     * next sort page.
     */
    auto operator++() -> Iterator & {
      if (run_ == nullptr || page_idx_ >= run_->pages_.size()) {
        return *this;
      }
      auto guard = run_->bpm_->ReadPage(run_->pages_[page_idx_]);
      const auto *page = guard.As<IntermediateResultPage>();
      tuple_idx_++;
      while (page_idx_ < run_->pages_.size() && tuple_idx_ >= page->GetNumTuples()) {
        page_idx_++;
        tuple_idx_ = 0;
        if (page_idx_ < run_->pages_.size()) {
          guard.Drop();
          guard = run_->bpm_->ReadPage(run_->pages_[page_idx_]);
          page = guard.As<IntermediateResultPage>();
        }
      }
      return *this;
    }

    /**
     * Dereference the iterator to get the current tuple in the sorted run that the iterator is
     * pointing to.
     */
    auto operator*() -> Tuple {
      BUSTUB_ENSURE(run_ != nullptr && page_idx_ < run_->pages_.size(),
                    "dereferenced an end merge-sort iterator");
      auto guard = run_->bpm_->ReadPage(run_->pages_[page_idx_]);
      const auto *page = guard.As<IntermediateResultPage>();
      return page->GetTuple(static_cast<uint32_t>(tuple_idx_));
    }

    /**
     * Checks whether two iterators are pointing to the same tuple in the same sorted run.
     */
    auto operator==(const Iterator &other) const -> bool {
      return run_ == other.run_ && page_idx_ == other.page_idx_ && tuple_idx_ == other.tuple_idx_;
    }

    /**
     * Checks whether two iterators are pointing to different tuples in a sorted run or iterating
     * on different sorted runs.
     */
    auto operator!=(const Iterator &other) const -> bool { return !(*this == other); }

   private:
    explicit Iterator(const MergeSortRun *run) : run_(run) {}

    /** The sorted run that the iterator is iterating on. */
    const MergeSortRun *run_{nullptr};
    size_t page_idx_{0};
    size_t tuple_idx_{0};

    /**
     * TODO(P3): Add your own private members here. You may want something to record your current
     * position in the sorted run. Also feel free to add additional constructors to initialize
     * your private members.
     */
  };

  /**
   * Get an iterator pointing to the beginning of the sorted run, i.e. the first tuple.
   */
  auto Begin() -> Iterator {
    Iterator iter(this);
    while (iter.page_idx_ < pages_.size()) {
      auto guard = bpm_->ReadPage(pages_[iter.page_idx_]);
      if (guard.As<IntermediateResultPage>()->GetNumTuples() != 0) {
        break;
      }
      iter.page_idx_++;
    }
    return iter;
  }

  /**
   * Get an iterator pointing to the end of the sorted run, i.e. the position after the last tuple.
   */
  auto End() -> Iterator {
    Iterator iter(this);
    iter.page_idx_ = pages_.size();
    iter.tuple_idx_ = 0;
    return iter;
  }

 private:
  /** The page IDs of the sort pages that store the sorted tuples. */
  std::vector<page_id_t> pages_;
  /**
   * The buffer pool manager used to read sort pages. The buffer pool manager is responsible for
   * deleting the sort pages when they are no longer needed.
   */
  [[maybe_unused]] BufferPoolManager *bpm_;
};

/**
 * ExternalMergeSortExecutor executes an external merge sort.
 *
 * In Spring 2025, only 2-way external merge sort is required.
 */
template <size_t K>
class ExternalMergeSortExecutor : public AbstractExecutor {
 public:
  ExternalMergeSortExecutor(ExecutorContext *exec_ctx, const SortPlanNode *plan,
                            std::unique_ptr<AbstractExecutor> &&child_executor);

  void Init() override;

  auto Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch, size_t batch_size)
      -> bool override;

  /** @return The output schema for the external merge sort */
  auto GetOutputSchema() const -> const Schema & override { return plan_->OutputSchema(); }

  ~ExternalMergeSortExecutor() override;

  /**
   * @brief 每个有序段（run）在内存里最多缓存的元组数。
   *
   * 超过这个上限就把该段排序后溢写到中间结果页，从而在"数据量大于内存"时仍然能排序。
   * 单元测试可以用 `SetTuplesPerRunLimit()` 把它调小，强制走溢写 + 归并路径。
   */
  static auto SetTuplesPerRunLimit(size_t limit) -> void { TuplesPerRunLimitRef() = limit; }
  static auto GetTuplesPerRunLimit() -> size_t { return TuplesPerRunLimitRef(); }

 private:
  static auto TuplesPerRunLimitRef() -> size_t & {
    static size_t limit = 4096;
    return limit;
  }

  /** 把一个内存缓冲区排序后写成一个新的有序段，返回该段占用的页号列表。 */
  auto WriteRun(std::vector<SortEntry> *buffer, BufferPoolManager *bpm) -> std::vector<page_id_t>;

  /** K 路归并若干个有序段，返回归并结果段的页号列表（同时释放输入段占用的页）。 */
  auto MergeRuns(const std::vector<std::vector<page_id_t>> &group, BufferPoolManager *bpm)
      -> std::vector<page_id_t>;

  /** 释放当前执行器持有的所有中间结果页（重复执行 / 析构时调用）。 */
  auto FreeAllRunPages(BufferPoolManager *bpm) -> void;

  /** The sort plan node to be executed */
  const SortPlanNode *plan_;

  /** Compares tuples based on the order-bys */
  TupleComparator cmp_;

  std::unique_ptr<AbstractExecutor> child_executor_;

  /** 快路径：完全没有发生溢写时，有序元组全部留在内存里。 */
  std::vector<SortEntry> sorted_entries_;
  size_t cursor_{0};

  /** 当前执行器分配过的所有中间结果页（用于复用/析构时释放）。 */
  std::vector<std::vector<page_id_t>> run_pages_;
  std::vector<page_id_t> final_pages_;

  /** 发生了溢写时为真，此时走"归并段迭代器"输出路径。 */
  bool spilled_{false};
  std::optional<MergeSortRun> final_run_;
  std::optional<MergeSortRun::Iterator> final_iter_;
};

}  // namespace bustub
