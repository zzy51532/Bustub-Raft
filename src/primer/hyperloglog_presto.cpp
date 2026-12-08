//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hyperloglog_presto.cpp
//
// Identification: src/primer/hyperloglog_presto.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "primer/hyperloglog_presto.h"
#include <cmath>

namespace bustub {

/** @brief Parameterized constructor. */
template <typename KeyType>
HyperLogLogPresto<KeyType>::HyperLogLogPresto(int16_t n_leading_bits)
    : cardinality_(0),
      dense_bucket_((n_leading_bits >= 0 && n_leading_bits < 64) ? (size_t{1} << n_leading_bits) : 0),
      n_leading_bits_(n_leading_bits),
      num_buckets_((n_leading_bits >= 0 && n_leading_bits < 64) ? (size_t{1} << n_leading_bits) : 0) {}

/** @brief Element is added for HLL calculation. */
template <typename KeyType>
auto HyperLogLogPresto<KeyType>::AddElem(KeyType val) -> void {
  std::lock_guard<std::mutex> lock(mutex_);
  if (num_buckets_ == 0) {
    return;
  }
  // 32 位平台（i686）上 hash_t 只有 32 位，而下面按 64 位取桶下标 / 算 rank，
  // 不拓宽会让所有元素落进 0 号桶（详见 common/util/hash_util.h 的 WidenHashTo64）。
  const auto hash = WidenHashTo64(CalculateHash(val));
  // 桶下标 = hash 的最高 n_leading_bits 位（n_leading_bits == 0 时恒为 0）
  const uint64_t index = (n_leading_bits_ == 0) ? 0 : (hash >> static_cast<uint64_t>(64 - n_leading_bits_));

  // 寄存器值 = 从最低位数起第一个 1 的位置（0 基，即尾部零个数），
  // 上界 hashSize = 64 - n_leading_bits_（hash 全 0 / tz 触顶时取 hashSize）
  const size_t hash_size = static_cast<size_t>(64 - n_leading_bits_);
  uint64_t h = hash;
  uint64_t pos = 0;
  while ((h & 1) == 0 && pos < hash_size) {
    h >>= 1;
    pos++;
  }

  // 7 位寄存器：低 4 位 dense、高 3 位 overflow，按桶取最大值
  const uint64_t old = dense_bucket_[index].to_ullong() |
                       (static_cast<uint64_t>(GetOverflowBucketofIndex(index).to_ullong()) << DENSE_BUCKET_SIZE);
  const uint64_t value = (pos > old) ? pos : old;
  dense_bucket_[index] = std::bitset<DENSE_BUCKET_SIZE>(value & 0xF);
  overflow_bucket_[index] = std::bitset<OVERFLOW_BUCKET_SIZE>((value >> DENSE_BUCKET_SIZE) & 0x7);
}

/** @brief Function to compute cardinality. */
template <typename T>
auto HyperLogLogPresto<T>::ComputeCardinality() -> void {
  std::lock_guard<std::mutex> lock(mutex_);
  if (num_buckets_ == 0) {
    cardinality_ = 0;
    return;
  }
  const size_t hash_size = static_cast<size_t>(64 - n_leading_bits_);
  double sum = 0;
  for (size_t i = 0; i < num_buckets_; i++) {
    const uint64_t r = dense_bucket_[i].to_ullong() |
                       (static_cast<uint64_t>(GetOverflowBucketofIndex(i).to_ullong()) << DENSE_BUCKET_SIZE);
    // 归一化：R >= hashSize - 1（含 hash 全 0 的 R == hashSize）时按 hashSize 计，否则按 R 计
    const uint64_t m = (r >= hash_size - 1) ? hash_size : r;
    sum += std::pow(2.0, -static_cast<double>(m));
  }
  cardinality_ = static_cast<uint64_t>(CONSTANT * static_cast<double>(num_buckets_) * static_cast<double>(num_buckets_) /
                                       sum);
}

template class HyperLogLogPresto<int64_t>;
template class HyperLogLogPresto<std::string>;
}  // namespace bustub
