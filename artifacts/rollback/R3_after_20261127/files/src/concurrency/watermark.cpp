//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// watermark.cpp
//
// Identification: src/concurrency/watermark.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "concurrency/watermark.h"
#include <exception>
#include "common/exception.h"

namespace bustub {

auto Watermark::AddTxn(timestamp_t read_ts) -> void {
  if (read_ts < commit_ts_) {
    throw Exception("read ts < commit ts");
  }

  auto [iter, inserted] = current_reads_.try_emplace(read_ts, 0);
  iter->second++;
  if (inserted && read_ts < watermark_) {
    watermark_ = read_ts;
  }
}

auto Watermark::RemoveTxn(timestamp_t read_ts) -> void {
  auto iter = current_reads_.find(read_ts);
  if (iter == current_reads_.end()) {
    throw Exception("read ts not found");
  }

  iter->second--;
  if (iter->second > 0) {
    return;
  }
  current_reads_.erase(iter);

  // The watermark only moves forward. Since commit_ts_ is updated before a
  // committed transaction is removed, advancing one timestamp at a time is
  // amortized O(1) over the lifetime of the watermark.
  while (watermark_ < commit_ts_ && current_reads_.find(watermark_) == current_reads_.end()) {
    watermark_++;
  }
}

}  // namespace bustub
