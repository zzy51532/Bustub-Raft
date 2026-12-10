//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_store.h
//
// Identification: src/include/replication/log_store.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>
#include <vector>

#include "replication/wal_entry.h"

namespace bustub::replication {

/**
 * Raft 日志的内存表示，支持"前缀压缩"。
 *
 * 两种模式：
 *   - 未压缩：base_index_ = 0，entries_ 里第 i 个条目就是逻辑下标 i+1；
 *   - 已压缩：base_index_ = S，entries_ 只保留 S+1..LastIndex()，
 *     S 本身（含它的 term）由 base_term_ 记住。
 *
 * 这样 AppendEntries 的 prev_log_index、回退用的 x_index 仍然按"逻辑下标"访问，
 * 但内存里不再保留已经进快照的前缀——这正是日志压缩要的效果。
 */
class LogStore {
 public:
  LogStore() = default;

  auto BaseIndex() const -> int { return base_index_; }
  auto BaseTerm() const -> int { return base_term_; }

  auto LastIndex() const -> int { return base_index_ + static_cast<int>(entries_.size()); }

  /** 返回最后一条日志的任期；日志为空时退化为 base 的任期（未压缩则为 0）。 */
  auto LastTerm() const -> int {
    if (!entries_.empty()) {
      return entries_.back().term;
    }
    return base_index_ == 0 ? 0 : base_term_;
  }

  /**
   * 某个逻辑下标的任期；index<=0 返回 0（dummy），index==base 返回 base_term。
   * index < base（已经被压缩掉）返回 0——调用方应先判断 InRange()，这里只保证不越界。
   */
  auto TermAt(int index) const -> int {
    if (index <= 0 || index < base_index_) {
      return 0;
    }
    if (index == base_index_) {
      return base_term_;
    }
    return entries_[static_cast<std::size_t>(index - base_index_ - 1)].term;
  }

  /** 取逻辑下标 index 的条目引用；不做边界检查，调用方须先确认 HasEntry()。 */
  auto EntryAt(int index) const -> const WalEntry & {
    return entries_[static_cast<std::size_t>(index - base_index_ - 1)];
  }

  /** 下标是否在内存里（base 之后）。 */
  auto HasEntry(int index) const -> bool { return index > base_index_ && index <= LastIndex(); }

  /** 取 [from, to] 的条目副本（闭区间）；越界部分会被裁掉。 */
  auto Slice(int from, int to) const -> std::vector<WalEntry> {
    std::vector<WalEntry> out;
    const int begin = std::max(from, base_index_ + 1);
    const int end = std::min(to, LastIndex());
    for (int index = begin; index <= end; ++index) {
      out.push_back(EntryAt(index));
    }
    return out;
  }

  /** 把一批条目追加到末尾；不校验下标连续性，调用方须保证紧接 LastIndex()。 */
  void Append(std::vector<WalEntry> entries) {
    entries_.insert(entries_.end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
  }

  void Append(const WalEntry &entry) { entries_.push_back(entry); }

  /** 丢掉 >= index 的后缀（冲突截断）。 */
  void TruncateFrom(int index) {
    if (index <= base_index_) {
      entries_.clear();
      return;
    }
    if (index <= LastIndex()) {
      entries_.resize(static_cast<std::size_t>(index - base_index_ - 1));
    }
  }

  /** 前缀压缩：把 <= index 的条目丢出内存，记住它们的最后一条的 term。 */
  void CompactTo(int index) {
    if (index <= base_index_ || index > LastIndex()) {
      return;
    }
    const int old_base = base_index_;
    base_term_ = TermAt(index);
    base_index_ = index;
    const auto drop = static_cast<std::ptrdiff_t>(index - old_base);
    entries_.erase(entries_.begin(), entries_.begin() + drop);
  }

  /** 用快照置位：base 之前的条目全部丢弃。 */
  void ResetToBase(int index, int term) {
    base_index_ = index;
    base_term_ = term;
    entries_.clear();
  }

  /** 恢复到"从 1 开始的完整日志"（启动时从 WAL 恢复用）。 */
  void ResetToFull(std::vector<WalEntry> entries) {
    base_index_ = 0;
    base_term_ = 0;
    entries_ = std::move(entries);
  }

  /** 清空全部条目并把 base 复位为 0；不加锁，调用方须保证无并发读写。 */
  void Clear() {
    base_index_ = 0;
    base_term_ = 0;
    entries_.clear();
  }

  auto Size() const -> std::size_t { return entries_.size(); }

 private:
  int base_index_{0};
  int base_term_{0};
  std::vector<WalEntry> entries_;  // 保存 base_index_+1 .. LastIndex()
};

}  // namespace bustub::replication
