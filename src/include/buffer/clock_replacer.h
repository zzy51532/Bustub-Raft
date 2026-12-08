//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// clock_replacer.h
//
// Identification: src/include/buffer/clock_replacer.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <list>
#include <mutex>  // NOLINT
#include <vector>

#include "buffer/replacer.h"
#include "common/config.h"

namespace bustub {

/**
 * ClockReplacer implements the clock replacement policy, which approximates the Least Recently Used policy.
 */
class ClockReplacer : public Replacer {
 public:
  explicit ClockReplacer(size_t num_pages);

  ~ClockReplacer() override;

  auto Victim(frame_id_t *frame_id) -> bool override;

  void Pin(frame_id_t frame_id) override;

  void Unpin(frame_id_t frame_id) override;

  auto Size() -> size_t override;

 private:
  /** 时钟指针：下一次 Victim 扫描的起始帧下标 */
  size_t clock_hand_{0};
  /** 每帧的引用位（reference bit） */
  std::vector<bool> ref_flags_;
  /** 每帧是否在替换器内（可被淘汰） */
  std::vector<bool> in_replacer_;
  /** 替换器管理的最大帧数（时钟环大小） */
  size_t num_pages_;
  /** 当前可淘汰帧数，Size() 的 O(1) 来源 */
  size_t curr_size_{0};
  /** 保护上述状态的互斥锁 */
  std::mutex latch_;
};

}  // namespace bustub
