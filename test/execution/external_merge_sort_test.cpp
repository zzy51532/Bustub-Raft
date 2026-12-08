//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// external_merge_sort_test.cpp
//
// Identification: test/execution/external_merge_sort_test.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "common/bustub_instance.h"
#include "execution/executors/external_merge_sort_executor.h"
#include "gtest/gtest.h"

namespace bustub {

static const std::filesystem::path db_fname("test_ems.bustub");
static const std::filesystem::path log_fname("test_ems.log");

/** 把 db.file 与它的 .log 一起清掉（Windows 上必须先关掉文件句柄）。 */
static void CleanUp() {
  remove(db_fname);
  remove(log_fname);
}

class ExternalMergeSortTest : public ::testing::Test {
 protected:
  void SetUp() override { CleanUp(); }

  void TearDown() override {
    // 复原默认的"每个有序段元组数上限"，避免影响其它用例。
    ExternalMergeSortExecutor<2>::SetTuplesPerRunLimit(kDefaultRunLimit);
    CleanUp();
  }

  static constexpr size_t kDefaultRunLimit = 4096;

  /** 建一张有 n 行、按给定顺序插入的表。 */
  static void PrepareTable(BusTubInstance *bustub, const std::vector<int> &values) {
    auto writer = StringVectorWriter();
    bustub->ExecuteSql("create table t(v1 int)", writer);
    for (size_t i = 0; i < values.size(); i += 20) {
      std::string sql = "insert into t values ";
      for (size_t j = i; j < std::min(i + 20, values.size()); j++) {
        if (j != i) {
          sql += ", ";
        }
        sql += "(" + std::to_string(values[j]) + ")";
      }
      bustub->ExecuteSql(sql, writer);
    }
  }

  /** 执行 `select v1 from t order by v1`，返回结果列。 */
  static auto RunOrderBy(BusTubInstance *bustub, size_t run_limit) -> std::vector<int> {
    ExternalMergeSortExecutor<2>::SetTuplesPerRunLimit(run_limit);
    auto writer = StringVectorWriter();
    bustub->ExecuteSql("select v1 from t order by v1", writer);
    std::vector<int> out;
    out.reserve(writer.values_.size());
    for (const auto &row : writer.values_) {
      out.push_back(std::stoi(row[0]));
    }
    return out;
  }
};

/**
 * 把每个有序段的内存上限压到 3 个元组，强制走"溢写到 IntermediateResultPage
 * + 多轮 2 路归并"的路径，并校验结果与"全内存排序"完全一致。
 */
// NOLINTNEXTLINE
TEST_F(ExternalMergeSortTest, SpillAndMerge) {
  constexpr int kRowCount = 101;
  std::vector<int> values(kRowCount);
  std::iota(values.begin(), values.end(), 1);
  std::mt19937 rng(15445);
  std::shuffle(values.begin(), values.end(), rng);  // 打乱插入顺序

  auto bustub = std::make_unique<BusTubInstance>(db_fname);
  PrepareTable(bustub.get(), values);

  // 对照组：run 上限很大 → 完全不溢写（内存快路径）
  const auto in_memory = RunOrderBy(bustub.get(), kDefaultRunLimit);
  ASSERT_EQ(in_memory.size(), static_cast<size_t>(kRowCount));
  ASSERT_TRUE(std::is_sorted(in_memory.begin(), in_memory.end()));

  // 实验组：run 上限压到 3 → 101 行会产生 34 个有序段，经历多轮 2 路归并
  const auto spilled = RunOrderBy(bustub.get(), 3);
  ASSERT_EQ(spilled.size(), static_cast<size_t>(kRowCount));
  EXPECT_TRUE(std::is_sorted(spilled.begin(), spilled.end()));
  EXPECT_EQ(spilled, in_memory) << "溢写 + 归并的结果必须与内存排序完全一致";
  EXPECT_EQ(spilled.front(), 1);
  EXPECT_EQ(spilled.back(), kRowCount);

  bustub.reset();
}

/** 边界：空表、单行、以及行数正好等于 run 上限。 */
// NOLINTNEXTLINE
TEST_F(ExternalMergeSortTest, EdgeCases) {
  {
    auto bustub = std::make_unique<BusTubInstance>(db_fname);
    auto writer = StringVectorWriter();
    bustub->ExecuteSql("create table t(v1 int)", writer);
    EXPECT_TRUE(RunOrderBy(bustub.get(), 3).empty());
    bustub.reset();
  }
  CleanUp();

  {
    auto bustub = std::make_unique<BusTubInstance>(db_fname);
    PrepareTable(bustub.get(), {42});
    auto out = RunOrderBy(bustub.get(), 1);
    ASSERT_EQ(out.size(), 1U);
    EXPECT_EQ(out[0], 42);
    bustub.reset();
  }
  CleanUp();

  {
    auto bustub = std::make_unique<BusTubInstance>(db_fname);
    std::vector<int> values = {5, 3, 9, 1, 7, 2, 8, 4, 6, 0};
    PrepareTable(bustub.get(), values);
    std::sort(values.begin(), values.end());
    EXPECT_EQ(RunOrderBy(bustub.get(), 5), values);  // 正好两段，触发一次归并
    bustub.reset();
  }
}

/** ORDER BY ... DESC 也必须走同一套溢写路径并保持正确。 */
// NOLINTNEXTLINE
TEST_F(ExternalMergeSortTest, OrderByDescWithSpill) {
  std::vector<int> values(50);
  std::iota(values.begin(), values.end(), 1);
  std::mt19937 rng(645);
  std::shuffle(values.begin(), values.end(), rng);

  auto bustub = std::make_unique<BusTubInstance>(db_fname);
  PrepareTable(bustub.get(), values);

  ExternalMergeSortExecutor<2>::SetTuplesPerRunLimit(4);
  auto writer = StringVectorWriter();
  bustub->ExecuteSql("select v1 from t order by v1 desc", writer);
  std::vector<int> out;
  for (const auto &row : writer.values_) {
    out.push_back(std::stoi(row[0]));
  }
  ASSERT_EQ(out.size(), 50U);
  EXPECT_TRUE(std::is_sorted(out.begin(), out.end(), std::greater<int>()));
  EXPECT_EQ(out.front(), 50);
  EXPECT_EQ(out.back(), 1);

  bustub.reset();
}

}  // namespace bustub
