//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// external_merge_sort_executor.cpp
//
// Identification: src/execution/external_merge_sort_executor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "execution/executors/external_merge_sort_executor.h"
#include <algorithm>
#include <optional>
#include <utility>
#include <vector>
#include "common/macros.h"
#include "execution/plans/sort_plan.h"
#include "storage/page/page_guard.h"

namespace bustub {

template <size_t K>
ExternalMergeSortExecutor<K>::ExternalMergeSortExecutor(ExecutorContext *exec_ctx, const SortPlanNode *plan,
                                                        std::unique_ptr<AbstractExecutor> &&child_executor)
    : AbstractExecutor(exec_ctx), plan_(plan), cmp_(plan->GetOrderBy()), child_executor_(std::move(child_executor)) {
  BUSTUB_ENSURE(plan_ != nullptr && child_executor_ != nullptr, "ExternalMergeSortExecutor requires plan and child");
}

template <size_t K>
ExternalMergeSortExecutor<K>::~ExternalMergeSortExecutor() {
  // 析构时把本次排序用掉的中间结果页全部归还给缓冲池/磁盘。
  FreeAllRunPages(exec_ctx_ == nullptr ? nullptr : exec_ctx_->GetBufferPoolManager());
}

/** 释放本执行器分配过的全部中间结果页。 */
template <size_t K>
auto ExternalMergeSortExecutor<K>::FreeAllRunPages(BufferPoolManager *bpm) -> void {
  if (bpm == nullptr) {
    run_pages_.clear();
    final_pages_.clear();
    return;
  }
  for (const auto &pages : run_pages_) {
    for (const auto page_id : pages) {
      bpm->DeletePage(page_id);
    }
  }
  for (const auto page_id : final_pages_) {
    bpm->DeletePage(page_id);
  }
  run_pages_.clear();
  final_pages_.clear();
}

/**
 * 把一个内存缓冲区排序后写成一个新的有序段（run）。
 * 元组按顺序写入一个或多个 IntermediateResultPage（变长元组页），
 * 返回这些页的 page_id 列表；调用方负责在不再需要时释放它们。
 */
template <size_t K>
auto ExternalMergeSortExecutor<K>::WriteRun(std::vector<SortEntry> *buffer, BufferPoolManager *bpm)
    -> std::vector<page_id_t> {
  std::stable_sort(buffer->begin(), buffer->end(), cmp_);

  std::vector<page_id_t> pages;
  std::optional<WritePageGuard> guard;
  IntermediateResultPage *page = nullptr;

  // 开一个新的中间结果页，并把旧页（如果有）的写锁释放掉。
  const auto open_new_page = [&]() -> void {
    guard.reset();
    const page_id_t page_id = bpm->NewPage();
    guard.emplace(bpm->WritePage(page_id));
    page = guard->template AsMut<IntermediateResultPage>();
    page->Init();
    pages.push_back(page_id);
  };

  open_new_page();
  for (auto &entry : *buffer) {
    if (!page->Insert(entry.second)) {
      open_new_page();
      BUSTUB_ENSURE(page->Insert(entry.second), "one tuple must fit into an empty intermediate result page");
    }
  }
  guard.reset();  // 释放最后一页的写锁
  buffer->clear();
  return pages;
}

/**
 * K 路归并：把 group 里的每个有序段按序合并成一个新的有序段。
 * 归并是流式的——输出直接写到新的中间结果页，不会把结果整体读进内存。
 * 归并完成后输入段占用的页会被释放。
 */
template <size_t K>
auto ExternalMergeSortExecutor<K>::MergeRuns(const std::vector<std::vector<page_id_t>> &group, BufferPoolManager *bpm)
    -> std::vector<page_id_t> {
  BUSTUB_ENSURE(group.size() >= 2, "merge requires at least two runs");

  // MergeSortRun::Iterator 内部持有指向 MergeSortRun 的指针，因此这些对象必须活到归并结束。
  std::vector<MergeSortRun> runs;
  runs.reserve(group.size());
  for (const auto &pages : group) {
    runs.emplace_back(pages, bpm);
  }

  std::vector<MergeSortRun::Iterator> iters;
  std::vector<std::optional<SortEntry>> heads;
  iters.reserve(runs.size());
  heads.reserve(runs.size());
  for (auto &run : runs) {
    iters.push_back(run.Begin());
    if (iters.back() == run.End()) {
      heads.emplace_back(std::nullopt);
      continue;
    }
    auto tuple = *iters.back();
    heads.emplace_back(SortEntry{GenerateSortKey(tuple, plan_->GetOrderBy(), GetOutputSchema()), std::move(tuple)});
  }

  // 输出侧：同样流式写入新的中间结果页。
  std::vector<page_id_t> out_pages;
  std::optional<WritePageGuard> guard;
  IntermediateResultPage *page = nullptr;
  const auto open_new_page = [&]() -> void {
    guard.reset();
    const page_id_t page_id = bpm->NewPage();
    guard.emplace(bpm->WritePage(page_id));
    page = guard->template AsMut<IntermediateResultPage>();
    page->Init();
    out_pages.push_back(page_id);
  };
  open_new_page();

  while (true) {
    // 在所有段的当前头部里挑"排序最靠前"的那个
    size_t best = heads.size();
    for (size_t i = 0; i < heads.size(); i++) {
      if (!heads[i].has_value()) {
        continue;
      }
      if (best == heads.size() || cmp_(*heads[i], *heads[best])) {
        best = i;
      }
    }
    if (best == heads.size()) {
      break;  // 所有段都耗尽
    }

    if (!page->Insert(heads[best]->second)) {
      open_new_page();
      BUSTUB_ENSURE(page->Insert(heads[best]->second), "one tuple must fit into an empty intermediate result page");
    }

    ++iters[best];
    if (iters[best] == runs[best].End()) {
      heads[best] = std::nullopt;
    } else {
      auto tuple = *iters[best];
      heads[best] = SortEntry{GenerateSortKey(tuple, plan_->GetOrderBy(), GetOutputSchema()), std::move(tuple)};
    }
  }
  guard.reset();

  // 输入段已经并进输出段，释放它们的页
  for (const auto &pages : group) {
    for (const auto page_id : pages) {
      bpm->DeletePage(page_id);
    }
  }
  return out_pages;
}

/** Initialize the external merge sort */
template <size_t K>
void ExternalMergeSortExecutor<K>::Init() {
  auto *bpm = exec_ctx_->GetBufferPoolManager();

  // 支持重复执行：先把上一次分配的中间结果页全部释放。
  FreeAllRunPages(bpm);

  sorted_entries_.clear();
  final_run_.reset();
  final_iter_.reset();
  spilled_ = false;
  cursor_ = 0;
  child_executor_->Init();

  const size_t tuples_per_run = std::max<size_t>(1, TuplesPerRunLimitRef());

  // ── 第一阶段：生成有序段（run generation）────────────────────────────
  // 每攒满 tuples_per_run 个元组就把这一段排好序、溢写到中间结果页。
  std::vector<SortEntry> buffer;
  buffer.reserve(tuples_per_run);
  std::vector<Tuple> tuples;
  std::vector<RID> rids;
  while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE)) {
    for (auto &tuple : tuples) {
      buffer.emplace_back(GenerateSortKey(tuple, plan_->GetOrderBy(), child_executor_->GetOutputSchema()),std::move(tuple));
      if (buffer.size() >= tuples_per_run) {
        run_pages_.push_back(WriteRun(&buffer, bpm));
        spilled_ = true;
      }
    }
  }

  // ── 完全没有溢写：直接在内存里排好即可（快路径）─────────────────────
  if (!spilled_) {
    std::stable_sort(buffer.begin(), buffer.end(), cmp_);
    sorted_entries_ = std::move(buffer);
    return;
  }

  if (!buffer.empty()) {
    run_pages_.push_back(WriteRun(&buffer, bpm));
  }

  // ── 第二阶段：多轮 K 路归并 ─────────────────────────────────────────
  // 每一轮把 K 个段并成 1 个，段数按 K 倍收敛，直到只剩一个段。
  while (run_pages_.size() > 1) {
    std::vector<std::vector<page_id_t>> next_runs;
    next_runs.reserve((run_pages_.size() + K - 1) / K);
    for (size_t i = 0; i < run_pages_.size(); i += K) {
      const size_t end = std::min(i + K, run_pages_.size());
      std::vector<std::vector<page_id_t>> group(run_pages_.begin() + static_cast<ptrdiff_t>(i), run_pages_.begin() + static_cast<ptrdiff_t>(end));
      if (group.size() == 1) {
        next_runs.push_back(std::move(group[0]));
        continue;
      }
      next_runs.push_back(MergeRuns(group, bpm));
    }
    run_pages_ = std::move(next_runs);
  }

  // ── 第三阶段：用归并段的迭代器流式输出 ──────────────────────────────
  final_pages_ = std::move(run_pages_.front());
  run_pages_.clear();
  final_run_.emplace(final_pages_, bpm);
  final_iter_.emplace(final_run_->Begin());
}

/**
 * Yield the next tuple batch from the external merge sort.
 * @param[out] tuple_batch The next tuple batch produced by the external merge sort.
 * @param[out] rid_batch The next tuple RID batch produced by the external merge sort.
 * @param batch_size The number of tuples to be included in the batch (default: BUSTUB_BATCH_SIZE)
 * @return `true` if a tuple was produced, `false` if there are no more tuples
 */
template <size_t K>
auto ExternalMergeSortExecutor<K>::Next(std::vector<bustub::Tuple> *tuple_batch, std::vector<bustub::RID> *rid_batch,
                                        size_t batch_size) -> bool {
  tuple_batch->clear();
  rid_batch->clear();
  if (batch_size == 0) {
    return false;
  }

  if (!spilled_) {
    // 快路径：有序元组都在内存里
    while (tuple_batch->size() < batch_size && cursor_ < sorted_entries_.size()) {
      tuple_batch->push_back(sorted_entries_[cursor_].second);
      rid_batch->push_back(sorted_entries_[cursor_].second.GetRid());
      cursor_++;
    }
    return !tuple_batch->empty();
  }

  // 溢写路径：从最终的归并段里逐条读出（按需从缓冲池取页，不会把结果整体载入内存）
  BUSTUB_ENSURE(final_run_.has_value() && final_iter_.has_value(), "external merge sort was not initialized");
  const auto end = final_run_->End();
  while (tuple_batch->size() < batch_size && *final_iter_ != end) {
    auto tuple = **final_iter_;
    rid_batch->push_back(tuple.GetRid());
    tuple_batch->push_back(std::move(tuple));
    ++(*final_iter_);
  }
  return !tuple_batch->empty();
}

template class ExternalMergeSortExecutor<2>;

}  // namespace bustub
