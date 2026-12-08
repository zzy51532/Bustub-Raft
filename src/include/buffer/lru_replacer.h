//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// lru_replacer.h
//
// Identification: src/include/buffer/lru_replacer.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <list>
#include <mutex>  // NOLINT
#include <unordered_map>
#include <vector>

#include "buffer/replacer.h"
#include "common/config.h"

namespace bustub {

/**
 * LRUReplacer implements the Least Recently Used replacement policy.
 */
class LRUReplacer : public Replacer {
 public:
  explicit LRUReplacer(size_t num_pages);

  ~LRUReplacer() override;

  auto Victim(frame_id_t *frame_id) -> bool override;

  void Pin(frame_id_t frame_id) override;

  void Unpin(frame_id_t frame_id) override;

  auto Size() -> size_t override;

 private:
  /** frame_id -> 链表中对应迭代器，实现 O(1) 删除 */
  std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> map_;
  /** LRU 链表：头部最近 Unpin（MRU），尾部最久未用（victim 候选） */
  std::list<frame_id_t> list_;
  /** 替换器容量上限（构造参数，用于防御性校验） */
  size_t num_pages_;
  /** 保护上述状态的互斥锁 */
  std::mutex latch_;
};

}  // namespace bustub
