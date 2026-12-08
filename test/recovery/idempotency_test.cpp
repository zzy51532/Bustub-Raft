//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// idempotency_test.cpp
//
// P0-6：客户端重试去重。网络超时后客户端会重发同一个 (client_id, seq)，
// 复制层必须"返回第一次的下标 + 不写第二条"，否则重试就会变成重复写。
//
//===----------------------------------------------------------------------===//

#include <string>

#include "gtest/gtest.h"
#include "legacy/replication/replicated_wal.h"

// P4b：本文件回归的是 legacy 的进程内 Raft harness `ReplicatedWal`（已标 [[deprecated]]：
// 仅测试保留，生产 target 不链接）。它的进程内同步复制语义无法机械迁移到 ReplicaServer
// 的 socket 语义，因此测试保留，并在本 TU 内局部关闭 deprecation 警告。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

namespace bustub::replication {

TEST(IdempotencyTest, DuplicateSeqReturnsSameIndexAndDoesNotGrowLog) {
  ReplicatedWal wal{3};
  const int first = wal.AppendWithSeq(7, 1, "payload-a", 1);
  ASSERT_EQ(first, 1);
  EXPECT_EQ(wal.LogSize(0), 1);

  const int retry = wal.AppendWithSeq(7, 1, "payload-a", 1);
  EXPECT_EQ(retry, first) << "重复请求必须返回第一次的下标";
  EXPECT_EQ(wal.LogSize(0), 1) << "重复请求不能在日志里产生第二条记录";

  // 甚至 payload 不一样也照样去重：以 (client_id, seq) 为准。
  const int conflicting_retry = wal.AppendWithSeq(7, 1, "payload-other", 1);
  EXPECT_EQ(conflicting_retry, first);
  EXPECT_EQ(wal.LogSize(0), 1);
}

TEST(IdempotencyTest, NextSeqAppendsNewEntry) {
  ReplicatedWal wal{3};
  EXPECT_EQ(wal.AppendWithSeq(7, 1, "a", 1), 1);
  EXPECT_EQ(wal.AppendWithSeq(7, 2, "b", 2), 2);
  EXPECT_EQ(wal.AppendWithSeq(7, 3, "c", 3), 3);
  EXPECT_EQ(wal.LogSize(0), 3);
}

TEST(IdempotencyTest, DifferentClientsDoNotCollide) {
  ReplicatedWal wal{3};
  EXPECT_EQ(wal.AppendWithSeq(1, 1, "a", 1), 1);
  EXPECT_EQ(wal.AppendWithSeq(2, 1, "b", 2), 2) << "不同 client 的同一个 seq 是两条独立请求";
  EXPECT_EQ(wal.LogSize(0), 2);
}

TEST(IdempotencyTest, DedupWorksInAsyncMode) {
  ReplicatedWal wal{3};
  wal.SetAsync(true);
  const int first = wal.AppendWithSeq(9, 1, "async", 1);
  ASSERT_GE(first, 1);
  EXPECT_EQ(wal.AppendWithSeq(9, 1, "async", 1), first);
  EXPECT_EQ(wal.LogSize(0), 1);
  EXPECT_TRUE(wal.WaitCommittedLsn(1, 5000));
}

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
