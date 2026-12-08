//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_state_test.cpp
//
// 状态机快照：P3 的核心不是"多存一个文件"，而是把**状态**和**日志**解耦。
// 这里测四层：
//   1) 状态机接口本身（LogPrefix / KV 的序列化-恢复闭环）；
//   2) 快照存储 v2（世代目录、原子发布、CRC、保留两代、坏代拒绝加载）；
//   3) 节点集成（提交 → Apply → 打快照 → 回收 WAL → 重启恢复）；
//   4) 安装快照（用前缀重建状态机，而不是把状态机当黑盒跳过）。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "gtest/gtest.h"
#include "replication/snapshot_file.h"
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

auto ProcessId() -> unsigned long {
#if defined(_WIN32)
  return static_cast<unsigned long>(_getpid());
#else
  return static_cast<unsigned long>(getpid());
#endif
}

// 临时目录按**进程**隔离，而不是固定 `%TEMP%/bustub_snapshot_state_test`：
// 多个测试进程并发跑同一个二进制时（CI 重复跑、并行跑），固定路径会被互相
// remove_all/rename，Windows 上就是 "另一个程序正在使用此文件" 的 flake。
auto TempDir(const std::string &name) -> std::string {
  static const auto root =
      std::filesystem::temp_directory_path() / ("bustub_snapshot_state_test_p" + std::to_string(ProcessId()));
  const auto dir = root / name;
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

TEST(StateMachineTest, LogPrefixRoundTrip) {
  LogPrefixStateMachine machine;
  machine.Apply(MakeEntry(1, 1, "a"));
  machine.Apply(MakeEntry(1, 2, "bb"));
  std::vector<char> state;
  ASSERT_TRUE(machine.Serialize(&state));
  ASSERT_FALSE(state.empty());

  LogPrefixStateMachine restored;
  ASSERT_TRUE(restored.Restore(state.data(), state.size()));
  ASSERT_EQ(restored.Size(), 2U);
  EXPECT_EQ(restored.Entries()[0].payload, "a");
  EXPECT_EQ(restored.Entries()[1].payload, "bb");
  EXPECT_EQ(restored.Entries()[1].lsn, 2);

  // 截断的载荷必须被拒绝，而不是解析出半条记录。
  EXPECT_FALSE(restored.Restore(state.data(), state.size() - 1));
}

TEST(StateMachineTest, KvStateCompactsManyLogEntriesIntoFewKeys) {
  KvStateMachine machine;
  for (int i = 0; i < 1000; i++) {
    machine.Apply(MakeEntry(1, i + 1, "key" + std::to_string(i % 3) + "=" + std::to_string(i)));
  }
  machine.Apply(MakeEntry(1, 1001, "-key0"));
  EXPECT_EQ(machine.Size(), 2U);

  std::vector<char> state;
  ASSERT_TRUE(machine.Serialize(&state));
  // 1000 条日志、只剩 2 个 key：快照大小应该只有几十字节，而不是随日志线性增长。
  EXPECT_LT(state.size(), 200U) << "快照大小必须由状态决定，而不是由日志长度决定";

  KvStateMachine restored;
  ASSERT_TRUE(restored.Restore(state.data(), state.size()));
  EXPECT_EQ(restored.Size(), 2U);
  EXPECT_FALSE(restored.Has("key0"));
  EXPECT_EQ(restored.Get("key1"), "997");  // 997 % 3 == 1，是 key1 的最后一次写
  EXPECT_EQ(restored.Get("key2"), "998");  // 998 % 3 == 2

  // 序列化是确定的：同一个状态两次输出必须字节相同（可用于校验/去重）。
  std::vector<char> again;
  ASSERT_TRUE(restored.Serialize(&again));
  EXPECT_EQ(state, again);
}

TEST(SnapshotStoreTest, SaveAndLoadRoundTrip) {
  const auto dir = TempDir("roundtrip");
  SnapshotStore store{dir};
  EXPECT_EQ(store.LatestIndex(), 0);
  EXPECT_EQ(store.GenerationCount(), 0U);

  std::vector<char> state{'h', 'e', 'l', 'l', 'o'};
  std::string error;
  ASSERT_TRUE(store.Save(7, 3, state, &error)) << error;
  EXPECT_EQ(store.LatestIndex(), 7);
  EXPECT_EQ(store.GenerationCount(), 1U);
  EXPECT_GT(store.SizeBytes(), 5U);

  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 7);
  EXPECT_EQ(term, 3);
  EXPECT_EQ(loaded, state);
}

TEST(SnapshotStoreTest, KeepsOnlyLatestGenerations) {
  const auto dir = TempDir("generations");
  SnapshotStore store{dir};
  std::string error;
  for (int i = 5; i <= 9; i++) {
    ASSERT_TRUE(store.Save(i, 1, std::vector<char>{static_cast<char>('0' + i)}, &error)) << error;
  }
  EXPECT_EQ(store.LatestIndex(), 9);
  EXPECT_EQ(store.GenerationCount(), 2U) << "默认只保留最近两代";
  EXPECT_TRUE(std::filesystem::exists((std::filesystem::path(dir) / "snap-9").string()));
  EXPECT_TRUE(std::filesystem::exists((std::filesystem::path(dir) / "snap-8").string()));
  EXPECT_FALSE(std::filesystem::exists((std::filesystem::path(dir) / "snap-5").string()));

  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 9);
}

TEST(SnapshotStoreTest, RejectsCorruptState) {
  const auto dir = TempDir("corrupt-state");
  SnapshotStore store{dir};
  std::string error;
  ASSERT_TRUE(store.Save(3, 1, std::vector<char>{'a', 'b', 'c'}, &error)) << error;

  // 翻一个字节：CRC 必须发现，且绝不能把坏数据交给状态机。
  const auto state_path = (std::filesystem::path(dir) / "snap-3" / "state.bin").string();
  {
    std::fstream file(state_path, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(1);
    const char bad = 'Z';
    file.write(&bad, 1);
  }
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  EXPECT_FALSE(store.Load(&index, &term, &loaded, &error));
  EXPECT_FALSE(error.empty());
}

TEST(SnapshotStoreTest, RejectsMissingManifestAndIncompleteTmp) {
  const auto dir = TempDir("broken");
  SnapshotStore store{dir};
  std::string error;
  ASSERT_TRUE(store.Save(4, 2, std::vector<char>{'x'}, &error)) << error;

  // 半截的临时目录不是一代：不应该影响最新一代的读取。
  const auto tmp_dir = std::filesystem::path(dir) / "snap-5.tmp";
  std::filesystem::create_directories(tmp_dir);
  {
    std::ofstream out((tmp_dir / "state.bin").string(), std::ios::binary);
    out << "half";
  }
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 4);
  EXPECT_EQ(store.CleanupBroken(), 1U);
  EXPECT_FALSE(std::filesystem::exists(tmp_dir));

  // MANIFEST 丢了 = 这一代不完整：加载必须失败，而不是猜。
  std::filesystem::remove(std::filesystem::path(dir) / "snap-4" / "MANIFEST");
  EXPECT_FALSE(store.Load(&index, &term, &loaded, &error));
}

TEST(SnapshotStoreTest, RejectsManifestIndexMismatch) {
  const auto dir = TempDir("index-mismatch");
  SnapshotStore store{dir};
  std::string error;
  ASSERT_TRUE(store.Save(6, 1, std::vector<char>{'q'}, &error)) << error;

  // 把目录改名成另一个 index：MANIFEST 里的 last_index 必须和目录名一致。
  std::filesystem::rename(std::filesystem::path(dir) / "snap-6", std::filesystem::path(dir) / "snap-9");
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  EXPECT_FALSE(store.Load(&index, &term, &loaded, &error));
  EXPECT_FALSE(error.empty());
}

TEST(SnapshotStoreTest, V1SnapshotCanBeMigratedToV2Generation) {
  // v1 单文件（内容=日志前缀）→ LogPrefixStateMachine → v2 世代目录。
  // `replicationd --import-v1-snapshot` 做的就是这条链路。
  const auto dir = TempDir("migrate-v1");
  const auto v1_path = (std::filesystem::path(dir) / "legacy.snapshot").string();
  const auto v2_dir = (std::filesystem::path(dir) / "snap-v2").string();

  std::vector<WalEntry> entries;
  for (int i = 1; i <= 4; i++) {
    entries.push_back(MakeEntry(1, i, "payload-" + std::to_string(i)));
  }
  SnapshotFile v1{v1_path};
  std::string error;
  ASSERT_TRUE(v1.Write(4, 2, entries, &error)) << error;

  int last_index = 0;
  int last_term = 0;
  std::vector<WalEntry> read;
  ASSERT_TRUE(v1.Read(&last_index, &last_term, &read, &error)) << error;
  ASSERT_EQ(read.size(), 4U);

  LogPrefixStateMachine machine;
  for (const auto &entry : read) {
    machine.Apply(entry);
  }
  std::vector<char> state;
  ASSERT_TRUE(machine.Serialize(&state));

  SnapshotStore store{v2_dir};
  ASSERT_TRUE(store.Save(last_index, last_term, state, &error)) << error;

  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 4);
  EXPECT_EQ(term, 2);

  LogPrefixStateMachine restored;
  ASSERT_TRUE(restored.Restore(loaded.data(), loaded.size()));
  ASSERT_EQ(restored.Size(), 4U);
  EXPECT_EQ(restored.Entries().back().payload, "payload-4");
}

TEST(SnapshotServerTest, AppliesCommittedEntriesAndSnapshotsThenRecovers) {
  const auto dir = TempDir("server");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  const int port = PickFreePort(19901);
  ASSERT_GT(port, 0);

  KvStateMachine kv;
  SnapshotStore store{snap_dir};
  WalLog wal{wal_dir};
  wal.SetSegmentLimits(1ULL << 20, 2);
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;

  {
    // P4b：ReplicaTestEnv 装配；默认 WithRecovery(true) 在 Build 内 RecoverFromWal。
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&wal).WithStateMachine(&kv).WithSnapshotStore(&store);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    std::vector<WalEntry> entries;
    entries.push_back(MakeEntry(1, 1, "a=1"));
    entries.push_back(MakeEntry(1, 2, "b=2"));
    entries.push_back(MakeEntry(1, 3, "c=3"));
    entries.push_back(MakeEntry(1, 4, "a=9"));
    ASSERT_TRUE(AppendEntries(&transport, 1, 0, 0, 4, entries).success);

    EXPECT_EQ(server.LogSize(), 4);
    EXPECT_EQ(server.LastApplied(), 4) << "ACK 之前状态机必须已经推进";
    EXPECT_EQ(kv.Get("a"), "9");
    EXPECT_EQ(kv.Get("b"), "2");

    // 快照 + 回收：1..4 进快照，WAL 里旧段整段删掉。
    EXPECT_EQ(server.TakeSnapshot(), 4);
    EXPECT_EQ(server.SnapshotIndex(), 4);
    EXPECT_EQ(store.LatestIndex(), 4);
    EXPECT_GT(server.SnapshotBytes(), 0U);
    EXPECT_EQ(wal.BaseIndex(), 4);

    // 快照之后继续写：新条目照常提交、照常 Apply。
    ASSERT_TRUE(AppendEntries(&transport, 1, 4, 1, 5, std::vector<WalEntry>{MakeEntry(1, 5, "d=4")}).success);
    EXPECT_EQ(server.LastApplied(), 5);
    EXPECT_EQ(kv.Get("d"), "4");
    // 幂等：同一代再打一次不会多写一代。
    EXPECT_EQ(server.TakeSnapshot(), 5);
  }

  // 重启：状态机从快照恢复，WAL 只重放尾部（这里尾部是空的，因为 5 也已经进了快照）。
  WalLog reopened{wal_dir};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  KvStateMachine restored_kv;
  SnapshotStore restored_store{snap_dir};
  const int port2 = PickFreePort(19911);
  ASSERT_GT(port2, 0);
  // P4b：ReplicaTestEnv 装配，Build 内 RecoverFromWal（旧代码手工调用）。
  ReplicaTestEnv restored_env{0, port2};
  restored_env.WithStorageEngine(&reopened).WithStateMachine(&restored_kv).WithSnapshotStore(&restored_store);
  ASSERT_TRUE(restored_env.Build()) << restored_env.Error();
  auto &restored = restored_env.Server();
  EXPECT_EQ(restored.LogSize(), 5);
  EXPECT_EQ(restored.LastApplied(), 5);
  EXPECT_EQ(restored_kv.Get("a"), "9");
  EXPECT_EQ(restored_kv.Get("b"), "2");
  EXPECT_EQ(restored_kv.Get("d"), "4");
  EXPECT_EQ(restored.InMemoryLogSize(), 0U) << "快照覆盖的前缀不应装回内存";
}

TEST(SnapshotServerTest, ReplaysWalTailAfterSnapshotOnRecovery) {
  const auto dir = TempDir("tail-replay");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  std::string error;

  KvStateMachine kv;
  SnapshotStore store{snap_dir};
  WalLog wal{wal_dir};
  wal.SetSegmentLimits(1ULL << 20, 2);
  ASSERT_TRUE(wal.Open(&error)) << error;

  const int port = PickFreePort(19931);
  ASSERT_GT(port, 0);
  {
    // P4b：ReplicaTestEnv 装配；默认 WithRecovery(true) 在 Build 内 RecoverFromWal。
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&wal).WithStateMachine(&kv).WithSnapshotStore(&store);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    ASSERT_TRUE(AppendEntries(&transport, 1, 0, 0, 3,
                              std::vector<WalEntry>{MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2"),
                                                    MakeEntry(1, 3, "c=3")})
                    .success);
    ASSERT_EQ(server.TakeSnapshot(), 3);

    // 第 4 条已落盘但**未提交**：重启后它只能留在日志里，不能提前进状态机。
    ASSERT_TRUE(AppendEntries(&transport, 1, 3, 1, 3, std::vector<WalEntry>{MakeEntry(1, 4, "d=4")}).success);
    EXPECT_EQ(server.LastApplied(), 3);
    EXPECT_FALSE(kv.Has("d"));
  }

  // 重启：快照 1..3 + WAL 尾部（第 4 条，未提交）。
  WalLog reopened{wal_dir};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  KvStateMachine restored_kv;
  SnapshotStore restored_store{snap_dir};
  const int port2 = PickFreePort(19941);
  ASSERT_GT(port2, 0);
  // P4b：ReplicaTestEnv 装配，Build 内 RecoverFromWal（旧代码手工调用）。
  ReplicaTestEnv restored_env{0, port2};
  restored_env.WithStorageEngine(&reopened).WithStateMachine(&restored_kv).WithSnapshotStore(&restored_store);
  ASSERT_TRUE(restored_env.Build()) << restored_env.Error();
  auto &restored = restored_env.Server();
  EXPECT_EQ(restored.LogSize(), 4);
  EXPECT_EQ(restored.LastApplied(), 3) << "未提交的尾部不能进状态机";
  EXPECT_FALSE(restored_kv.Has("d"));
  EXPECT_EQ(restored.InMemoryLogSize(), 1U);

  // leader 追认提交点之后，尾部才被 Apply。
  ASSERT_TRUE(restored.Start());
  TcpTransport transport{std::vector<int>{port2}};
  ASSERT_TRUE(AppendEntries(&transport, 1, 4, 1, 4, {}).success);
  EXPECT_EQ(restored.LastApplied(), 4);
  EXPECT_EQ(restored_kv.Get("d"), "4");
}

}  // namespace bustub::replication
