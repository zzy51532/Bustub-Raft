//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// clock_replacer.cpp
//
// Identification: src/buffer/clock_replacer.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "buffer/clock_replacer.h"

#include "common/macros.h"

namespace bustub {

/**
 * Create a new ClockReplacer.
 * @param num_pages the maximum number of pages the ClockReplacer will be required to store
 */
// 初始化列表顺序必须和成员声明顺序一致（-Werror=reorder）；这三个成员互不依赖。
ClockReplacer::ClockReplacer(size_t num_pages)
    : ref_flags_(num_pages, false), in_replacer_(num_pages, false), num_pages_(num_pages) {}

/**
 * Destroys the ClockReplacer.
 */
ClockReplacer::~ClockReplacer() = default;

auto ClockReplacer::Victim(frame_id_t *frame_id) -> bool {
  std::scoped_lock lock(latch_);
  if (curr_size_ == 0) {
    return false;
  }
  // 至多完整扫两圈：第一圈把沿途引用位清零，第二圈必然命中引用位为 0 的可淘汰帧
  for (size_t i = 0; i < num_pages_ * 2; i++) {
    const frame_id_t f = static_cast<frame_id_t>(clock_hand_);
    clock_hand_ = (clock_hand_ + 1) % num_pages_;
    if (!in_replacer_[f]) {
      continue;
    }
    if (ref_flags_[f]) {
      ref_flags_[f] = false;  // 第二次经过时再给一次机会
      continue;
    }
    in_replacer_[f] = false;
    curr_size_--;
    *frame_id = f;
    return true;
  }
  return false;
}

void ClockReplacer::Pin(frame_id_t frame_id) {
  std::scoped_lock lock(latch_);
  BUSTUB_ENSURE(frame_id >= 0 && static_cast<size_t>(frame_id) < num_pages_, "frame id out of range");
  if (!in_replacer_[frame_id]) {
    return;  // 不在替换器中，无操作
  }
  in_replacer_[frame_id] = false;
  ref_flags_[frame_id] = false;
  curr_size_--;
}

void ClockReplacer::Unpin(frame_id_t frame_id) {
  std::scoped_lock lock(latch_);
  BUSTUB_ENSURE(frame_id >= 0 && static_cast<size_t>(frame_id) < num_pages_, "frame id out of range");
  if (in_replacer_[frame_id]) {
    return;  // 已在替换器中，保持引用位不变（幂等）
  }
  in_replacer_[frame_id] = true;
  ref_flags_[frame_id] = true;
  curr_size_++;
}

auto ClockReplacer::Size() -> size_t {
  std::scoped_lock lock(latch_);
  return curr_size_;
}

}  // namespace bustub
