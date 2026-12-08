//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// compaction_test.cpp
//
// Leader 端日志压缩：
//   1) 已提交前缀落进快照文件后，从内存日志里丢掉；
//   2) 压缩之后仍然能给新副本发完整快照（快照文件 + 内存尾部）；
//   3) 落后到压缩点之前的 follower 会被自动 InstallSnapshot 追平。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <filesystem>
#include <memory>
#include <string>
#include <thread>  // NOLINT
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
  const auto dir = std::filesystem::temp_directory_path() / "bustub_compaction_test";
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

struct Cluster {
  /** WAL 文件必须先于 env 声明 → 后于 env 析构（借用契约 R-TH-07）。 */
  std::vector<std::shared_ptr<WalFile>> files;
  std::vector<std::unique_ptr<ReplicaTestEnv>> envs;
  std::vector<ReplicaServer *> servers;
  std::vector<int> ports;
  std::vector<std::string> wal_paths;

  auto Start(int count, int base_port) -> bool {
    for (int i = 0; i < count; i++) {
      const int port = PickFreePort(base_port + i * 20);
      if (port < 0) {
        return false;
      }
      ports.push_back(port);
      wal_paths.push_back(TempPath("replica-" + std::to_string(i) + ".wal"));
      auto file = std::make_shared<WalFile>(wal_paths.back());
      std::string error;
      if (!file->Open(&error)) {
        return false;
      }
      // 这些节点只作为 follower 被动接收 AppendEntries，不参与选举：保持旧语义
      // （不配置 peers，关掉 Builder 的 peers 规范化），装配由 ReplicaTestEnv 完成。
      auto env = std::make_unique<ReplicaTestEnv>(i, port);
      env->WithStorageEngine(file.get()).WithPeerNormalization(false);
      if (!env->Build()) {
        return false;
      }
      if (!env->Server().Start()) {
        return false;
      }
      files.push_back(file);
      servers.push_back(&env->Server());
      envs.push_back(std::move(env));
    }
    return true;
  }
};

}  // namespace

TEST(CompactionTest, LeaderCompactsCommittedPrefix) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(3, 19101));

  SnapshotFile snapshot_file{TempPath("leader.snapshot")};
  TcpTransport transport{cluster.ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(200);
  wal.SetHeartbeatMs(50);
  wal.SetRaftTransport(&transport);
  wal.SetSnapshotFile(&snapshot_file);

  for (int i = 1; i <= 50; i++) {
    ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
  }
  EXPECT_EQ(wal.LogSize(0), 50);
  EXPECT_EQ(wal.InMemoryLogSize(), 50U);
  EXPECT_EQ(wal.CompactedIndex(), 0);

  EXPECT_EQ(wal.CompactCommitted(), 50);
  EXPECT_EQ(wal.CompactedIndex(), 50);
  EXPECT_EQ(wal.InMemoryLogSize(), 0U) << "已提交前缀必须从内存日志里丢掉";
  EXPECT_EQ(wal.LogSize(0), 50) << "逻辑下标不能变";

  // 压缩后继续写：下标从 51 接着走。
  EXPECT_EQ(wal.Append("v51", 51), 51);
  EXPECT_EQ(wal.LogSize(0), 51);
  EXPECT_EQ(wal.InMemoryLogSize(), 1U);
}

TEST(CompactionTest, SnapshotAfterCompactionRestoresFreshFollower) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(3, 19151));

  SnapshotFile snapshot_file{TempPath("restore.snapshot")};
  TcpTransport transport{cluster.ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(200);
  wal.SetHeartbeatMs(50);
  wal.SetRaftTransport(&transport);
  wal.SetSnapshotFile(&snapshot_file);

  for (int i = 1; i <= 40; i++) {
    ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
  }
  ASSERT_EQ(wal.CompactCommitted(), 40);
  ASSERT_EQ(wal.Append("v41", 41), 41);

  // 压缩之后 CreateSnapshot 仍然要能拼出完整前缀（文件 1..40 + 内存 41）。
  const auto snapshot = wal.CreateSnapshot();
  EXPECT_EQ(snapshot.last_index, 41);
  ASSERT_EQ(snapshot.entries.size(), 41U) << "快照文件 + 内存尾部必须拼回完整前缀";

  const int fresh_port = PickFreePort(19251);
  ASSERT_GT(fresh_port, 0);
  WalFile fresh_wal{TempPath("fresh.wal")};
  std::string error;
  ASSERT_TRUE(fresh_wal.Open(&error)) << error;
  // P4b：ReplicaTestEnv 装配（默认 WithRecovery(true) 在 Build 内 RecoverFromWal，
  // 等价于旧写法的 SetWalFile + RecoverFromWal）。
  ReplicaTestEnv fresh_env{1, fresh_port};
  fresh_env.WithStorageEngine(&fresh_wal).WithPeerNormalization(false);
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
  EXPECT_EQ(fresh.LogSize(), 41);
  EXPECT_EQ(fresh.InMemoryLogSize(), 0U);
}

TEST(CompactionTest, LaggingFollowerGetsCompactedSnapshotAutomatically) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(3, 19201));

  SnapshotFile snapshot_file{TempPath("catchup.snapshot")};
  TcpTransport transport{cluster.ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(200);
  wal.SetHeartbeatMs(50);
  wal.SetRaftTransport(&transport);
  wal.SetSnapshotFile(&snapshot_file);

  for (int i = 1; i <= 30; i++) {
    ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
  }
  ASSERT_EQ(cluster.servers[2]->LogSize(), 30);

  // replica 2 掉线，多数派继续提交到 50，然后把前缀压缩进快照。
  wal.KillReplica(2);
  for (int i = 31; i <= 50; i++) {
    ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
  }
  ASSERT_EQ(wal.CompactCommitted(), 50);
  EXPECT_EQ(wal.InMemoryLogSize(), 0U);

  // 重新上线：它只有 30 条，落后于压缩点 50，leader 必须走 InstallSnapshot。
  wal.RestartReplica(2);
  ASSERT_EQ(wal.Append("v51", 51), 51);

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline && cluster.servers[2]->LogSize() < 51) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_EQ(cluster.servers[2]->LogSize(), 51) << "落后的 follower 应该被整份快照追平";
  EXPECT_EQ(cluster.servers[2]->InMemoryLogSize(), 1U) << "base=50 之后只保留增量第 51 条";
}

TEST(CompactionTest, RestartKeepsCompactedLogAndTruncatedWal) {
  const auto wal_path = TempPath("restart.wal");
  const auto snapshot_path = TempPath("restart.snapshot");

  {
    Cluster cluster;
    ASSERT_TRUE(cluster.Start(3, 19301));

    WalFile wal_file{wal_path};
    std::string error;
    ASSERT_TRUE(wal_file.Open(&error)) << error;
    SnapshotFile snapshot_file{snapshot_path};
    TcpTransport transport{cluster.ports};
    ReplicatedWal wal{3};
    wal.SetElectionTimeoutMs(200);
    wal.SetHeartbeatMs(50);
    wal.SetRaftTransport(&transport);
    wal.SetWalFile(&wal_file);
    wal.SetSnapshotFile(&snapshot_file);

    for (int i = 1; i <= 80; i++) {
      ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
    }
    ASSERT_EQ(wal.CompactCommitted(), 80);
    ASSERT_EQ(wal.Append("v81", 81), 81);
    EXPECT_EQ(wal.InMemoryLogSize(), 1U);
    EXPECT_EQ(wal_file.RecordCount(), 1U) << "压缩后 WAL 只应保留快照之后的尾部";
    wal.Shutdown();
  }

  // 重启：快照 80 条 + WAL 尾部 1 条，内存里只装尾部。
  WalFile reopened{wal_path};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  SnapshotFile snapshot{snapshot_path};
  ReplicatedWal restored{3};
  restored.SetWalFile(&reopened);
  restored.SetSnapshotFile(&snapshot);
  ASSERT_TRUE(restored.RecoverFromStorage(&error)) << error;

  EXPECT_EQ(restored.LogSize(0), 81);
  EXPECT_EQ(restored.CompactedIndex(), 80);
  EXPECT_EQ(restored.InMemoryLogSize(), 1U) << "重启后不应该把 80 条历史都读回内存";
  EXPECT_EQ(reopened.RecordCount(), 1U);
}

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
