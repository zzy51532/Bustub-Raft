//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_test.cpp
//
// P0-5（最小快照）：落后的副本不再逐条重放，而是一次 InstallSnapshot 把
// 已提交前缀整体装进去；装完之后继续走增量 AppendEntries。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "legacy/replication/replicated_wal.h"
#include "replication/snapshot_file.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"
// P4b：ReplicaServer 装配统一走 ReplicaBuilder（test/support/replica_test_env.h）。
#include "../support/replica_test_env.h"

// P4b 保留的局部 pragma（无法迁移的部分）：
//   - 本文件同时是 legacy 进程内 Raft harness `ReplicatedWal` 的回归测试；该类已标
//     [[deprecated]]（仅测试/演示使用，生产 target 不链接），验证的是进程内同步复制
//     语义，无法迁移到 ReplicaServer 的 socket 语义；
//   - ReplicaServer 的 20 个配置 setter 在本文件迁移后已不再使用。
// 因此只在本 TU 内局部关闭 deprecation 警告并注明。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto TempPath(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_snapshot_test";
  std::filesystem::create_directories(dir);
  const auto path = dir / name;
  std::filesystem::remove(path);
  return path.string();
}

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 30; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

}  // namespace

TEST(SnapshotTest, InstallSnapshotRestoresFreshFollower) {
  // 1) 起 3 个 follower，让 leader 提交 20 条，然后打一个快照。
  /** env 拥有 App→Server；这些节点只被动收 RPC，不借用本测试的 transport/WAL。 */
  std::vector<std::unique_ptr<ReplicaTestEnv>> envs;
  std::vector<ReplicaServer *> servers;
  std::vector<int> ports;
  for (int i = 0; i < 3; i++) {
    const int port = PickFreePort(19301 + i * 20);
    ASSERT_GT(port, 0);
    ports.push_back(port);
    // P4b：ReplicaTestEnv 装配；这些节点只被动接收 AppendEntries（旧代码也只构造后 Start）。
    auto env = std::make_unique<ReplicaTestEnv>(i, port);
    env->WithPeerNormalization(false);
    ASSERT_TRUE(env->Build()) << env->Error();
    ASSERT_TRUE(env->Server().Start());
    servers.push_back(&env->Server());
    envs.push_back(std::move(env));
  }

  TcpTransport transport{ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(200);
  wal.SetHeartbeatMs(50);
  wal.SetRaftTransport(&transport);
  for (int i = 1; i <= 20; i++) {
    ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
  }
  const auto snapshot = wal.CreateSnapshot();
  ASSERT_EQ(snapshot.last_index, 20);
  ASSERT_EQ(snapshot.entries.size(), 20U);

  // 2) 一个全新的 follower（空日志 + 自己的 WAL 文件）通过 InstallSnapshot 追平。
  const auto wal_path = TempPath("fresh.wal");
  const auto snapshot_path = TempPath("fresh.snapshot");
  const int fresh_port = PickFreePort(19401);
  ASSERT_GT(fresh_port, 0);

  WalFile file{wal_path};
  SnapshotFile snapshot_file{snapshot_path};
  std::string error;
  ASSERT_TRUE(file.Open(&error)) << error;

  {
    // P4b：ReplicaTestEnv 装配（默认 WithRecovery(true) 在 Build 内 RecoverFromWal）。
    // 该节点只被动接收 InstallSnapshot / AppendEntries，保持旧语义（不配置 peers）。
    ReplicaTestEnv fresh_env{2, fresh_port};
    fresh_env.WithStorageEngine(&file).WithSnapshotFile(&snapshot_file).WithPeerNormalization(false);
    ASSERT_TRUE(fresh_env.Build()) << fresh_env.Error();
    auto &fresh = fresh_env.Server();
    ASSERT_TRUE(fresh.Start());

    TcpTransport fresh_transport{std::vector<int>{fresh_port}};
    SnapshotRequest request;
    request.last_index = snapshot.last_index;
    request.last_term = snapshot.last_term;
    request.entries = snapshot.entries;

    SnapshotReply reply;
    ASSERT_TRUE(fresh_transport.InstallSnapshot(0, request, &reply));
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(fresh.LogSize(), 20);
    EXPECT_EQ(fresh.CommitIndex(), 20);
    // 关键：前缀不再占内存，只保留 base 的 index/term。
    EXPECT_EQ(fresh.InMemoryLogSize(), 0U) << "install snapshot should drop the prefix from memory";

    // 幂等：同一份快照再装一次不能变成 40 条。
    ASSERT_TRUE(fresh_transport.InstallSnapshot(0, request, &reply));
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(fresh.LogSize(), 20);

    // 3) 装完快照后继续增量复制一条。
    AppendEntriesRequest append;
    append.term = 5;
    append.leader_id = 0;
    append.prev_log_index = 20;
    append.prev_log_term = snapshot.entries.back().term;
    append.leader_commit = 20;
    WalEntry extra;
    extra.term = 5;
    extra.lsn = 21;
    extra.payload = "after-snapshot";
    append.entries.push_back(extra);

    AppendEntriesReply append_reply;
    ASSERT_TRUE(fresh_transport.SendAppendEntries(0, append, &append_reply));
    EXPECT_TRUE(append_reply.success);
    EXPECT_EQ(fresh.LogSize(), 21);
    EXPECT_EQ(fresh.InMemoryLogSize(), 1U) << "only the incremental entry stays in memory";
  }

  // 4) 快照也落到了 WAL：重启后仍然是 21 条。
  WalFile reopened{wal_path};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  SnapshotFile reopened_snapshot{snapshot_path};
  // P4b：ReplicaTestEnv 装配，Build 内 RecoverFromWal（旧代码手工调用）。
  ReplicaTestEnv restarted_env{2, fresh_port};
  restarted_env.WithStorageEngine(&reopened).WithSnapshotFile(&reopened_snapshot).WithPeerNormalization(false);
  ASSERT_TRUE(restarted_env.Build()) << restarted_env.Error();
  auto &restarted = restarted_env.Server();
  EXPECT_EQ(restarted.LogSize(), 21) << "快照 20 条 + WAL 尾部 1 条";
  EXPECT_EQ(restarted.InMemoryLogSize(), 1U) << "重启后只把尾部读回内存";
}

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
