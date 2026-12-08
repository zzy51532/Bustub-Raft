//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// chunked_snapshot_test.cpp
//
// P3-B：分块安装快照。
//   1) 一块一块传，最后一块落盘 + 恢复状态机 + 重置日志/WAL；
//   2) 乱序/断点续传：follower 回 next_offset，leader 从那里继续；
//   3) 坏块（CRC 不符）当场拒绝，不写盘、不改状态；
//   4) 幂等：已经不比快照旧的 follower 再收一遍直接成功；
//   5) 装完之后重启：快照 + 尾部重放仍然自洽；
//   6) leader 驱动：落后的 follower 被自动追上（POSIX，靠真实选举）。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/crc32.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_chunked_snapshot_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto MakeEntry(int term, lsn_t lsn, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = lsn;
  entry.payload = payload;
  return entry;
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

auto AppendEntries(TcpTransport *transport, int term, int prev_index, int prev_term, int commit,
                   std::vector<WalEntry> entries) -> AppendEntriesReply {
  AppendEntriesRequest request;
  request.term = term;
  request.leader_id = 0;
  request.prev_log_index = prev_index;
  request.prev_log_term = prev_term;
  request.leader_commit = commit;
  request.entries = std::move(entries);
  AppendEntriesReply reply;
  if (!transport->SendAppendEntries(0, request, &reply)) {
    reply.term = -1;
    reply.success = false;
  }
  return reply;
}

/** 把状态切成 `chunk_size` 一块发过去；返回最后一块的 reply。 */
auto SendChunks(TcpTransport *transport, const std::vector<char> &state, int last_index, int last_term,
                std::size_t chunk_size, SnapshotChunkReply *last_reply) -> bool {
  std::uint64_t offset = 0;
  while (offset < state.size()) {
    const auto size = std::min<std::uint64_t>(chunk_size, state.size() - offset);
    SnapshotChunkRequest request;
    request.term = 1;
    request.leader_id = 1;
    request.last_index = last_index;
    request.last_term = last_term;
    request.total_bytes = state.size();
    request.offset = offset;
    request.data.assign(state.begin() + static_cast<std::ptrdiff_t>(offset),
                        state.begin() + static_cast<std::ptrdiff_t>(offset + size));
    request.chunk_crc = Crc32(request.data.data(), request.data.size());
    SnapshotChunkReply reply;
    if (!transport->InstallSnapshotChunk(0, request, &reply)) {
      return false;
    }
    *last_reply = reply;
    if (!reply.success) {
      return false;
    }
    offset += size;
  }
  return true;
}

struct FollowerNode {
  std::string wal_dir;
  std::string snap_dir;
  std::unique_ptr<WalLog> wal;
  std::unique_ptr<KvStateMachine> kv;
  std::unique_ptr<SnapshotStore> store;
  std::unique_ptr<ReplicaServer> server;
  std::unique_ptr<TcpTransport> transport;
  int port{0};

  auto Start(int base_port, const std::string &name) -> bool {
    wal_dir = (std::filesystem::path(TempDir(name)) / "wal").string();
    snap_dir = (std::filesystem::path(TempDir(name)) / "snap").string();
    port = PickFreePort(base_port);
    if (port <= 0) {
      return false;
    }
    wal = std::make_unique<WalLog>(wal_dir);
    wal->SetSegmentLimits(1ULL << 20, 8);
    std::string error;
    if (!wal->Open(&error)) {
      return false;
    }
    kv = std::make_unique<KvStateMachine>();
    store = std::make_unique<SnapshotStore>(snap_dir);
    server = std::make_unique<ReplicaServer>(0, port);
    server->SetWalStorage(wal.get());
    server->SetStateMachine(kv.get());
    server->SetSnapshotStore(store.get());
    if (!server->RecoverFromWal(&error)) {
      return false;
    }
    if (!server->Start()) {
      return false;
    }
    transport = std::make_unique<TcpTransport>(std::vector<int>{port});
    return true;
  }
};

}  // namespace

TEST(ChunkedSnapshotTest, InstallsInChunksAndResetsLog) {
  FollowerNode node;
  ASSERT_TRUE(node.Start(20001, "install"));

  // 状态：3 个 key，序列化后几十字节，用 16 字节一块发。
  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  leader_state.Apply(MakeEntry(1, 2, "b=2"));
  leader_state.Apply(MakeEntry(1, 3, "c=3"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));
  ASSERT_GT(state.size(), 16U);

  SnapshotChunkReply reply;
  ASSERT_TRUE(SendChunks(node.transport.get(), state, 3, 2, 16, &reply));
  EXPECT_TRUE(reply.installed);
  EXPECT_EQ(reply.next_offset, state.size());

  EXPECT_EQ(node.server->LogSize(), 3);
  EXPECT_EQ(node.server->InMemoryLogSize(), 0U);
  EXPECT_EQ(node.server->LastApplied(), 3);
  EXPECT_EQ(node.server->SnapshotIndex(), 3);
  EXPECT_EQ(node.kv->Get("a"), "1");
  EXPECT_EQ(node.kv->Get("b"), "2");
  EXPECT_EQ(node.kv->Get("c"), "3");
  EXPECT_EQ(node.store->LatestIndex(), 3);
  EXPECT_EQ(node.wal->BaseIndex(), 3) << "WAL 的基准下标要跟着快照走";
}

TEST(ChunkedSnapshotTest, OutOfOrderChunkGetsResumeOffset) {
  FollowerNode node;
  ASSERT_TRUE(node.Start(20011, "resume"));

  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  leader_state.Apply(MakeEntry(1, 2, "b=2"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));

  SnapshotChunkRequest request;
  request.term = 1;
  request.leader_id = 1;
  request.last_index = 2;
  request.last_term = 1;
  request.total_bytes = state.size();
  request.offset = 8;  // 跳过前 8 字节
  request.data.assign(state.begin() + 8, state.end());
  request.chunk_crc = Crc32(request.data.data(), request.data.size());

  SnapshotChunkReply reply;
  ASSERT_TRUE(node.transport->InstallSnapshotChunk(0, request, &reply));
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.next_offset, 0U) << "follower 要告诉 leader 应该从 0 重发";

  // 从 0 开始正常发：一次性成功。
  ASSERT_TRUE(SendChunks(node.transport.get(), state, 2, 1, 8, &reply));
  EXPECT_TRUE(reply.installed);
  EXPECT_EQ(node.kv->Get("a"), "1");
}

TEST(ChunkedSnapshotTest, CorruptChunkIsRejectedWithoutSideEffects) {
  FollowerNode node;
  ASSERT_TRUE(node.Start(20021, "corrupt"));

  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));

  SnapshotChunkRequest request;
  request.term = 1;
  request.leader_id = 1;
  request.last_index = 1;
  request.last_term = 1;
  request.total_bytes = state.size();
  request.offset = 0;
  request.data = state;
  request.chunk_crc = 0xDEADBEEF;  // 故意错

  SnapshotChunkReply reply;
  ASSERT_TRUE(node.transport->InstallSnapshotChunk(0, request, &reply));
  EXPECT_FALSE(reply.success);
  EXPECT_TRUE(node.kv->Data().empty()) << "坏块不能改状态";
  EXPECT_EQ(node.store->LatestIndex(), 0);
  EXPECT_EQ(node.server->LogSize(), 0);
}

TEST(ChunkedSnapshotTest, ReinstallWhenAlreadyCaughtUpIsIdempotent) {
  FollowerNode node;
  ASSERT_TRUE(node.Start(20031, "idempotent"));

  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));

  SnapshotChunkReply first;
  ASSERT_TRUE(SendChunks(node.transport.get(), state, 1, 1, 8, &first));
  ASSERT_TRUE(first.installed);

  // 再来一遍：本地 log 已经 >= 1，直接成功，不重复写。
  SnapshotChunkReply again;
  ASSERT_TRUE(SendChunks(node.transport.get(), state, 1, 1, 8, &again));
  EXPECT_TRUE(again.success);
  EXPECT_TRUE(again.installed);
  EXPECT_EQ(node.store->LatestIndex(), 1);
}

TEST(ChunkedSnapshotTest, ContinuesAppendingAfterInstallAndSurvivesRestart) {
  FollowerNode node;
  ASSERT_TRUE(node.Start(20041, "restart"));

  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  leader_state.Apply(MakeEntry(1, 2, "b=2"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));

  SnapshotChunkReply reply;
  ASSERT_TRUE(SendChunks(node.transport.get(), state, 2, 1, 8, &reply));
  ASSERT_TRUE(reply.installed);

  // 快照之后继续追加：下标从 base+1 开始。
  ASSERT_TRUE(AppendEntries(node.transport.get(), 1, 2, 1, 3, std::vector<WalEntry>{MakeEntry(1, 3, "c=3")}).success);
  EXPECT_EQ(node.server->LogSize(), 3);
  EXPECT_EQ(node.kv->Get("c"), "3");

  node.server.reset();
  node.transport.reset();

  // 重启：快照 1..3 + 空尾部。
  WalLog reopened{node.wal_dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  KvStateMachine kv;
  SnapshotStore store{node.snap_dir};
  const int port2 = PickFreePort(20051);
  ASSERT_GT(port2, 0);
  ReplicaServer server{0, port2};
  server.SetWalStorage(&reopened);
  server.SetStateMachine(&kv);
  server.SetSnapshotStore(&store);
  ASSERT_TRUE(server.RecoverFromWal(&error)) << error;
  EXPECT_EQ(server.LogSize(), 3);
  EXPECT_EQ(server.LastApplied(), 2) << "第 3 条还没被 leader 追认，不能进状态机";
  EXPECT_EQ(kv.Get("a"), "1");
  EXPECT_FALSE(kv.Has("c"));

  // leader 重新追认提交点之后，尾部才被 Apply。
  ASSERT_TRUE(server.Start());
  TcpTransport transport{std::vector<int>{port2}};
  ASSERT_TRUE(AppendEntries(&transport, 1, 3, 1, 3, {}).success);
  EXPECT_EQ(server.LastApplied(), 3);
  EXPECT_EQ(kv.Get("c"), "3");
}

#if !defined(_WIN32)
TEST(ChunkedSnapshotClusterTest, LeaderSendsSnapshotToLaggingFollower) {
  const auto base = TempDir("cluster");
  const int base_port = PickFreePort(20061);
  ASSERT_GT(base_port, 0);
  // 三个节点各占一个端口：先探出连续可用的。
  std::vector<int> ports;
  for (int i = 0; i < 3; i++) {
    const int port = PickFreePort(base_port + i * 10);
    ASSERT_GT(port, 0);
    ports.push_back(port);
  }

  struct Node {
    std::unique_ptr<WalLog> wal;
    std::unique_ptr<KvStateMachine> kv;
    std::unique_ptr<SnapshotStore> store;
    std::unique_ptr<ReplicaServer> server;
    std::string wal_dir;
    std::string snap_dir;
  };
  auto make_node = [&](int id, bool reset) -> std::unique_ptr<Node> {
    auto node = std::make_unique<Node>();
    node->wal_dir = (std::filesystem::path(base) / ("wal-" + std::to_string(id))).string();
    node->snap_dir = (std::filesystem::path(base) / ("snap-" + std::to_string(id))).string();
    if (reset) {
      std::filesystem::remove_all(node->wal_dir);
      std::filesystem::remove_all(node->snap_dir);
    }
    node->wal = std::make_unique<WalLog>(node->wal_dir);
    node->wal->SetSegmentLimits(1ULL << 20, 4);
    std::string error;
    EXPECT_TRUE(node->wal->Open(&error)) << error;
    node->kv = std::make_unique<KvStateMachine>();
    node->store = std::make_unique<SnapshotStore>(node->snap_dir);
    node->server = std::make_unique<ReplicaServer>(id, ports[id]);
    node->server->SetWalStorage(node->wal.get());
    node->server->SetStateMachine(node->kv.get());
    node->server->SetSnapshotStore(node->store.get());
    node->server->SetClusterPorts(ports);
    node->server->SetElectionTimeoutMs(200);
    node->server->SetHeartbeatMs(50);
    EXPECT_TRUE(node->server->RecoverFromWal(&error)) << error;
    EXPECT_TRUE(node->server->Start());
    return node;
  };

  std::vector<std::unique_ptr<Node>> nodes;
  for (int i = 0; i < 3; i++) {
    nodes.push_back(make_node(i, true));
  }
  TcpTransport transport{ports};
  for (auto &node : nodes) {
    node->server->SetTransport(&transport);
    node->server->StartRaft();
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  int leader = -1;
  while (std::chrono::steady_clock::now() < deadline) {
    for (int i = 0; i < 3; i++) {
      if (nodes[i]->server->GetRole() == Role::LEADER) {
        leader = i;
        break;
      }
    }
    if (leader >= 0) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_GE(leader, 0) << "10s 内没有选出 leader";
  int follower = (leader + 1) % 3;

  for (int i = 1; i <= 20; i++) {
    const auto reply = nodes[leader]->server->Propose("k" + std::to_string(i) + "=v" + std::to_string(i), i);
    ASSERT_TRUE(reply.success) << "propose " << i << " failed";
  }
  // 让 follower 也走到 20。
  const auto sync_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < sync_deadline && nodes[follower]->server->LogSize() < 20) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_GE(nodes[follower]->server->LogSize(), 20);

  // 杀掉 follower，继续提交并打快照 → leader 的 base 越过 follower。
  nodes[follower]->server->StopRaft();
  nodes[follower]->server.reset();
  nodes[follower].reset();
  for (int i = 21; i <= 40; i++) {
    ASSERT_TRUE(nodes[leader]->server->Propose("k" + std::to_string(i) + "=v" + std::to_string(i), i).success);
  }
  ASSERT_GE(nodes[leader]->server->TakeSnapshot(), 40);
  ASSERT_GT(nodes[leader]->wal->BaseIndex(), 20);

  // 重新拉起同一个目录：它只有 20 条，必须靠 InstallSnapshot 追上。
  // 每轮只允许发 1 块：验证"预算用完不阻塞、下一轮续传"的路径。
  nodes[leader]->server->SetSnapshotChunkBudget(1);
  nodes[follower] = make_node(follower, false);
  nodes[follower]->server->SetTransport(&transport);
  nodes[follower]->server->StartRaft();

  const auto catchup_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (std::chrono::steady_clock::now() < catchup_deadline && nodes[follower]->server->LogSize() < 40) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  EXPECT_GE(nodes[follower]->server->LogSize(), 40) << "落后的 follower 应该被快照追平";
  EXPECT_GE(nodes[follower]->server->SnapshotIndex(), 40);
  EXPECT_EQ(nodes[follower]->kv->Get("k40"), "v40");

  for (auto &node : nodes) {
    node->server->StopRaft();
    node->server->Stop();
  }
}
#endif  // !defined(_WIN32)

}  // namespace bustub::replication
