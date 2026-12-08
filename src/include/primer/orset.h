//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// orset.h
//
// Identification: src/include/primer/orset.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bustub {

/** @brief Unique ID type. */
using uid_t = int64_t;

/** @brief The observed remove set datatype. */
template <typename T>
class ORSet {
 public:
  ORSet() = default;

  auto Contains(const T &elem) const -> bool;

  void Add(const T &elem, uid_t uid);

  void Remove(const T &elem);

  void Merge(const ORSet<T> &other);

  auto Elements() const -> std::vector<T>;

  auto ToString() const -> std::string;

 private:
  /** @brief add set：元素 -> 存活 uid 集合 */
  std::unordered_map<T, std::unordered_set<uid_t>> add_set_;
  /** @brief remove set：元素 -> 被撤销（墓碑）的 uid 集合 */
  std::unordered_map<T, std::unordered_set<uid_t>> remove_set_;
};

}  // namespace bustub
