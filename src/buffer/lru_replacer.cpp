//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// lru_replacer.cpp
//
// Identification: src/buffer/lru_replacer.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "buffer/lru_replacer.h"

namespace bustub {

/**
 * Create a new LRUReplacer.
 * @param num_pages the maximum number of pages the LRUReplacer will be required to store
 */
LRUReplacer::LRUReplacer(size_t num_pages) : num_pages_(num_pages) {}

/**
 * Destroys the LRUReplacer.
 */
LRUReplacer::~LRUReplacer() = default;

auto LRUReplacer::Victim(frame_id_t *frame_id) -> bool {
  std::scoped_lock lock(latch_);
  if (list_.empty()) {
    return false;
  }
  *frame_id = list_.back();
  map_.erase(*frame_id);
  list_.pop_back();
  return true;
}

void LRUReplacer::Pin(frame_id_t frame_id) {
  std::scoped_lock lock(latch_);
  const auto it = map_.find(frame_id);
  if (it == map_.end()) {
    return;  // 不在替换器中，无操作
  }
  list_.erase(it->second);
  map_.erase(it);
}

void LRUReplacer::Unpin(frame_id_t frame_id) {
  std::scoped_lock lock(latch_);
  if (map_.find(frame_id) != map_.end()) {
    return;  // 已在替换器中，不重复插入（幂等）
  }
  list_.push_front(frame_id);
  map_[frame_id] = list_.begin();
}

auto LRUReplacer::Size() -> size_t {
  std::scoped_lock lock(latch_);
  return list_.size();
}

}  // namespace bustub
