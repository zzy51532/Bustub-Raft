//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// partition_test.cpp
//
// 分区/故障注入：
//   1) 多数派失联时不能提交（Raft 的安全性前提）；
//   2) follower 崩溃 + 用 WAL 重启后，能靠 leader 重发追平；
//   3) 反复掉线/恢复不会丢已提交日志。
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
  const auto dir = std::filesystem::temp_directory_path() / "bustub_partition_test";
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

TEST(PartitionTest, MinorityCannotCommit) {
  ReplicatedWal wal{3};
  wal.SetTimeoutMs(300);
  ASSERT_EQ(wal.Append("a", 1), 1);
  ASSERT_EQ(wal.Append("b", 2), 2);
  const auto committed_before = wal.CommittedLsn();

  // 两个 follower 失联：只剩自己，拿不到多数派。
  wal.KillReplica(1);
  wal.KillReplica(2);
  EXPECT_EQ(wal.Append("c", 3), -1) << "没有多数派时不能承诺提交";
  EXPECT_EQ(wal.CommittedLsn(), committed_before) << "已提交的位置不能被少数派推进";

  // 恢复一个 follower，多数派回来，继续可写。
  wal.RestartReplica(1);
  EXPECT_GE(wal.Append("d", 4), 0);
}

#if !defined(_WIN32)

TEST(PartitionTest, CrashedFollowerCatchesUpFromWal) {
  constexpr int kBasePort = 19201;
  /** WAL 文件先于 env 声明 → 后于 env 析构（借用契约 R-TH-07）。 */
  std::vector<std::unique_ptr<WalFile>> wal_files;
  std::vector<std::unique_ptr<ReplicaTestEnv>> envs;
  std::vector<ReplicaServer *> servers;
  std::vector<int> ports;
  std::vector<std::string> wal_paths;
  for (int i = 0; i < 3; i++) {
    const int port = PickFreePort(kBasePort + i * 20);
    ASSERT_GT(port, 0);
    ports.push_back(port);
    wal_paths.push_back(TempPath("replica-" + std::to_string(i) + ".wal"));
    auto wal_file = std::make_unique<WalFile>(wal_paths.back());
    std::string error;
    ASSERT_TRUE(wal_file->Open(&error)) << error;
    wal_files.push_back(std::move(wal_file));
    auto *file = wal_files.back().get();
    // P4b：ReplicaTestEnv 装配（Build 内 RecoverFromWal）。这些节点只被动接收
    // AppendEntries、不参与选举，保持旧语义（不配置 peers / 关掉 peers 规范化）。
    auto env = std::make_unique<ReplicaTestEnv>(i, port);
    env->WithStorageEngine(file).WithPeerNormalization(false);
    ASSERT_TRUE(env->Build()) << env->Error();
    auto *server = &env->Server();
    ASSERT_TRUE(server->Start());
    servers.push_back(server);
    envs.push_back(std::move(env));
  }

  TcpTransport transport{ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(200);
  wal.SetHeartbeatMs(50);
  wal.SetRaftTransport(&transport);

  for (int i = 1; i <= 10; i++) {
    ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
  }
  ASSERT_EQ(servers[2]->LogSize(), 10);

  // 模拟 replica 2 分区：leader 不再给它发，但多数派（0+1）仍能提交。
  wal.KillReplica(2);
  for (int i = 11; i <= 15; i++) {
    ASSERT_EQ(wal.Append("v" + std::to_string(i), i), i);
  }
  EXPECT_EQ(servers[2]->LogSize(), 10);

  // 崩溃 + 用 WAL 重启：日志恢复到 10，再让 leader 把它补齐到 16。
  servers[2] = nullptr;
  envs[2].reset();
  const int port2 = ports[2];
  auto recovered_file = std::make_unique<WalFile>(wal_paths[2]);  // 同一个文件，别删！
  std::string error;
  ASSERT_TRUE(recovered_file->Open(&error)) << error;
  // P4b：ReplicaTestEnv 装配，Build 内 RecoverFromWal（旧代码手工调用）。
  ReplicaTestEnv recovered_env{2, port2};
  recovered_env.WithStorageEngine(recovered_file.get()).WithPeerNormalization(false);
  ASSERT_TRUE(recovered_env.Build()) << recovered_env.Error();
  auto &recovered_server = recovered_env.Server();
  ASSERT_EQ(recovered_server.LogSize(), 10) << "崩溃前已 ACK 的日志必须从 WAL 恢复";
  ASSERT_TRUE(recovered_server.Start());

  wal.RestartReplica(2);
  ASSERT_EQ(wal.Append("v16", 16), 16);
  EXPECT_EQ(recovered_server.LogSize(), 16) << "重启后应该被 leader 重发补齐";
}

TEST(PartitionTest, RepeatedCrashesKeepCommittedPrefix) {
  ReplicatedWal wal{3};
  wal.SetTimeoutMs(300);
  lsn_t last_lsn = 0;
  int expected_index = 0;
  for (int round = 0; round < 5; round++) {
    wal.KillReplica(2);
    for (int i = 0; i < 3; i++) {
      last_lsn++;
      expected_index++;
      ASSERT_EQ(wal.Append("r" + std::to_string(last_lsn), last_lsn), expected_index);
    }
    wal.RestartReplica(2);
    // 再写一条，让 follower 有机会追上（顺带验证恢复后仍能提交）
    last_lsn++;
    expected_index++;
    ASSERT_EQ(wal.Append("sync" + std::to_string(round), last_lsn), expected_index);
  }
  EXPECT_GE(wal.CommittedLsn(), last_lsn - 1);
}

#endif

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
