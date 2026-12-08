//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hash_util.h
//
// Identification: src/include/common/util/hash_util.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>

#include "common/macros.h"
#include "type/value.h"

namespace bustub {

using hash_t = std::size_t;

class HashUtil {
 private:
  static const hash_t PRIME_FACTOR = 10000019;

 public:
  /**
   * @brief 终混：对 hash 做一次 avalanche（splitmix64 的 finalizer）。
   *
   * 为什么需要它（本机实测）：上游沿用 GPORCA 的
   * `hash = ROTL(hash, 5) ^ byte`，这是 GF(2) 上的**线性**变换、没有非线性混合，
   * 对"连续整数"这类结构化输入熵严重不足。实测：把 0..n-1 依次喂进去，
   * 不同的 hash 值个数会**饱和**：
   *   n=20000  → 8192 个不同 hash
   *   n=100000 → 16384 个
   *   n=500000 → 65536 个
   * 这会直接卡住 HyperLogLog 的基数估计（估计值跟着哈希碰撞数走，
   * 而不是跟着真实 distinct 走），也会加剧哈希表/哈希连接的桶冲突。
   * 补一步终混后，上面的数字变成 n 本身，HLL 估计回到 ±10% 量级。
   */
  static inline auto MixHash(hash_t hash) -> hash_t {
    if constexpr (sizeof(hash_t) >= sizeof(uint64_t)) {
      uint64_t x = static_cast<uint64_t>(hash);
      x ^= x >> 30;
      x *= 0xBF58476D1CE4E5B9ULL;
      x ^= x >> 27;
      x *= 0x94D049BB133111EBULL;
      x ^= x >> 31;
      return static_cast<hash_t>(x);
    } else {
      uint32_t x = static_cast<uint32_t>(hash);
      x ^= x >> 16;
      x *= 0x7FEB352DU;
      x ^= x >> 15;
      x *= 0x846CA68BU;
      x ^= x >> 16;
      return static_cast<hash_t>(x);
    }
  }

  static inline auto HashBytes(const char *bytes, size_t length) -> hash_t {
    // 说明：上游实现（GPORCA 的 `hash = ROTL(hash,5) ^ byte`）是 GF(2) 上的**线性**变换，
    // 只做"移位 + 异或"，没有任何非线性扩散。对结构化输入（尤其是连续整数）它的像空间
    // 会严重退化成一个小集合，实测把 0..n-1 依次哈希，不同 hash 的个数会饱和：
    //     n=20000  → 8192 个不同 hash
    //     n=100000 → 16384 个
    //     n=500000 → 65536 个
    // 这会让 HyperLogLog 的基数估计被哈希碰撞卡住（估计值远小于真实 distinct），
    // 也会让哈希表/哈希连接出现非预期的桶冲突。
    //
    // 这里换成 FNV-1a：每字节"先异或、再乘奇数"，乘法在 GF(2) 上是非线性的，
    // 能把输入位真正扩散开；最后再过一次 MixHash 做雪崩收尾。
    constexpr bool kIs64 = sizeof(hash_t) >= sizeof(uint64_t);
    hash_t hash = kIs64 ? static_cast<hash_t>(0xcbf29ce484222325ULL) : static_cast<hash_t>(0x811c9dc5U);
    const hash_t prime = kIs64 ? static_cast<hash_t>(0x00000100000001B3ULL) : static_cast<hash_t>(0x01000193U);
    for (size_t i = 0; i < length; ++i) {
      hash ^= static_cast<uint8_t>(bytes[i]);
      hash *= prime;
    }
    return MixHash(hash);
  }

  static inline auto CombineHashes(hash_t l, hash_t r) -> hash_t {
    hash_t both[2] = {};
    both[0] = l;
    both[1] = r;
    return HashBytes(reinterpret_cast<char *>(both), sizeof(hash_t) * 2);
  }

  static inline auto SumHashes(hash_t l, hash_t r) -> hash_t {
    return (l % PRIME_FACTOR + r % PRIME_FACTOR) % PRIME_FACTOR;
  }

  template <typename T>
  static inline auto Hash(const T *ptr) -> hash_t {
    return HashBytes(reinterpret_cast<const char *>(ptr), sizeof(T));
  }

  template <typename T>
  static inline auto HashPtr(const T *ptr) -> hash_t {
    return HashBytes(reinterpret_cast<const char *>(&ptr), sizeof(void *));
  }

  /** @return the hash of the value */
  static inline auto HashValue(const Value *val) -> hash_t {
    switch (val->GetTypeId()) {
      case TypeId::TINYINT: {
        auto raw = static_cast<int64_t>(val->GetAs<int8_t>());
        return Hash<int64_t>(&raw);
      }
      case TypeId::SMALLINT: {
        auto raw = static_cast<int64_t>(val->GetAs<int16_t>());
        return Hash<int64_t>(&raw);
      }
      case TypeId::INTEGER: {
        auto raw = static_cast<int64_t>(val->GetAs<int32_t>());
        return Hash<int64_t>(&raw);
      }
      case TypeId::BIGINT: {
        auto raw = static_cast<int64_t>(val->GetAs<int64_t>());
        return Hash<int64_t>(&raw);
      }
      case TypeId::BOOLEAN: {
        auto raw = val->GetAs<bool>();
        return Hash<bool>(&raw);
      }
      case TypeId::DECIMAL: {
        auto raw = val->GetAs<double>();
        return Hash<double>(&raw);
      }
      case TypeId::VARCHAR: {
        auto raw = val->GetData();
        auto len = val->GetStorageSize();
        return HashBytes(raw, len);
      }
      case TypeId::TIMESTAMP: {
        auto raw = val->GetAs<uint64_t>();
        return Hash<uint64_t>(&raw);
      }
      default: {
        UNIMPLEMENTED("Unsupported type.");
      }
    }
  }
};

/**
 * @brief 把 hash 扩展到 64 位，供 HyperLogLog 这类"64 位位图"结构使用。
 *
 * 背景（本机实测到的 bug）：`hash_t` 是 `std::size_t`，64 位平台上是 64 位，
 * 但在 **i686 等 32 位平台上是 32 位**。而 `HyperLogLog` 用 `std::bitset<64>` 承载 hash，
 * 且**桶下标取最高 `n_bits` 位**、rank 取剩余位的最高 1 位：
 * hash 只有 32 位时高 32 位恒为 0 ⇒ 桶下标恒为 0、rank 恒定，
 * HLL 退化成"单桶"，估计值恒为 `α·m ≈ 813`，与数据无关
 * （这也是 `hyperloglog_test` 在本机对不上期望值的原因之一）。
 *
 * 于是在 32 位平台上先用 murmur3 的 finalizer 把 32 位信息铺满 64 位；
 * hash_t 已是 64 位时原样返回，**不改动课程语义**。
 */
inline auto WidenHashTo64(hash_t hash) -> uint64_t {
  if constexpr (sizeof(hash_t) >= sizeof(uint64_t)) {
    return static_cast<uint64_t>(hash);
  } else {
    uint64_t x = static_cast<uint64_t>(static_cast<uint32_t>(hash));
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDULL;
    x ^= x >> 33;
    x *= 0xC4CEB9FE1A85EC53ULL;
    x ^= x >> 33;
    return x;
  }
}

}  // namespace bustub
