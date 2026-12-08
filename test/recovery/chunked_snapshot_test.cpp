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
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"
// P4a：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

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

/**
 * 单节点 follower 测试夹具。
 *
 * P4a：ReplicaServer 由 ReplicaTestEnv（ReplicaBuilder）装配——旧写法是
 * `ReplicaServer + SetWalStorage/SetStateMachine/SetSnapshotStore + RecoverFromWal + Start`，
 * 现在由 Builder 的固定 setter 序列 + `WithRecovery()`（Build 内 RecoverFromWal）等价完成。
 * 成员声明顺序保证 env（内含 App→Server）先于 wal/kv/store 析构（借用契约 R-TH-07）。
 */
struct FollowerNode {
  std::string wal_dir;
  std::string snap_dir;
  std::unique_ptr<WalLog> wal;
  std::unique_ptr<KvStateMachine> kv;
  std::unique_ptr<SnapshotStore> store;
  std::unique_ptr<ReplicaTestEnv> env;
  /** 非拥有便利指针 = env->Server()（断言代码沿用 `node.server->...` 的可读性）。 */
  ReplicaServer *server{nullptr};
  /** 出站客户端（本夹具不入站 transport：server 只收 AppendEntries，不跑 Raft）。 */
  std::unique_ptr<TcpTransport> transport;
  int port{0};

  /** 释放 server（App 的 Shutdown 幂等），模拟进程重启前的清理。 */
  void ResetServer() {
    server = nullptr;
    env.reset();
  }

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
    env = std::make_unique<ReplicaTestEnv>(0, port);
    env->Config().peers = std::vector<int>{port};
    env->Config().state_machine = "kv";
    env->WithStorageEngine(wal.get()).WithStateMachine(kv.get()).WithSnapshotStore(store.get());
    // 默认 WithRecovery(true)：Build 内先 RecoverFromWal（旧夹具在这里手工调用）。
    if (!env->Build()) {
      return false;
    }
    if (!env->Server().Start()) {
      return false;
    }
    server = &env->Server();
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

TEST(ChunkedSnapshotTest, AdoptFailureCarriesFollowerCurrentTerm) {
  FollowerNode node;
  ASSERT_TRUE(node.Start(20091, "adopt_term"));

  // 先把 follower 的 term 抬到 5（模拟它已经见过更高 term 的 leader）。
  ASSERT_TRUE(AppendEntries(node.transport.get(), 5, 0, 0, 0, {}).success);
  ASSERT_EQ(node.server->Term(), 5);

  // 旧 leader（term=3）的块：adopt_leader 必须拒绝，reply.term 要带出 follower 的 5。
  SnapshotChunkRequest request;
  request.term = 3;
  request.leader_id = 1;
  request.last_index = 1;
  request.last_term = 3;
  request.total_bytes = 4;
  request.offset = 0;
  request.data = {'a', 'b', 'c', 'd'};
  request.chunk_crc = Crc32(request.data.data(), request.data.size());

  SnapshotChunkReply reply;
  ASSERT_TRUE(node.transport->InstallSnapshotChunk(0, request, &reply));
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.term, 5) << "adopt 失败必须带出 follower 的真实 term（B4 残留：旧实现回 0）";
  EXPECT_EQ(node.store->LatestIndex(), 0);
  EXPECT_EQ(node.server->LogSize(), 0);
}

TEST(ChunkedSnapshotTest, RestoreFailureDoesNotPublishSnapshotAndSurvivesRestart) {
  FollowerNode node;
  ASSERT_TRUE(node.Start(20071, "restore_fail"));

  // CRC 正确但状态机解析不了的 payload（1 字节，读不出 count）：restore 必然失败。
  std::vector<char> bad_state{0x7f};
  SnapshotChunkReply reply;
  (void)SendChunks(node.transport.get(), bad_state, 5, 1, 8, &reply);
  EXPECT_FALSE(reply.success) << "restore 失败必须让 leader 重试";
  EXPECT_EQ(node.store->LatestIndex(), 0) << "R-SNAP-04：restore 失败绝不能 publish 快照";
  EXPECT_EQ(node.server->SnapshotIndex(), 0);
  EXPECT_EQ(node.server->LogSize(), 0);
  EXPECT_TRUE(node.kv->Data().empty());
  EXPECT_GE(node.server->PersistErrors(), 1) << "R-SNAP-08：install 失败要计数";

  node.ResetServer();
  node.transport.reset();

  // 重启必须仍能恢复：旧实现会把装不上的快照 publish 进 store，导致 RecoverFromWal 直接失败。
  WalLog reopened{node.wal_dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  KvStateMachine kv;
  SnapshotStore store{node.snap_dir};
  const int port2 = PickFreePort(20081);
  ASSERT_GT(port2, 0);
  // P4a：ReplicaServer 装配走 ReplicaTestEnv；默认 WithRecovery(true) 在 Build 内执行
  // RecoverFromWal（旧代码手工调用），因此"恢复不失败"等价于这里的 Build() == true。
  ReplicaTestEnv restored{0, port2};
  restored.Config().peers = std::vector<int>{port2};
  restored.Config().state_machine = "kv";
  restored.WithStorageEngine(&reopened).WithStateMachine(&kv).WithSnapshotStore(&store);
  EXPECT_TRUE(restored.Build()) << restored.Error();
}

TEST(ChunkedSnapshotTest, AdoptLeaderCalledOncePerInstallStage) {
  // R-SNAP-02（T-08 等价证据）：adopt_leader 会 fsync hard state，必须只在 stage 起点
  // （offset == 0）或 term 变化时调用；旧实现每块都调一次（1MB 快照≈16 次 fsync）。
  // 这里直接对 SnapshotService 计数，不依赖磁盘 fsync 计数，跨平台稳定。
  const auto base = TempDir("adopt_budget");
  SnapshotStore store{(std::filesystem::path(base) / "snap").string()};
  KvStateMachine kv;
  StateMachineHost host{&kv};

  SnapshotService service;
  service.SetStore(&store);
  service.SetHost(&host);

  int adopt_calls = 0;
  int install_base_calls = 0;
  SnapshotContext context;
  context.current_term = [] { return 4; };
  context.adopt_leader = [&adopt_calls](int, int) {
    adopt_calls++;
    return true;
  };
  context.last_log_index = [] { return 0; };
  context.install_base = [&install_base_calls](int, int) {
    install_base_calls++;
    return true;
  };
  service.SetContext(std::move(context));

  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  leader_state.Apply(MakeEntry(1, 2, "b=2"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));
  ASSERT_GT(state.size(), 16U) << "payload 必须跨多块，才能区分每块/每 stage 的 adopt 调用";

  SnapshotChunkReply last;
  std::uint64_t offset = 0;
  while (offset < state.size()) {
    const auto size = std::min<std::uint64_t>(8, state.size() - offset);
    SnapshotChunkRequest request;
    request.term = 4;
    request.leader_id = 1;
    request.last_index = 2;
    request.last_term = 1;
    request.total_bytes = state.size();
    request.offset = offset;
    request.data.assign(state.begin() + static_cast<std::ptrdiff_t>(offset),
                        state.begin() + static_cast<std::ptrdiff_t>(offset + size));
    request.chunk_crc = Crc32(request.data.data(), request.data.size());
    last = service.InstallChunk(request);
    ASSERT_TRUE(last.success) << "install 中途失败，offset=" << offset;
    offset += size;
  }
  EXPECT_TRUE(last.installed);
  EXPECT_EQ(adopt_calls, 1) << "R-SNAP-02：同 term 的多块安装只能 adopt 一次（每块 fsync 会放大 ACK 延迟）";
  EXPECT_EQ(install_base_calls, 1);
  EXPECT_EQ(store.LatestIndex(), 2);
  EXPECT_EQ(service.Index(), 2);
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

  node.ResetServer();
  node.transport.reset();

  // 重启：快照 1..3 + 空尾部。
  WalLog reopened{node.wal_dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  KvStateMachine kv;
  SnapshotStore store{node.snap_dir};
  const int port2 = PickFreePort(20051);
  ASSERT_GT(port2, 0);
  // P4a：ReplicaServer 装配走 ReplicaTestEnv；Build 内完成 RecoverFromWal（默认 recovery）。
  ReplicaTestEnv restored{0, port2};
  restored.Config().peers = std::vector<int>{port2};
  restored.Config().state_machine = "kv";
  restored.WithStorageEngine(&reopened).WithStateMachine(&kv).WithSnapshotStore(&store);
  ASSERT_TRUE(restored.Build()) << restored.Error();
  auto &server = restored.Server();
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

  /**
   * P4a：节点装配走 ReplicaTestEnv（ReplicaBuilder）。旧代码是
   * `ReplicaServer + SetWalStorage/SetStateMachine/SetSnapshotStore/SetClusterPorts/时序
   *  + RecoverFromWal + Start`，之后在 Start 之后 SetTransport/SetSnapshotChunkBudget。
   * Builder 的固定 setter 序列在 Build 时一次完成；transport 在 make_node 之前构造并注入，
   * `snapshot_chunk_budget = 1` 也提到 Build 前配置（本用例在重启 follower 之前不发送快照，
   * 行为等价：仍然验证"每轮 1 块、下一轮续传"）。
   */
  struct Node {
    std::string wal_dir;
    std::string snap_dir;
    std::unique_ptr<WalLog> wal;
    std::unique_ptr<KvStateMachine> kv;
    std::unique_ptr<SnapshotStore> store;
    /** 拥有 App→Server；声明在 wal/kv/store 之后 → 先于它们析构（借用契约）。 */
    std::unique_ptr<ReplicaTestEnv> env;
    /** 非拥有便利指针 = env->Server()。 */
    ReplicaServer *server{nullptr};
  };
  TcpTransport transport{ports};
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
    node->env = std::make_unique<ReplicaTestEnv>(id, ports[id]);
    node->env->Config().peers = ports;
    node->env->Config().state_machine = "kv";
    node->env->Config().election_timeout_ms = 200;
    node->env->Config().heartbeat_ms = 50;
    node->env->Config().snapshot_chunk_budget = 1;
    node->env->WithStorageEngine(node->wal.get())
        .WithStateMachine(node->kv.get())
        .WithSnapshotStore(node->store.get())
        .WithTransport(&transport);
    EXPECT_TRUE(node->env->Build()) << node->env->Error();
    node->server = &node->env->Server();
    EXPECT_TRUE(node->server->Start());
    return node;
  };

  std::vector<std::unique_ptr<Node>> nodes;
  for (int i = 0; i < 3; i++) {
    nodes.push_back(make_node(i, true));
  }
  for (auto &node : nodes) {
    node->server->StartRaft();
  }

  // P1-4 flake 修复（测试时序，不是产品断言）：选出的 leader 必须**已经在新任期提交过日志**
  // （CurrentTermCommitted）。只看 GetRole()==LEADER 会在"刚选出来还没提交 no-op、恰好收到
  // 更高 term 的投票回复"时选中一个即将降级的 leader，紧接着的 Propose 就会失败
  // （2026-11-30 40 次重复命中 1 次：error node=0 event=install_fail + step_down
  // reason=vote_reply_higher_term，断言 `propose 1 failed`）。
  int leader = -1;
  auto wait_stable_leader = [&](int timeout_ms) -> int {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      for (int i = 0; i < 3; i++) {
        if (nodes[i] != nullptr && nodes[i]->server->GetRole() == Role::LEADER &&
            nodes[i]->server->CurrentTermCommitted()) {
          return i;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
  };
  // 提交流程保持"最终必须成功"的断言强度：选主/降级抖动只允许重试，不允许放行失败。
  auto propose = [&](int lsn, const std::string &payload) -> bool {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
      const int current = wait_stable_leader(2000);
      if (current < 0) {
        continue;
      }
      if (nodes[current]->server->Propose(payload, lsn).success) {
        leader = current;
        return true;
      }
    }
    return false;
  };

  leader = wait_stable_leader(10000);
  ASSERT_GE(leader, 0) << "10s 内没有选出稳定 leader";

  for (int i = 1; i <= 20; i++) {
    ASSERT_TRUE(propose(i, "k" + std::to_string(i) + "=v" + std::to_string(i))) << "propose " << i << " failed";
  }
  // 用重试后最终确认的 leader 推导 follower（重试期间 leader 可能换人）。
  const int follower = (leader + 1) % 3;
  // 让 follower 也走到 20。
  const auto sync_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < sync_deadline && nodes[follower]->server->LogSize() < 20) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_GE(nodes[follower]->server->LogSize(), 20);

  // 杀掉 follower，继续提交并打快照 → leader 的 base 越过 follower。
  nodes[follower]->server->StopRaft();
  nodes[follower].reset();
  for (int i = 21; i <= 40; i++) {
    ASSERT_TRUE(propose(i, "k" + std::to_string(i) + "=v" + std::to_string(i))) << "propose " << i << " failed";
  }
  ASSERT_GE(nodes[leader]->server->TakeSnapshot(), 40);
  ASSERT_GT(nodes[leader]->wal->BaseIndex(), 20);

  // 重新拉起同一个目录：它只有 20 条，必须靠 InstallSnapshot 追上。
  // 每轮只允许发 1 块：验证"预算用完不阻塞、下一轮续传"的路径（budget 已在 make_node 的
  // Builder 配置里设为 1，transport 也在 Build 时注入）。
  nodes[follower] = make_node(follower, false);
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
