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
#include "replication/replicated_wal.h"
#include "replication/snapshot_file.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"

namespace bustub::replication {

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
  std::vector<std::unique_ptr<ReplicaServer>> servers;
  std::vector<int> ports;
  for (int i = 0; i < 3; i++) {
    const int port = PickFreePort(19301 + i * 20);
    ASSERT_GT(port, 0);
    ports.push_back(port);
    auto server = std::make_unique<ReplicaServer>(i, port);
    ASSERT_TRUE(server->Start());
    servers.push_back(std::move(server));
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
    ReplicaServer fresh{2, fresh_port};
    fresh.SetWalFile(&file);
    fresh.SetSnapshotFile(&snapshot_file);
    ASSERT_TRUE(fresh.RecoverFromWal(&error)) << error;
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
  ReplicaServer restarted{2, fresh_port};
  WalFile reopened{wal_path};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  SnapshotFile reopened_snapshot{snapshot_path};
  restarted.SetWalFile(&reopened);
  restarted.SetSnapshotFile(&reopened_snapshot);
  ASSERT_TRUE(restarted.RecoverFromWal(&error)) << error;
  EXPECT_EQ(restarted.LogSize(), 21) << "快照 20 条 + WAL 尾部 1 条";
  EXPECT_EQ(restarted.InMemoryLogSize(), 1U) << "重启后只把尾部读回内存";
}

}  // namespace bustub::replication
