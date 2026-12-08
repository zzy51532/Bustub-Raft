//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hyperloglog.cpp
//
// Identification: src/primer/hyperloglog.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "primer/hyperloglog.h"
#include <cmath>

namespace bustub {

/** @brief Parameterized constructor. */
template <typename KeyType>
HyperLogLog<KeyType>::HyperLogLog(int16_t n_bits)
    : cardinality_(0),
      n_bits_(n_bits),
      num_buckets_((n_bits >= 0 && n_bits < 64) ? (size_t{1} << n_bits) : 0),
      counters_(num_buckets_, 0) {}

/**
 * @brief Function that computes binary.
 *
 * @param[in] hash
 * @returns binary of a given hash
 */
template <typename KeyType>
auto HyperLogLog<KeyType>::ComputeBinary(const uint64_t &hash) const -> std::bitset<BITSET_CAPACITY> {
  // 注意：参数是**拓宽到 64 位之后**的 hash。
  // 32 位平台（i686）上 hash_t 只有 32 位，若直接用它构造 bitset<64>，
  // 高 32 位恒为 0，而桶下标恰好取最高 n_bits 位 ⇒ 所有元素都落进 0 号桶，HLL 失效。
  // 拓宽由 AddElem 里的 WidenHashTo64() 完成（见 common/util/hash_util.h）。
  return std::bitset<BITSET_CAPACITY>(hash);
}

/**
 * @brief Function that computes leading zeros.
 *
 * @param[in] bset - binary values of a given bitset
 * @returns leading zeros of given binary set
 */
template <typename KeyType>
auto HyperLogLog<KeyType>::PositionOfLeftmostOne(const std::bitset<BITSET_CAPACITY> &bset) const -> uint64_t {
  // 从最高位（下标 63）向下扫描，返回 1 基的"从左数第几位"；全 0 返回 65
  for (int i = BITSET_CAPACITY - 1; i >= 0; i--) {
    if (bset.test(static_cast<size_t>(i))) {
      return BITSET_CAPACITY - static_cast<uint64_t>(i);
    }
  }
  return BITSET_CAPACITY + 1;
}

/**
 * @brief Adds a value into the HyperLogLog.
 *
 * @param[in] val - value that's added into hyperloglog
 */
template <typename KeyType>
auto HyperLogLog<KeyType>::AddElem(KeyType val) -> void {
  std::lock_guard<std::mutex> lock(mutex_);
  if (num_buckets_ == 0) {
    return;
  }
  const auto hash = WidenHashTo64(CalculateHash(val));
  const auto bset = ComputeBinary(hash);
  // 桶下标 = hash 的最高 n_bits 位（n_bits == 0 时恒为 0，规避 >>64 的 UB）
  const size_t index = (n_bits_ == 0) ? 0 : static_cast<size_t>((bset >> (BITSET_CAPACITY - n_bits_)).to_ullong());
  // rank = 去掉最高 n_bits 位后，剩余位中"从左数第一个 1"的 1 基位置
  const uint64_t rank = PositionOfLeftmostOne(bset << n_bits_);
  if (rank > counters_[index]) {
    counters_[index] = rank;
  }
}

/**
 * @brief Function that computes cardinality.
 */
template <typename KeyType>
auto HyperLogLog<KeyType>::ComputeCardinality() -> void {
  std::lock_guard<std::mutex> lock(mutex_);
  if (num_buckets_ == 0) {
    cardinality_ = 0;
    return;
  }
  double sum = 0;
  for (const auto &c : counters_) {
    sum += std::pow(2.0, -static_cast<double>(c));
  }
  // HLL 估计式：alpha * m^2 / sum(2^-M)；空桶 M=0 贡献 2^0 = 1
  cardinality_ = static_cast<size_t>(CONSTANT * static_cast<double>(num_buckets_) * static_cast<double>(num_buckets_) /
                                     sum);
}

template class HyperLogLog<int64_t>;
template class HyperLogLog<std::string>;

}  // namespace bustub
