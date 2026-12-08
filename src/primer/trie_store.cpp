//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// trie_store.cpp
//
// Identification: src/primer/trie_store.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "primer/trie_store.h"
#include "common/exception.h"

namespace bustub {

/**
 * @brief This function returns a ValueGuard object that holds a reference to the value in the trie. If
 * the key does not exist in the trie, it will return std::nullopt.
 */
template <class T>
auto TrieStore::Get(std::string_view key) -> std::optional<ValueGuard<T>> {
  // (1) 短暂持 root_lock_ 拷贝当前根后立即释放，不把读路径序列化
  Trie root;
  {
    std::lock_guard<std::mutex> lock(root_lock_);
    root = root_;
  }
  // (2) 在快照根上查找，不碰任何锁
  const T *value = root.Get<T>(key);
  if (value == nullptr) {
    return std::nullopt;
  }
  // (3) 根与值引用一起交给 ValueGuard，保证后续写操作不会使引用失效
  return ValueGuard<T>(std::move(root), *value);
}

/**
 * @brief This function will insert the key-value pair into the trie. If the key already exists in the
 * trie, it will overwrite the value.
 */
template <class T>
void TrieStore::Put(std::string_view key, T value) {
  // 写锁：全局只允许一个写者
  std::lock_guard<std::mutex> write_lock(write_lock_);
  Trie root;
  {
    std::lock_guard<std::mutex> lock(root_lock_);
    root = root_;
  }
  // 在旧根上做持久化 Put（可能阻塞于 MoveBlocked 的移动构造），此时不持有任何锁
  Trie new_root = root.Put<T>(key, std::move(value));
  {
    std::lock_guard<std::mutex> lock(root_lock_);
    root_ = std::move(new_root);
  }
}

/** @brief This function will remove the key-value pair from the trie. */
void TrieStore::Remove(std::string_view key) {
  std::lock_guard<std::mutex> write_lock(write_lock_);
  Trie root;
  {
    std::lock_guard<std::mutex> lock(root_lock_);
    root = root_;
  }
  Trie new_root = root.Remove(key);
  {
    std::lock_guard<std::mutex> lock(root_lock_);
    root_ = std::move(new_root);
  }
}

// Below are explicit instantiation of template functions.

template auto TrieStore::Get(std::string_view key) -> std::optional<ValueGuard<uint32_t>>;
template void TrieStore::Put(std::string_view key, uint32_t value);

template auto TrieStore::Get(std::string_view key) -> std::optional<ValueGuard<std::string>>;
template void TrieStore::Put(std::string_view key, std::string value);

// If your solution cannot compile for non-copy tests, you can remove the below lines to get partial score.

using Integer = std::unique_ptr<uint32_t>;

template auto TrieStore::Get(std::string_view key) -> std::optional<ValueGuard<Integer>>;
template void TrieStore::Put(std::string_view key, Integer value);

template auto TrieStore::Get(std::string_view key) -> std::optional<ValueGuard<MoveBlocked>>;
template void TrieStore::Put(std::string_view key, MoveBlocked value);

}  // namespace bustub
