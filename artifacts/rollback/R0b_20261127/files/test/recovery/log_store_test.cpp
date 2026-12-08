//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_store_test.cpp
//
// 日志压缩的底座：LogStore 用 base index 表示"前缀已经进快照"，
// 逻辑下标（prev_log_index、x_index）不变，但内存里不再保留前缀。
//
//===----------------------------------------------------------------------===//

#include <vector>

#include "gtest/gtest.h"
#include "replication/log_store.h"

namespace bustub::replication {

namespace {

auto MakeEntry(int term, lsn_t lsn) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = lsn;
  entry.payload = "p" + std::to_string(lsn);
  return entry;
}

}  // namespace

TEST(LogStoreTest, AppendAndTruncate) {
  LogStore log;
  EXPECT_EQ(log.LastIndex(), 0);
  log.Append(MakeEntry(1, 1));
  log.Append(MakeEntry(1, 2));
  log.Append(MakeEntry(2, 3));
  EXPECT_EQ(log.LastIndex(), 3);
  EXPECT_EQ(log.TermAt(3), 2);
  EXPECT_EQ(log.TermAt(0), 0);

  log.TruncateFrom(2);  // 丢掉 index >= 2
  EXPECT_EQ(log.LastIndex(), 1);
  EXPECT_EQ(log.LastTerm(), 1);
}

TEST(LogStoreTest, CompactDropsPrefixButKeepsLogicalIndex) {
  LogStore log;
  for (int i = 1; i <= 5; i++) {
    log.Append(MakeEntry(1, i));
  }
  ASSERT_EQ(log.LastIndex(), 5);

  log.CompactTo(3);
  EXPECT_EQ(log.BaseIndex(), 3);
  EXPECT_EQ(log.BaseTerm(), 1);
  EXPECT_EQ(log.LastIndex(), 5) << "逻辑下标不能因为压缩而改变";
  EXPECT_EQ(log.Size(), 2U) << "内存里只剩 4、5 两条";
  EXPECT_EQ(log.TermAt(3), 1) << "base 的 term 必须保留（prev_log_term 要用）";
  EXPECT_EQ(log.Slice(1, 5).size(), 2U) << "前缀不在内存里，Slice 只能取到 4、5";

  // 压缩之后追加：下标继续往后走
  log.Append(MakeEntry(2, 6));
  EXPECT_EQ(log.LastIndex(), 6);
  EXPECT_EQ(log.TermAt(6), 2);
}

TEST(LogStoreTest, ResetToBaseRepresentsSnapshot) {
  LogStore log;
  log.Append(MakeEntry(1, 1));
  log.Append(MakeEntry(1, 2));
  log.ResetToBase(10, 3);  // 快照到 index 10 / term 3
  EXPECT_EQ(log.BaseIndex(), 10);
  EXPECT_EQ(log.LastIndex(), 10);
  EXPECT_EQ(log.Size(), 0U);
  EXPECT_EQ(log.TermAt(10), 3);
  EXPECT_EQ(log.TermAt(9), 0) << "已经压缩掉的下标不保证任期，只保证不越界";
}

}  // namespace bustub::replication
