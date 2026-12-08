//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// orset.cpp
//
// Identification: src/primer/orset.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "primer/orset.h"
#include <algorithm>
#include <string>
#include <vector>
#include "common/exception.h"
#include "fmt/format.h"
#include "fmt/ranges.h"

namespace bustub {

/**
 * @brief Checks if an element is in the set.
 *
 * @param elem the element to check
 * @return true if the element is in the set, and false otherwise.
 */
template <typename T>
auto ORSet<T>::Contains(const T &elem) const -> bool {
  auto add_it = add_set_.find(elem);
  if (add_it == add_set_.end()) {
    return false;
  }
  auto rm_it = remove_set_.find(elem);
  if (rm_it == remove_set_.end()) {
    return true;
  }
  for (const auto &uid : add_it->second) {
    if (rm_it->second.find(uid) == rm_it->second.end()) {
      return true;
    }
  }
  return false;
}

/**
 * @brief Adds an element to the set.
 *
 * @param elem the element to add
 * @param uid unique token associated with the add operation.
 */
template <typename T>
void ORSet<T>::Add(const T &elem, uid_t uid) {
  add_set_[elem].insert(uid);
}

/**
 * @brief Removes an element from the set if it exists.
 *
 * @param elem the element to remove.
 */
template <typename T>
void ORSet<T>::Remove(const T &elem) {
  auto it = add_set_.find(elem);
  if (it == add_set_.end()) {
    return;
  }
  // 把该元素当前所有存活 uid 全部记为墓碑：只撤销这些 uid 对应的 add
  remove_set_[elem].insert(it->second.begin(), it->second.end());
}

/**
 * @brief Merge changes from another ORSet.
 *
 * @param other another ORSet
 */
template <typename T>
void ORSet<T>::Merge(const ORSet<T> &other) {
  for (const auto &[elem, uids] : other.add_set_) {
    add_set_[elem].insert(uids.begin(), uids.end());
  }
  for (const auto &[elem, uids] : other.remove_set_) {
    remove_set_[elem].insert(uids.begin(), uids.end());
  }
}

/**
 * @brief Gets all the elements in the set.
 *
 * @return all the elements in the set.
 */
template <typename T>
auto ORSet<T>::Elements() const -> std::vector<T> {
  std::vector<T> result;
  for (const auto &[elem, uids] : add_set_) {
    bool present = false;
    auto rm_it = remove_set_.find(elem);
    if (rm_it == remove_set_.end()) {
      present = true;
    } else {
      for (const auto &uid : uids) {
        if (rm_it->second.find(uid) == rm_it->second.end()) {
          present = true;
          break;
        }
      }
    }
    if (present) {
      result.push_back(elem);
    }
  }
  return result;
}

/**
 * @brief Gets a string representation of the set.
 *
 * @return a string representation of the set.
 */
template <typename T>
auto ORSet<T>::ToString() const -> std::string {
  auto elements = Elements();
  std::sort(elements.begin(), elements.end());
  return fmt::format("{{{}}}", fmt::join(elements, ", "));
}

template class ORSet<int>;
template class ORSet<std::string>;

}  // namespace bustub
