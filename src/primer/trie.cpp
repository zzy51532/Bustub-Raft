//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// trie.cpp
//
// Identification: src/primer/trie.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "primer/trie.h"
#include <string_view>
#include "common/exception.h"

namespace bustub {

/**
 * @brief Get the value associated with the given key.
 * 1. If the key is not in the trie, return nullptr.
 * 2. If the key is in the trie but the type is mismatched, return nullptr.
 * 3. Otherwise, return the value.
 */
template <class T>
auto Trie::Get(std::string_view key) const -> const T * {
  if (root_ == nullptr) {
    return nullptr;
  }
  auto node = root_;
  for (char c : key) {
    auto it = node->children_.find(c);
    if (it == node->children_.end()) {
      return nullptr;
    }
    node = it->second;
  }
  if (!node->is_value_node_) {
    return nullptr;
  }
  auto *value_node = dynamic_cast<const TrieNodeWithValue<T> *>(node.get());
  if (value_node == nullptr) {
    return nullptr;
  }
  return value_node->value_.get();
}

/**
 * @brief Put a new key-value pair into the trie. If the key already exists, overwrite the value.
 * @return the new trie.
 */
template <class T>
auto Trie::Put(std::string_view key, T value) const -> Trie {
  // T 可能是不可拷贝类型（unique_ptr / MoveBlocked），只能 move 一次
  std::shared_ptr<T> value_ptr = std::make_shared<T>(std::move(value));

  // 空 key：直接改根——新根是带值结点，保留旧根的全部孩子
  if (key.empty()) {
    if (root_ == nullptr) {
      return Trie(std::make_shared<const TrieNodeWithValue<T>>(std::move(value_ptr)));
    }
    return Trie(std::make_shared<const TrieNodeWithValue<T>>(root_->children_, std::move(value_ptr)));
  }

  // 下行记录路径上每一对 (父结点, 字符)；字符覆盖 key 的全部字符，
  // 缺失的孩子记 nullptr，保证"全新路径"也能重建
  std::vector<std::pair<std::shared_ptr<const TrieNode>, char>> path;
  std::shared_ptr<const TrieNode> node = root_;
  for (size_t i = 0; i < key.size(); i++) {
    const char c = key[i];
    path.emplace_back(node, c);
    if (node == nullptr) {
      continue;
    }
    auto it = node->children_.find(c);
    node = (it == node->children_.end()) ? nullptr : it->second;
  }

  // node 现在是 key 末端字符对应的结点（若该路径完整存在）
  std::shared_ptr<const TrieNode> child;
  if (node != nullptr) {
    // key 已存在：新值结点保留旧末端结点的全部孩子（如 "11" 是 "111" 的前缀）
    child = std::make_shared<const TrieNodeWithValue<T>>(node->children_, value_ptr);
  } else {
    child = std::make_shared<const TrieNodeWithValue<T>>(std::move(value_ptr));
  }

  // 自底向上克隆路径上的父结点并替换孩子指针；父为 nullptr 时补单孩子普通结点
  for (auto it = path.rbegin(); it != path.rend(); ++it) {
    std::shared_ptr<const TrieNode> parent = it->first;
    if (parent == nullptr) {
      std::map<char, std::shared_ptr<const TrieNode>> children;
      children[it->second] = child;
      child = std::make_shared<const TrieNode>(std::move(children));
      continue;
    }
    auto new_parent = parent->Clone();
    new_parent->children_[it->second] = child;
    child = std::shared_ptr<const TrieNode>(std::move(new_parent));
  }
  return Trie(child);
}

/**
 * @brief Remove the key from the trie.
 * @return If the key does not exist, return the original trie. Otherwise, returns the new trie.
 */
auto Trie::Remove(std::string_view key) const -> Trie {
  if (root_ == nullptr) {
    return *this;
  }

  // 空 key：移除根的值；根还有孩子则退化为普通结点，否则整树为空
  if (key.empty()) {
    if (!root_->is_value_node_) {
      return *this;
    }
    if (root_->children_.empty()) {
      return Trie(nullptr);
    }
    return Trie(std::make_shared<const TrieNode>(root_->children_));
  }

  // 下行记录路径上每一对 (父结点, 字符)；任一字符缺失说明 key 不存在
  std::vector<std::pair<std::shared_ptr<const TrieNode>, char>> path;
  std::shared_ptr<const TrieNode> node = root_;
  for (size_t i = 0; i < key.size(); i++) {
    const char c = key[i];
    if (node == nullptr) {
      return *this;
    }
    auto it = node->children_.find(c);
    if (it == node->children_.end()) {
      return *this;
    }
    path.emplace_back(node, c);
    node = it->second;
  }
  // node 现在是 key 末端字符对应的结点；必须带值才能删除
  if (!node->is_value_node_) {
    return *this;
  }

  // 末端结点去掉值：有孩子则退化为普通 TrieNode，无孩子则整条分支可剪
  std::shared_ptr<const TrieNode> replacement =
      node->children_.empty() ? nullptr : std::make_shared<const TrieNode>(node->children_);

  // 自底向上克隆路径上的父结点并替换/删除孩子指针；无值且无孩子的结点一并剪除
  for (auto it = path.rbegin(); it != path.rend(); ++it) {
    std::shared_ptr<const TrieNode> parent = it->first;
    if (parent == nullptr) {
      std::map<char, std::shared_ptr<const TrieNode>> children;
      if (replacement != nullptr) {
        children[it->second] = replacement;
      }
      if (children.empty()) {
        replacement = nullptr;
      } else {
        replacement = std::make_shared<const TrieNode>(std::move(children));
      }
      continue;
    }
    auto new_parent = parent->Clone();
    if (replacement == nullptr) {
      new_parent->children_.erase(it->second);
    } else {
      new_parent->children_[it->second] = replacement;
    }
    if (new_parent->children_.empty() && !new_parent->is_value_node_) {
      replacement = nullptr;  // 该结点也变为可剪除
    } else {
      replacement = std::shared_ptr<const TrieNode>(std::move(new_parent));
    }
  }
  if (replacement == nullptr) {
    return Trie(nullptr);
  }
  return Trie(replacement);
}

// Below are explicit instantiation of template functions.
//
// Generally people would write the implementation of template classes and functions in the header file. However, we
// separate the implementation into a .cpp file to make things clearer. In order to make the compiler know the
// implementation of the template functions, we need to explicitly instantiate them here, so that they can be picked up
// by the linker.

template auto Trie::Put(std::string_view key, uint32_t value) const -> Trie;
template auto Trie::Get(std::string_view key) const -> const uint32_t *;

template auto Trie::Put(std::string_view key, uint64_t value) const -> Trie;
template auto Trie::Get(std::string_view key) const -> const uint64_t *;

template auto Trie::Put(std::string_view key, std::string value) const -> Trie;
template auto Trie::Get(std::string_view key) const -> const std::string *;

// If your solution cannot compile for non-copy tests, you can remove the below lines to get partial score.

using Integer = std::unique_ptr<uint32_t>;

template auto Trie::Put(std::string_view key, Integer value) const -> Trie;
template auto Trie::Get(std::string_view key) const -> const Integer *;

template auto Trie::Put(std::string_view key, MoveBlocked value) const -> Trie;
template auto Trie::Get(std::string_view key) const -> const MoveBlocked *;

}  // namespace bustub
