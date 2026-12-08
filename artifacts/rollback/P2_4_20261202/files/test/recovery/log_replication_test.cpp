//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_replication_test.cpp
//
// Identification: test/recovery/log_replication_test.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/bustub_instance.h"
#include "common/config.h"
#include "common/exception.h"
#include "concurrency/transaction_manager.h"
#include "gtest/gtest.h"
#include "recovery/log_manager.h"
#include "recovery/log_record.h"
#include "replication/replicated_wal.h"
#include "replication/tcp_transport.h"
#include "storage/disk/disk_manager.h"
#include "storage/table/tuple.h"
#include "type/value_factory.h"

// P4b：本文件回归的是 legacy 的进程内 Raft harness `ReplicatedWal`（已标 [[deprecated]]：
// 仅测试保留，生产 target 不链接）。它把 BusTub LogManager 的 WAL 记录接到进程内 Raft，
// 语义无法机械迁移到 ReplicaServer 的 socket 语义，因此测试保留，并在本 TU 内局部关闭
// deprecation 警告。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

namespace bustub {

static const std::filesystem::path rep_log_fname("test_logreplication.log");

static void Step(const char *msg) { std::cout << "[STEP] " << msg << std::endl; }

/** 构造一条 INSERT 类型的日志记录（内容不重要，重点是它被序列化后进入复制日志）。 */
static auto MakeInsert(lsn_t prev_lsn, int32_t value, Schema *schema) -> std::unique_ptr<LogRecord> {
  std::vector<Value> values;
  values.emplace_back(ValueFactory::GetIntegerValue(value));
  Tuple tuple{values, schema};
  RID rid{0, static_cast<uint32_t>(value)};
  return std::make_unique<LogRecord>(1, prev_lsn, LogRecordType::INSERT, rid, tuple);
}

/**
 * 场景 1：接上复制层后，AppendLogRecord 返回的 LSN 必须在多数派上落地。
 * 3 副本 → 期望三个副本的日志长度一致，且 commitIndex 追平日志末尾。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, AppendsAreReplicatedToMajority) {

  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};

  DiskManager disk_manager{rep_log_fname};
  LogManager log_manager{&disk_manager};
  replication::ReplicatedWal wal{3};
  log_manager.AttachReplicatedWal(&wal);

  Step("append 20 records through LogManager (each wait for a majority)");
  lsn_t last_lsn = INVALID_LSN;
  for (int32_t i = 0; i < 20; i++) {
    auto record = MakeInsert(last_lsn, i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN) << "record " << i << " was not committed by a majority";
  }

  EXPECT_EQ(wal.NumReplicas(), 3);
  EXPECT_GE(wal.CommittedLsn(), last_lsn);
  EXPECT_EQ(log_manager.GetReplicatedCommittedLsn(), wal.CommittedLsn());

  // 三副本日志一致：dummy + 20 条
  EXPECT_EQ(wal.LogSize(0), 20);
  EXPECT_EQ(wal.LogSize(1), 20);
  EXPECT_EQ(wal.LogSize(2), 20);
  // 提交位置追平（每条都等到多数派才返回）
  EXPECT_EQ(wal.CommitIndex(0), 20);
  EXPECT_EQ(wal.CommitIndex(1), 20);
  EXPECT_EQ(wal.CommitIndex(2), 20);

}

/**
 * 场景 2：leader 崩溃后重新选主；已提交的日志必须在新 leader 上继续存在。
 * 随后重启旧 leader，它应当被追平。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, LeaderFailoverKeepsCommittedLog) {

  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};

  DiskManager disk_manager{rep_log_fname};
  LogManager log_manager{&disk_manager};
  replication::ReplicatedWal wal{3};
  log_manager.AttachReplicatedWal(&wal);

  Step("commit 10 records");
  lsn_t last_lsn = INVALID_LSN;
  for (int32_t i = 0; i < 10; i++) {
    auto record = MakeInsert(last_lsn, i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN);
  }
  const int old_leader = wal.LeaderId();
  ASSERT_GE(old_leader, 0);
  EXPECT_EQ(wal.LogSize(old_leader), 10);

  Step("kill the leader, then commit 5 more (a new leader must be elected)");
  wal.KillLeader();
  for (int32_t i = 0; i < 5; i++) {
    auto record = MakeInsert(last_lsn, 100 + i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN) << "no progress after leader failure";
  }
  const int new_leader = wal.LeaderId();
  ASSERT_GE(new_leader, 0);
  EXPECT_NE(new_leader, old_leader);
  EXPECT_GE(wal.Elections(), 2) << "a second election should have happened";
  EXPECT_GE(wal.CommittedLsn(), last_lsn);

  // 两个存活副本长度一致，且都没有丢已提交的条目
  int alive_a = -1;
  int alive_b = -1;
  for (int i = 0; i < 3; i++) {
    if (i == old_leader) {
      continue;
    }
    if (alive_a == -1) {
      alive_a = i;
    } else {
      alive_b = i;
    }
  }
  ASSERT_GE(alive_a, 0);
  ASSERT_GE(alive_b, 0);
  EXPECT_EQ(wal.LogSize(alive_a), 15);
  EXPECT_EQ(wal.LogSize(alive_b), 15);

  Step("restart the old leader; it must catch up");
  wal.RestartReplica(old_leader);
  auto record = MakeInsert(last_lsn, 999, &schema);
  last_lsn = log_manager.AppendLogRecord(record.get());
  ASSERT_NE(last_lsn, INVALID_LSN);
  EXPECT_EQ(wal.LogSize(old_leader), wal.LogSize(new_leader));
  EXPECT_EQ(wal.CommitIndex(old_leader), wal.LogSize(old_leader));

}

/**
 * 场景 3：follower 掉线期间继续提交，重启后必须通过 AppendEntries 追上
 * （日志匹配 + 冲突截断 + 快速回退）。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, RestartedFollowerCatchesUp) {

  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};

  DiskManager disk_manager{rep_log_fname};
  LogManager log_manager{&disk_manager};
  replication::ReplicatedWal wal{3};
  log_manager.AttachReplicatedWal(&wal);

  lsn_t last_lsn = INVALID_LSN;
  for (int32_t i = 0; i < 5; i++) {
    auto record = MakeInsert(last_lsn, i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN);
  }
  const int leader = wal.LeaderId();
  ASSERT_GE(leader, 0);
  const int victim = (leader + 1) % 3;

  Step("disconnect a follower, keep committing on the remaining majority");
  wal.KillReplica(victim);
  for (int32_t i = 0; i < 15; i++) {
    auto record = MakeInsert(last_lsn, 200 + i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN);
  }
  EXPECT_EQ(wal.LogSize(victim), 5);  // it missed everything after the 5th entry
  EXPECT_EQ(wal.LogSize(leader), 20);

  Step("reconnect the follower; one more append should pull it back in sync");
  wal.RestartReplica(victim);
  auto record = MakeInsert(last_lsn, 999, &schema);
  last_lsn = log_manager.AppendLogRecord(record.get());
  ASSERT_NE(last_lsn, INVALID_LSN);
  EXPECT_EQ(wal.LogSize(victim), wal.LogSize(leader));
  EXPECT_EQ(wal.CommitIndex(victim), wal.LogSize(victim));

}

/**
 * 场景 4：只有 1/3 副本存活时，不能承诺持久性 —— AppendLogRecord 必须失败，
 * 且已提交的 LSN 不得前进。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, NoMajorityMeansNoCommit) {

  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};

  DiskManager disk_manager{rep_log_fname};
  LogManager log_manager{&disk_manager};
  replication::ReplicatedWal wal{3};
  log_manager.AttachReplicatedWal(&wal);

  lsn_t last_lsn = INVALID_LSN;
  for (int32_t i = 0; i < 3; i++) {
    auto record = MakeInsert(last_lsn, i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN);
  }
  const int leader = wal.LeaderId();
  ASSERT_GE(leader, 0);

  Step("kill both followers: no quorum left");
  for (int i = 0; i < 3; i++) {
    if (i != leader) {
      wal.KillReplica(i);
    }
  }
  EXPECT_EQ(wal.AliveCount(), 1);
  wal.SetTimeoutMs(200);

  const lsn_t committed_before = wal.CommittedLsn();
  auto record = MakeInsert(last_lsn, 777, &schema);
  const lsn_t result = log_manager.AppendLogRecord(record.get());

  Step("append with no quorum must fail instead of lying about durability");
  EXPECT_EQ(result, INVALID_LSN);
  EXPECT_EQ(wal.CommittedLsn(), committed_before);
}

/**
 * 场景 5（MVP 步骤 1）：事务提交接上复制确认。
 * Commit 返回时，COMMIT 日志记录必须已在多数派持久化；没有多数派时提交必须失败。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, TransactionCommitWaitsForReplication) {
  // 内存实例：自带 LogManager / TransactionManager
  BusTubInstance instance{128};
  replication::ReplicatedWal wal{3};
  instance.log_manager_->AttachReplicatedWal(&wal);
  instance.log_manager_->RunFlushThread();  // enable_logging = true，Commit 才会写 WAL

  Step("commit a transaction: it must return only after the COMMIT record is on a majority");
  auto *txn = instance.txn_manager_->Begin();
  ASSERT_NE(txn, nullptr);
  ASSERT_TRUE(instance.txn_manager_->Commit(txn));
  EXPECT_NE(wal.CommittedLsn(), INVALID_LSN);
  EXPECT_EQ(wal.LogSize(0), wal.LogSize(1));
  EXPECT_EQ(wal.LogSize(1), wal.LogSize(2));
  EXPECT_GE(wal.CommitIndex(wal.LeaderId()), 1);

  Step("kill both followers: commit must fail instead of claiming durability");
  const int leader = wal.LeaderId();
  ASSERT_GE(leader, 0);
  for (int i = 0; i < 3; i++) {
    if (i != leader) {
      wal.KillReplica(i);
    }
  }
  auto *txn2 = instance.txn_manager_->Begin();
  ASSERT_NE(txn2, nullptr);
  EXPECT_FALSE(instance.txn_manager_->Commit(txn2));
  EXPECT_EQ(txn2->GetTransactionState(), TransactionState::ABORTED);
}

/**
 * 场景 6（MVP 步骤 2）：异步复制 / 提交队列。
 * Append 只入队立即返回；后台 worker 批量复制；durability 由 WaitCommittedLsn 观察。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, AsyncReplicationCommitsAfterWait) {
  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};

  DiskManager disk_manager{rep_log_fname};
  LogManager log_manager{&disk_manager};
  replication::ReplicatedWal wal{3};
  wal.SetAsync(true);  // 提交队列模式
  log_manager.AttachReplicatedWal(&wal);

  Step("append 200 records: Append returns immediately (enqueue only)");
  lsn_t last_lsn = INVALID_LSN;
  for (int32_t i = 0; i < 200; i++) {
    auto record = MakeInsert(last_lsn, i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN);
  }

  Step("durability is observed through WaitCommittedLsn");
  ASSERT_TRUE(wal.WaitCommittedLsn(last_lsn, 5000));
  EXPECT_GE(wal.CommittedLsn(), last_lsn);
  EXPECT_EQ(wal.LogSize(0), wal.LogSize(1));
  EXPECT_EQ(wal.LogSize(1), wal.LogSize(2));
  EXPECT_EQ(wal.LogSize(0), 200);
  EXPECT_EQ(wal.CommitIndex(wal.LeaderId()), 200);
}

/**
 * 场景 7（MVP 步骤 2）：同步 vs 异步的"复制轮次"对比。
 * 同步模式每条记录一轮 AppendEntries；异步模式用 1ms 的 group-commit 窗口把一批
 * 记录合并进一轮。进程内没有网络成本，所以看轮次而不是看墙钟时间。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, AsyncBatchesReplicationRounds) {
  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};
  constexpr int kRecords = 500;

  const auto bench = [&](bool async) -> std::tuple<double, int, bool> {
    DiskManager disk_manager{rep_log_fname};
    LogManager log_manager{&disk_manager};
    replication::ReplicatedWal wal{3};
    wal.SetAsync(async);
    log_manager.AttachReplicatedWal(&wal);

    lsn_t last_lsn = INVALID_LSN;
    const auto start = std::chrono::steady_clock::now();
    for (int32_t i = 0; i < kRecords; i++) {
      auto record = MakeInsert(last_lsn, i, &schema);
      last_lsn = log_manager.AppendLogRecord(record.get());
      if (last_lsn == INVALID_LSN) {
        return {-1.0, 0, false};
      }
    }
    const bool durable = wal.WaitCommittedLsn(last_lsn, 10000);
    const auto end = std::chrono::steady_clock::now();
    return {std::chrono::duration<double, std::milli>(end - start).count(), wal.ReplicationRounds(), durable};
  };

  const auto [sync_ms, sync_rounds, sync_ok] = bench(false);
  const auto [async_ms, async_rounds, async_ok] = bench(true);

  std::cout << "[BENCH] " << kRecords << " records: sync=" << sync_ms << " ms / " << sync_rounds
            << " replication rounds, async=" << async_ms << " ms / " << async_rounds << " replication rounds"
            << std::endl;

  EXPECT_TRUE(sync_ok);
  EXPECT_TRUE(async_ok);
  // 进程内没有网络成本，异步反而多线程唤醒开销；真正的"更少 round"才是提交队列的价值。
  // 同步模式下每条记录都要一轮（500 条 × 2 个 follower）；异步把一批合并进一轮。
  EXPECT_LT(async_rounds, sync_rounds / 2) << "async should batch many entries into one replication round";
}

/**
 * 场景 8（MVP 步骤 3）：真实 TCP 传输。
 * 3 个 ReplicaServer 各监听一个 loopback 端口；leader 通过 socket 发送 AppendEntries，
 * follower 的日志在远端进程对象里，leader 只保留 nextIndex/matchIndex。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, TcpReplicationCommitsOnMajority) {
  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};

  constexpr int kBasePort = 17101;
  std::vector<std::unique_ptr<replication::ReplicaServer>> servers;
  std::vector<int> ports;
  for (int i = 0; i < 3; i++) {
    ports.push_back(kBasePort + i);
    auto server = std::make_unique<replication::ReplicaServer>(i, kBasePort + i);
    ASSERT_TRUE(server->Start()) << "cannot bind port " << (kBasePort + i);
    servers.push_back(std::move(server));
  }

  replication::TcpTransport transport{ports};
  DiskManager disk_manager{rep_log_fname};
  LogManager log_manager{&disk_manager};
  replication::ReplicatedWal wal{3};
  wal.SetRaftTransport(&transport);  // 复制走真实 socket
  log_manager.AttachReplicatedWal(&wal);

  Step("append 20 records: every AppendEntries goes over TCP");
  lsn_t last_lsn = INVALID_LSN;
  for (int32_t i = 0; i < 20; i++) {
    auto record = MakeInsert(last_lsn, i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    ASSERT_NE(last_lsn, INVALID_LSN);
  }

  const int leader = wal.LeaderId();
  ASSERT_GE(leader, 0);
  EXPECT_GE(wal.CommittedLsn(), last_lsn);
  EXPECT_GE(transport.SendCount(), 40);  // 每条记录至少 2 次往返（外加提交位置传播）
  EXPECT_EQ(wal.LogSize(leader), 20);    // leader 的日志在本地
  for (int i = 0; i < 3; i++) {
    if (i == leader) {
      continue;
    }
    EXPECT_EQ(servers[i]->LogSize(), 20) << "follower " << i << " should hold all entries";
    EXPECT_EQ(servers[i]->CommitIndex(), 20) << "follower " << i << " should learn leaderCommit";
  }
}

/**
 * 场景 9（MVP 步骤 3）：真实网络下同步 vs 异步。
 * 同步：每条记录 2 次 socket 往返；异步：把一批合并进少数几轮。
 */
// NOLINTNEXTLINE
TEST(LogReplicationTest, TcpAsyncBatchingBeatsSync) {
  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};
  constexpr int kRecords = 200;

  const auto bench = [&](bool async, int base_port) -> std::tuple<double, int, bool> {
    std::vector<std::unique_ptr<replication::ReplicaServer>> servers;
    std::vector<int> ports;
    for (int i = 0; i < 3; i++) {
      ports.push_back(base_port + i);
      auto server = std::make_unique<replication::ReplicaServer>(i, base_port + i);
      if (!server->Start()) {
        return {-1.0, 0, false};
      }
      servers.push_back(std::move(server));
    }

    replication::TcpTransport transport{ports};
    transport.Warmup();  // 预先建连：连接建立成本不计入吞吐对比
    DiskManager disk_manager{rep_log_fname};
    LogManager log_manager{&disk_manager};
    replication::ReplicatedWal wal{3};
    wal.SetAsync(async);
    wal.SetRaftTransport(&transport);
    log_manager.AttachReplicatedWal(&wal);

    lsn_t last_lsn = INVALID_LSN;
    const auto start = std::chrono::steady_clock::now();
    for (int32_t i = 0; i < kRecords; i++) {
      auto record = MakeInsert(last_lsn, i, &schema);
      last_lsn = log_manager.AppendLogRecord(record.get());
      if (last_lsn == INVALID_LSN) {
        return {-1.0, 0, false};
      }
    }
    const bool durable = wal.WaitCommittedLsn(last_lsn, 15000);
    const auto end = std::chrono::steady_clock::now();
    return {std::chrono::duration<double, std::milli>(end - start).count(), transport.SendCount(), durable};
  };

  const auto [sync_ms, sync_sends, sync_ok] = bench(false, 17201);
  const auto [async_ms, async_sends, async_ok] = bench(true, 17211);

  std::cout << "[BENCH-TCP] " << kRecords << " records: sync=" << sync_ms << " ms / " << sync_sends
            << " socket round-trips, async=" << async_ms << " ms / " << async_sends << " socket round-trips"
            << " (speedup " << (async_ms > 0 ? sync_ms / async_ms : 0.0) << "x)" << std::endl;

  EXPECT_TRUE(sync_ok);
  EXPECT_TRUE(async_ok);
  // 确定性指标：批量把"每记录两次往返"压成"每批两次往返"。
  EXPECT_LT(async_sends, sync_sends / 2) << "batching should cut the number of round-trips";
  // 墙钟时间受调度影响，只做宽松上界，避免 CI 抖动误报。
  EXPECT_LT(async_ms, sync_ms * 2.0) << "async should not be an order of magnitude slower";
  if (async_ms < sync_ms) {
    std::cout << "[BENCH-TCP] batching also reduced wall time this run" << std::endl;
  } else {
    std::cout << "[BENCH-TCP] note: wall time not reduced this run (scheduling noise); "
                 "the round-trip count is the deterministic metric"
              << std::endl;
  }
}

}  // namespace bustub

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
