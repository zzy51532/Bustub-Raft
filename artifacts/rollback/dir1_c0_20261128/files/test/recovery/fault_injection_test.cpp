//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// fault_injection_test.cpp
//
// 故障注入：验证"失败路径"本身是对的。
//   1) WAL append 失败 → 不能回 ACK，重启后不能出现只写了一半的日志；
//   2) recover 失败 → 拒绝启动（宁可不可用，也不能带着残缺日志服务）；
//   3) 快照保存失败 → 不能回收 WAL、不能推进 snapshot_index；
//   4) 分块安装最后一块落盘失败 → 不能重置本地日志/状态机。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/crc32.h"
#include "replication/fault_injection.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_fault_injection_test" / name;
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

}  // namespace

TEST(FaultInjectionTest, AppendFailureIsNotAcknowledgedAndNotPersisted) {
  const auto dir = TempDir("append");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  const int port = PickFreePort(20101);
  ASSERT_GT(port, 0);

  {
    WalLog wal{wal_dir};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    FaultPlan plan;
    plan.fail_append_at = 2;  // 第 1 次成功落盘，第 2 次注入失败
    FaultyWalStorage faulty{&wal, plan};

    // P4b：ReplicaTestEnv 装配；默认 WithRecovery(true) 在 Build 内 RecoverFromWal。
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&faulty);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    ASSERT_TRUE(AppendEntries(&transport, 1, 0, 0, 1, std::vector<WalEntry>{MakeEntry(1, 1, "a=1")}).success);
    const auto failed = AppendEntries(&transport, 1, 1, 1, 2, std::vector<WalEntry>{MakeEntry(1, 2, "b=2")});
    EXPECT_FALSE(failed.success) << "落盘失败必须把失败传给客户端";
    EXPECT_EQ(server.PersistErrors(), 1);
    EXPECT_EQ(faulty.InjectedFailures(), 1);
  }

  // 重启：磁盘上只有第 1 条（第 2 条从未落盘）。
  WalLog reopened{wal_dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 1U) << "未 ACK 的记录绝不能在重启后冒出来";
  EXPECT_EQ(entries[0].payload, "a=1");
}

TEST(FaultInjectionTest, RecoverFailureRefusesToStart) {
  const auto dir = TempDir("recover");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  WalLog wal{wal_dir};
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;
  ASSERT_TRUE(wal.AppendBatch({MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2")}, &error)) << error;

  FaultPlan plan;
  plan.fail_recover_at = 1;
  FaultyWalStorage faulty{&wal, plan};
  const int port = PickFreePort(20111);
  ASSERT_GT(port, 0);
  // P4b：恢复失败 = Build 失败（Build 内 RecoverFromWal 失败会让 Builder 返回 nullptr）。
  ReplicaTestEnv env{0, port};
  env.WithStorageEngine(&faulty);
  EXPECT_FALSE(env.Build()) << "恢复失败必须拒绝启动";
  EXPECT_FALSE(env.Error().empty());
}

TEST(FaultInjectionTest, SnapshotSaveFailureDoesNotCompactWalOrAdvanceIndex) {
  const auto dir = TempDir("snapshot");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  const int port = PickFreePort(20121);
  ASSERT_GT(port, 0);

  WalLog wal{wal_dir};
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;
  SnapshotStore store{snap_dir};
  KvStateMachine kv;
  ReplicaTestEnv env{0, port};
  env.WithStorageEngine(&wal).WithStateMachine(&kv).WithSnapshotStore(&store);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());

  TcpTransport transport{std::vector<int>{port}};
  ASSERT_TRUE(
      AppendEntries(&transport, 1, 0, 0, 4,
                    std::vector<WalEntry>{MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2"), MakeEntry(1, 3, "c=3"),
                                          MakeEntry(1, 4, "d=4")})
          .success);

  store.SetFaultInjection(1);
  EXPECT_EQ(server.TakeSnapshot(), -1) << "快照落盘失败必须返回失败";
  EXPECT_EQ(store.LatestIndex(), 0);
  EXPECT_EQ(server.SnapshotIndex(), 0);
  EXPECT_EQ(wal.BaseIndex(), 0) << "快照没写成，WAL 一条都不能回收";
  EXPECT_EQ(server.LastApplied(), 4) << "状态机不受快照失败影响";
  EXPECT_EQ(server.PersistErrors(), 1);

  // 故障只注入一次：重试必须成功，然后才允许回收。
  EXPECT_EQ(server.TakeSnapshot(), 4);
  EXPECT_EQ(store.LatestIndex(), 4);
  EXPECT_EQ(wal.BaseIndex(), 4);
}

TEST(FaultInjectionTest, InstallChunkSaveFailureKeepsLocalLogIntact) {
  const auto dir = TempDir("install");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  const int port = PickFreePort(20131);
  ASSERT_GT(port, 0);

  WalLog wal{wal_dir};
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;
  SnapshotStore store{snap_dir};
  KvStateMachine kv;
  ReplicaTestEnv env{0, port};
  env.WithStorageEngine(&wal).WithStateMachine(&kv).WithSnapshotStore(&store);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());

  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  leader_state.Apply(MakeEntry(1, 2, "b=2"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));

  store.SetFaultInjection(1);
  TcpTransport transport{std::vector<int>{port}};
  std::uint64_t offset = 0;
  SnapshotChunkReply last_reply;
  while (offset < state.size()) {
    const auto size = std::min<std::uint64_t>(8, state.size() - offset);
    SnapshotChunkRequest request;
    request.term = 1;
    request.leader_id = 1;
    request.last_index = 2;
    request.last_term = 1;
    request.total_bytes = state.size();
    request.offset = offset;
    request.data.assign(state.begin() + static_cast<std::ptrdiff_t>(offset),
                        state.begin() + static_cast<std::ptrdiff_t>(offset + size));
    request.chunk_crc = Crc32(request.data.data(), request.data.size());
    ASSERT_TRUE(transport.InstallSnapshotChunk(0, request, &last_reply));
    if (!last_reply.success) {
      break;
    }
    offset += size;
  }
  EXPECT_FALSE(last_reply.success) << "最后一块落盘失败必须报错";
  EXPECT_EQ(server.LogSize(), 0) << "安装失败不能重置本地日志";
  EXPECT_EQ(server.SnapshotIndex(), 0);
  EXPECT_FALSE(kv.Has("a")) << "安装失败不能改状态机";
  EXPECT_EQ(store.LatestIndex(), 0);
}

TEST(FaultInjectionTest, InstallChunkWalResetFailureIsReportedAndSurvivesRestart) {
  const auto dir = TempDir("install_wal_reset");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  const int port = PickFreePort(20141);
  ASSERT_GT(port, 0);

  KvStateMachine leader_state;
  leader_state.Apply(MakeEntry(1, 1, "a=1"));
  leader_state.Apply(MakeEntry(1, 2, "b=2"));
  std::vector<char> state;
  ASSERT_TRUE(leader_state.Serialize(&state));

  {
    WalLog wal{wal_dir};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    FaultPlan plan;
    plan.fail_reset_at = 1;  // install_base 的 ResetAtBase 第一次就失败（R-SNAP-03）
    FaultyWalStorage faulty{&wal, plan};

    SnapshotStore store{snap_dir};
    KvStateMachine kv;
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&faulty).WithStateMachine(&kv).WithSnapshotStore(&store);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    std::uint64_t offset = 0;
    SnapshotChunkReply last_reply;
    while (offset < state.size()) {
      const auto size = std::min<std::uint64_t>(8, state.size() - offset);
      SnapshotChunkRequest request;
      request.term = 1;
      request.leader_id = 1;
      request.last_index = 2;
      request.last_term = 1;
      request.total_bytes = state.size();
      request.offset = offset;
      request.data.assign(state.begin() + static_cast<std::ptrdiff_t>(offset),
                          state.begin() + static_cast<std::ptrdiff_t>(offset + size));
      request.chunk_crc = Crc32(request.data.data(), request.data.size());
      ASSERT_TRUE(transport.InstallSnapshotChunk(0, request, &last_reply));
      if (!last_reply.success) {
        break;
      }
      offset += size;
    }
    EXPECT_FALSE(last_reply.success) << "R-SNAP-03：WAL reset 失败必须把失败传给发送方";
    EXPECT_GE(server.PersistErrors(), 1) << "R-SNAP-03/08：install 失败必须计数";
    EXPECT_EQ(faulty.InjectedFailures(), 1);
    EXPECT_EQ(server.SnapshotIndex(), 0) << "install 失败不能推进 SetPosition";
  }

  // 失败后重启仍能恢复：publish 在 install_base 之前落地，RecoverFromWal 以 store 的 base
  // 跳过 WAL 旧前缀，不会出现"store 里有一份装不上的快照"或 snapshot/WAL base 分裂。
  WalLog reopened{wal_dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  SnapshotStore store{snap_dir};
  KvStateMachine kv;
  const int port2 = PickFreePort(20151);
  ASSERT_GT(port2, 0);
  // P4b：恢复成功 = Build 成功（Build 内 RecoverFromWal）。
  ReplicaTestEnv env{0, port2};
  env.WithStorageEngine(&reopened).WithStateMachine(&kv).WithSnapshotStore(&store);
  EXPECT_TRUE(env.Build()) << env.Error();
}

}  // namespace bustub::replication
