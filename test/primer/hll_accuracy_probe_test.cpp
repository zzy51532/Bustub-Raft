//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hll_accuracy_probe_test.cpp
//
// Identification: test/primer/hll_accuracy_probe_test.cpp
//
// 诊断用测试：直接测 HyperLogLog 的估计精度，并与真值对比。
// 目的是把"HLL 本身"与"统计子系统（TableStatistics / 优化器）"两层的误差分开定位。
//
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/util/hash_util.h"
#include "gtest/gtest.h"
#include "primer/hyperloglog.h"

namespace bustub {

namespace {

/** 用 n 个互不相同的值测试 HLL，返回估计值 / 真值 的比值。 */
auto ProbeRatio(size_t n, int16_t n_bits) -> double {
  HyperLogLog<int64_t> hll(n_bits);
  for (size_t i = 0; i < n; i++) {
    hll.AddElem(static_cast<int64_t>(i));
  }
  hll.ComputeCardinality();
  const auto est = static_cast<double>(hll.GetCardinality());
  return est / static_cast<double>(n);
}

}  // namespace

TEST(HllAccuracyProbe, RatioAcrossCardinalities) {
  // 判据（宽松但能抓住"退化"）：n ≥ 5000 时估计/真值必须落在 [0.5, 2.0]。
  // 一旦哈希退化成"像空间饱和"或 HLL 变成单桶（恒为 α·m ≈ 813），这个断言会立刻失败。
  const std::vector<size_t> sizes = {5000, 20000, 100000};
  for (const auto n : sizes) {
    const auto ratio = ProbeRatio(n, 10);
    std::printf("[HLL] n_bits=10 (m=1024) n=%-8zu est/true=%.3f\n", n, ratio);
    ASSERT_GT(ratio, 0.5) << "HLL 严重低估——检查哈希熵或桶下标计算（n=" << n << "）";
    ASSERT_LT(ratio, 2.0) << "HLL 严重高估——检查哈希熵或桶下标计算（n=" << n << "）";
  }
  std::fflush(stdout);
}

/** 直接检查"喂给 HLL 的哈希"本身的熵：若不同 hash 的个数远少于输入个数，
 *  HLL 再多桶也救不回来（估计值会被哈希碰撞卡住）。 */
TEST(HllAccuracyProbe, HashEntropy) {
  const std::vector<size_t> sizes = {1000, 5000, 20000, 100000, 500000};
  for (const auto n : sizes) {
    std::unordered_set<uint32_t> raw_hashes;
    std::unordered_set<uint64_t> widened;
    for (size_t i = 0; i < n; i++) {
      Value v(BIGINT, static_cast<int64_t>(i));
      const auto h = HashUtil::HashValue(&v);
      raw_hashes.insert(static_cast<uint32_t>(h));
      widened.insert(WidenHashTo64(h));
    }
    const auto ratio = static_cast<double>(raw_hashes.size()) / static_cast<double>(n);
    std::printf("[HASH] n=%-8zu distinct=%-8zu distinct_ratio=%.4f\n", n, raw_hashes.size(), ratio);
    // 32 位 hash 在 n ≤ 5e5 时理论碰撞期望 < 30 个，不同值个数应当≈n。
    ASSERT_GT(ratio, 0.99) << "哈希像空间饱和：n=" << n << " 只有 " << raw_hashes.size() << " 个不同 hash";
  }
  std::fflush(stdout);
}

}  // namespace bustub
