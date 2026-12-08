//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// count_min_sketch.cpp
//
// Identification: src/primer/count_min_sketch.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "primer/count_min_sketch.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <stdexcept>
#include <string>

namespace bustub {

/**
 * Constructor for the count-min sketch.
 *
 * @param width The width of the sketch matrix.
 * @param depth The depth of the sketch matrix.
 * @throws std::invalid_argument if width or depth are zero.
 */
template <typename KeyType>
CountMinSketch<KeyType>::CountMinSketch(uint32_t width, uint32_t depth) : width_(width), depth_(depth) {
  if (width_ == 0 || depth_ == 0) {
    throw std::invalid_argument("CountMinSketch dimensions must be positive.");
  }

  InitializeCounters();

  /** @spring2026 PLEASE DO NOT MODIFY THE FOLLOWING */
  // Initialize seeded hash functions
  hash_functions_.reserve(depth_);
  for (size_t i = 0; i < depth_; i++) {
    hash_functions_.push_back(this->HashFunction(i));
  }
}

template <typename KeyType>
CountMinSketch<KeyType>::CountMinSketch(CountMinSketch &&other) noexcept : width_(other.width_), depth_(other.depth_) {
  counters_ = std::move(other.counters_);
  InitializeHashFunctions();

  other.width_ = 0;
  other.depth_ = 0;
  other.hash_functions_.clear();
}

template <typename KeyType>
auto CountMinSketch<KeyType>::operator=(CountMinSketch &&other) noexcept -> CountMinSketch & {
  if (this == &other) {
    return *this;
  }

  width_ = other.width_;
  depth_ = other.depth_;
  counters_ = std::move(other.counters_);
  InitializeHashFunctions();

  other.width_ = 0;
  other.depth_ = 0;
  other.hash_functions_.clear();
  return *this;
}

template <typename KeyType>
void CountMinSketch<KeyType>::Insert(const KeyType &item) {
  for (uint32_t row = 0; row < depth_; row++) {
    const size_t column = hash_functions_[row](item);
    counters_[row][column].fetch_add(1, std::memory_order_relaxed);
  }
}

template <typename KeyType>
void CountMinSketch<KeyType>::Merge(const CountMinSketch<KeyType> &other) {
  if (width_ != other.width_ || depth_ != other.depth_) {
    throw std::invalid_argument("Incompatible CountMinSketch dimensions for merge.");
  }
  for (uint32_t row = 0; row < depth_; row++) {
    for (uint32_t column = 0; column < width_; column++) {
      counters_[row][column].fetch_add(other.counters_[row][column].load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
    }
  }
}

template <typename KeyType>
auto CountMinSketch<KeyType>::Count(const KeyType &item) const -> uint32_t {
  if (depth_ == 0 || width_ == 0) {
    return 0;
  }

  uint32_t estimate = std::numeric_limits<uint32_t>::max();
  for (uint32_t row = 0; row < depth_; row++) {
    const size_t column = hash_functions_[row](item);
    estimate = std::min(estimate, counters_[row][column].load(std::memory_order_relaxed));
  }
  return estimate;
}

template <typename KeyType>
void CountMinSketch<KeyType>::Clear() {
  for (uint32_t row = 0; row < depth_; row++) {
    for (uint32_t column = 0; column < width_; column++) {
      counters_[row][column].store(0, std::memory_order_relaxed);
    }
  }
}

template <typename KeyType>
auto CountMinSketch<KeyType>::TopK(uint16_t k, const std::vector<KeyType> &candidates)
    -> std::vector<std::pair<KeyType, uint32_t>> {
  std::vector<std::pair<KeyType, uint32_t>> ranked;
  ranked.reserve(candidates.size());
  for (const auto &candidate : candidates) {
    ranked.emplace_back(candidate, Count(candidate));
  }

  std::stable_sort(ranked.begin(), ranked.end(),
                   [](const auto &lhs, const auto &rhs) { return lhs.second > rhs.second; });
  if (ranked.size() > k) {
    ranked.resize(k);
  }
  return ranked;
}

template <typename KeyType>
void CountMinSketch<KeyType>::InitializeCounters() {
  counters_.clear();
  counters_.reserve(depth_);
  for (uint32_t row = 0; row < depth_; row++) {
    auto counters = std::make_unique<std::atomic<uint32_t>[]>(width_);
    for (uint32_t column = 0; column < width_; column++) {
      counters[column].store(0, std::memory_order_relaxed);
    }
    counters_.push_back(std::move(counters));
  }
}

template <typename KeyType>
void CountMinSketch<KeyType>::InitializeHashFunctions() {
  hash_functions_.clear();
  hash_functions_.reserve(depth_);
  for (size_t row = 0; row < depth_; row++) {
    hash_functions_.push_back(this->HashFunction(row));
  }
}

// Explicit instantiations for all types used in tests
template class CountMinSketch<std::string>;
template class CountMinSketch<int64_t>;  // For int64_t tests
template class CountMinSketch<int>;      // This covers both int and int32_t
}  // namespace bustub
