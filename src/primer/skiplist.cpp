//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// skiplist.cpp
//
// Identification: src/primer/skiplist.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "primer/skiplist.h"
#include <cassert>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>  // NOLINT
#include <shared_mutex>
#include <string>
#include <vector>
#include "common/macros.h"
#include "fmt/core.h"

namespace bustub {

/** @brief Checks whether the container is empty. */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::Empty() -> bool {
  std::shared_lock<std::shared_mutex> lock(rwlock_);
  return size_ == 0;
}

/** @brief Returns the number of elements in the skip list. */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::Size() -> size_t {
  std::shared_lock<std::shared_mutex> lock(rwlock_);
  return size_;
}

/**
 * @brief Iteratively deallocate all the nodes.
 *
 * We do this to avoid stack overflow when the skip list is large.
 *
 * If we let the compiler handle the deallocation, it will recursively call the destructor of each node,
 * which could block up the stack.
 */
SKIPLIST_TEMPLATE_ARGUMENTS void SkipList<K, Compare, MaxHeight, Seed>::Drop() {
  for (size_t i = 0; i < MaxHeight; i++) {
    auto curr = std::move(header_->links_[i]);
    while (curr != nullptr) {
      // std::move sets `curr` to the old value of `curr->links_[i]`,
      // and then resets `curr->links_[i]` to `nullptr`.
      curr = std::move(curr->links_[i]);
    }
  }
}

/**
 * @brief Removes all elements from the skip list.
 *
 * Note: You might want to use the provided `Drop` helper function.
 */
SKIPLIST_TEMPLATE_ARGUMENTS void SkipList<K, Compare, MaxHeight, Seed>::Clear() {
  std::unique_lock<std::shared_mutex> lock(rwlock_);
  // Drop() 按层迭代摘除所有结点，避免 shared_ptr 链式析构导致的栈溢出
  Drop();
  // Drop() 已把 header 各层链接 move 为空，这里显式重置以维持不变式
  for (size_t i = 0; i < MaxHeight; i++) {
    header_->links_[i] = nullptr;
  }
  height_ = 1;
  size_ = 0;
}

/**
 * @brief Inserts a key into the skip list.
 *
 * Note: `Insert` will not insert the key if it already exists in the skip list.
 *
 * @param key key to insert.
 * @return true if the insertion is successful, false if the key already exists.
 */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::Insert(const K &key) -> bool {
  std::unique_lock<std::shared_mutex> lock(rwlock_);

  // prev[level]：插入后第 level 层上应指向新结点的前驱（key 严格小于新结点的最近结点）
  std::vector<std::shared_ptr<SkipNode>> prev(MaxHeight);
  auto curr = header_;
  for (size_t level = height_; level-- > 0;) {
    while (curr->Next(level) != nullptr && compare_(curr->Next(level)->Key(), key)) {
      curr = curr->Next(level);
    }
    prev[level] = curr;
  }

  // 最底层第一个 >= key 的结点即 prev[0]->Next(0)；与 key 等价则拒绝重复插入
  auto next = prev[0]->Next(0);
  if (next != nullptr && !compare_(next->Key(), key) && !compare_(key, next->Key())) {
    return false;
  }

  // 随机高度；超出当前高度时，把高出部分的前驱补成头结点并抬高 height_
  auto new_height = RandomHeight();
  if (new_height > height_) {
    for (size_t level = height_; level < new_height; level++) {
      prev[level] = header_;
    }
    height_ = static_cast<uint32_t>(new_height);
  }

  auto new_node = std::make_shared<SkipNode>(new_height, key);
  for (size_t level = 0; level < new_height; level++) {
    new_node->SetNext(level, prev[level]->Next(level));
    prev[level]->SetNext(level, new_node);
  }
  size_++;
  return true;
}

/**
 * @brief Erases the key from the skip list.
 *
 * @param key key to erase.
 * @return bool true if the element got erased, false otherwise.
 */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::Erase(const K &key) -> bool {
  std::unique_lock<std::shared_mutex> lock(rwlock_);

  std::vector<std::shared_ptr<SkipNode>> prev(MaxHeight);
  auto curr = header_;
  for (size_t level = height_; level-- > 0;) {
    while (curr->Next(level) != nullptr && compare_(curr->Next(level)->Key(), key)) {
      curr = curr->Next(level);
    }
    prev[level] = curr;
  }

  auto target = prev[0]->Next(0);
  // 目标不存在，或与 key 不等价（compare 为 greater 时同样成立）
  if (target == nullptr || compare_(target->Key(), key) || compare_(key, target->Key())) {
    return false;
  }

  // 在 target 出现的每一层把前驱直接接到 target 的下一个结点
  for (size_t level = 0; level < target->Height(); level++) {
    prev[level]->SetNext(level, target->Next(level));
  }
  // 收缩跳表高度：最高层链空则降层
  while (height_ > 1 && header_->Next(height_ - 1) == nullptr) {
    height_--;
  }
  size_--;
  return true;
}

/**
 * @brief Checks whether a key exists in the skip list.
 *
 * @param key key to look up.
 * @return bool true if the element exists, false otherwise.
 */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::Contains(const K &key) -> bool {
  std::shared_lock<std::shared_mutex> lock(rwlock_);

  auto curr = header_;
  for (size_t level = height_; level-- > 0;) {
    while (curr->Next(level) != nullptr && compare_(curr->Next(level)->Key(), key)) {
      curr = curr->Next(level);
    }
  }
  auto next = curr->Next(0);
  return next != nullptr && !compare_(next->Key(), key) && !compare_(key, next->Key());
}

/**
 * @brief Prints the skip list for debugging purposes.
 *
 * Note: You may modify the functions in any way and the output is not tested.
 */
SKIPLIST_TEMPLATE_ARGUMENTS void SkipList<K, Compare, MaxHeight, Seed>::Print() {
  auto node = header_->Next(LOWEST_LEVEL);
  while (node != nullptr) {
    fmt::println("Node {{ key: {}, height: {} }}", node->Key(), node->Height());
    node = node->Next(LOWEST_LEVEL);
  }
}

/**
 * @brief Generate a random height. The height should be capped at `MaxHeight`.
 * Note: we implement/simulate the geometric process to ensure platform independence.
 */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::RandomHeight() -> size_t {
  // Branching factor (1 in 4 chance), see Pugh's paper.
  static constexpr unsigned int branching_factor = 4;
  // Start with the minimum height
  size_t height = 1;
  while (height < MaxHeight && (rng_() % branching_factor == 0)) {
    height++;
  }
  return height;
}

/**
 * @brief Gets the current node height.
 */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::SkipNode::Height() const -> size_t {
  return links_.size();
}

/**
 * @brief Gets the next node by following the link at `level`.
 *
 * @param level index to the link.
 * @return std::shared_ptr<SkipNode> the next node, or `nullptr` if such node does not exist.
 */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::SkipNode::Next(size_t level) const
    -> std::shared_ptr<SkipNode> {
  if (level >= links_.size()) {
    return nullptr;
  }
  return links_[level];
}

/**
 * @brief Set the `node` to be linked at `level`.
 *
 * @param level index to the link.
 */
SKIPLIST_TEMPLATE_ARGUMENTS void SkipList<K, Compare, MaxHeight, Seed>::SkipNode::SetNext(
    size_t level, const std::shared_ptr<SkipNode> &node) {
  if (level >= links_.size()) {
    links_.resize(level + 1);
  }
  links_[level] = node;
}

/** @brief Returns a reference to the key stored in the node. */
SKIPLIST_TEMPLATE_ARGUMENTS auto SkipList<K, Compare, MaxHeight, Seed>::SkipNode::Key() const -> const K & {
  return key_;
}

// Below are explicit instantiation of template classes.
template class SkipList<int>;
template class SkipList<std::string>;
template class SkipList<int, std::greater<>>;
template class SkipList<int, std::less<>, 8>;

}  // namespace bustub
