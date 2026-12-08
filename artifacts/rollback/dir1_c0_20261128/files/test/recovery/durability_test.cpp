//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// durability_test.cpp
//
// P0-1 / P0-2 的回归测试：
//   1) follower 必须"先 fsync 再回 ACK"（回 ACK 后立刻 kill -9，重启仍能读回）；
//   2) 日志冲突截断时，磁盘上的 WAL 也必须一起回退；
//   3) 投票记录（term + voted_for）必须先落盘再回 granted=true；
//   4) 任期抬升也要落盘，重启后不能在同一任期里二次投票。
//
// kill -9 的用例用 fork 子进程实现：父进程发请求 → 收到成功回复 → SIGKILL → 恢复文件。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/hard_state.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto TempPath(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_durability_test";
  std::filesystem::create_directories(dir);
  const auto path = dir / name;
  std::filesystem::remove(path);
  return path.string();
}

/** 试出一个能 bind 的端口（测试串行执行，不存在并发抢占）。 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 30; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

auto MakeEntries(int term, int count, lsn_t base_lsn) -> std::vector<WalEntry> {
  std::vector<WalEntry> entries;
  for (int i = 0; i < count; i++) {
    WalEntry entry;
    entry.term = term;
    entry.lsn = base_lsn + i;
    entry.payload = "payload-" + std::to_string(base_lsn + i);
    entries.push_back(std::move(entry));
  }
  return entries;
}

auto Append(TcpTransport *transport, int term, int prev_index, int prev_term, int commit,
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
    AppendEntriesReply failed;
    failed.term = -1;
    failed.success = false;
    return failed;
  }
  return reply;
}

}  // namespace

TEST(DurabilityTest, FollowerPersistsBeforeAck) {
  const auto wal_path = TempPath("follower.wal");
  const int port = PickFreePort(19601);
  ASSERT_GT(port, 0);

  WalFile wal{wal_path};
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;

  {
    // P4b：ReplicaTestEnv 装配（Build 内 RecoverFromWal，等价旧写法 SetWalFile + RecoverFromWal）。
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&wal);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    const auto reply = Append(&transport, 1, 0, 0, 3, MakeEntries(1, 3, 1));
    ASSERT_TRUE(reply.success) << "follower 应该接受日志";
    EXPECT_EQ(server.LogSize(), 3);
    EXPECT_EQ(server.PersistErrors(), 0);

    // ACK 之后、服务端还活着的时候，另一个只读句柄就应该能 recover 出 3 条。
    WalFile reader{wal_path};
    ASSERT_TRUE(reader.Open(&error)) << error;
    std::vector<WalEntry> entries;
    ASSERT_TRUE(reader.Recover(&entries, &error)) << error;
    EXPECT_EQ(entries.size(), 3U) << "回 ACK 之前必须已经写入文件";
  }
}

TEST(DurabilityTest, FollowerWalTruncatesOnConflict) {
  const auto wal_path = TempPath("conflict.wal");
  const int port = PickFreePort(19611);
  ASSERT_GT(port, 0);

  std::string error;
  {
    WalFile wal{wal_path};
    ASSERT_TRUE(wal.Open(&error)) << error;
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&wal);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    ASSERT_TRUE(Append(&transport, 1, 0, 0, 0, MakeEntries(1, 3, 1)).success);

    // 冲突：index 2 的 term 从 1 变成 2，index 3 被新记录覆盖。
    auto replacement = MakeEntries(2, 2, 2);
    const auto reply = Append(&transport, 2, 1, 1, 0, replacement);
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(server.LogSize(), 3);
  }

  // 磁盘上也必须只有 3 条，且第 2 条已经是 term=2。
  WalFile reader{wal_path};
  ASSERT_TRUE(reader.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reader.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 3U) << "冲突截断必须同步截断 WAL 文件";
  EXPECT_EQ(entries[1].term, 2);
  EXPECT_EQ(entries[1].payload, "payload-2");
}

TEST(DurabilityTest, VotePersistsTermAndVoteBeforeReply) {
  const auto hs_path = TempPath("vote.hardstate");
  const int port = PickFreePort(19621);
  ASSERT_GT(port, 0);

  std::string error;
  {
    HardState hard_state{hs_path};
    ASSERT_TRUE(hard_state.Load(&error)) << error;
    // P4b：WithHardState + 默认 WithRecovery(true)：Build 内 RecoverFromWal → LoadHardState
    // （旧写法的手工 SetHardState + LoadHardState 序列）。
    ReplicaTestEnv env{0, port};
    env.WithHardState(&hard_state);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    RequestVoteRequest vote;
    vote.term = 5;
    vote.candidate_id = 1;
    vote.last_log_index = 0;
    vote.last_log_term = 0;
    RequestVoteReply reply;
    ASSERT_TRUE(transport.RequestVote(0, vote, &reply));
    EXPECT_TRUE(reply.granted);
    EXPECT_EQ(reply.term, 5);

    // 同任期第二个候选人：必须拒绝
    vote.candidate_id = 2;
    ASSERT_TRUE(transport.RequestVote(0, vote, &reply));
    EXPECT_FALSE(reply.granted);
    EXPECT_EQ(reply.term, 5);
  }

  // 重启后：任期和投票都还在
  HardState restored{hs_path};
  ASSERT_TRUE(restored.Load(&error)) << error;
  EXPECT_EQ(restored.Term(), 5);
  EXPECT_EQ(restored.VotedFor(), 1);

  const int port2 = PickFreePort(19631);
  ASSERT_GT(port2, 0);
  ReplicaTestEnv env2{0, port2};
  env2.WithHardState(&restored);
  ASSERT_TRUE(env2.Build()) << env2.Error();
  auto &server2 = env2.Server();
  EXPECT_EQ(server2.Term(), 5);
  ASSERT_TRUE(server2.Start());

  TcpTransport transport{std::vector<int>{port2}};
  RequestVoteRequest vote;
  vote.term = 5;
  vote.candidate_id = 2;
  RequestVoteReply reply;
  ASSERT_TRUE(transport.RequestVote(0, vote, &reply));
  EXPECT_FALSE(reply.granted) << "重启后不能在同一任期里改投别人";

  // 新任期可以投给别人
  vote.term = 6;
  ASSERT_TRUE(transport.RequestVote(0, vote, &reply));
  EXPECT_TRUE(reply.granted);
  EXPECT_EQ(reply.term, 6);
}

TEST(DurabilityTest, AppendEntriesTermIsPersisted) {
  const auto hs_path = TempPath("term.hardstate");
  const int port = PickFreePort(19641);
  ASSERT_GT(port, 0);

  std::string error;
  {
    HardState hard_state{hs_path};
    ASSERT_TRUE(hard_state.Load(&error));
    ReplicaTestEnv env{0, port};
    env.WithHardState(&hard_state);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    // 只抬任期，不带日志
    const auto reply = Append(&transport, 7, 0, 0, 0, {});
    EXPECT_TRUE(reply.success);
  }

  HardState restored{hs_path};
  ASSERT_TRUE(restored.Load(&error)) << error;
  EXPECT_EQ(restored.Term(), 7);

  const int port2 = PickFreePort(19651);
  ASSERT_GT(port2, 0);
  ReplicaTestEnv env2{0, port2};
  env2.WithHardState(&restored);
  ASSERT_TRUE(env2.Build()) << env2.Error();
  auto &server2 = env2.Server();
  ASSERT_TRUE(server2.Start());

  TcpTransport transport{std::vector<int>{port2}};
  RequestVoteRequest stale;
  stale.term = 6;  // 比持久化的 7 小
  stale.candidate_id = 3;
  RequestVoteReply reply;
  ASSERT_TRUE(transport.RequestVote(0, stale, &reply));
  EXPECT_FALSE(reply.granted);
  EXPECT_EQ(reply.term, 7) << "重启后必须记得更高的任期";
}

#if !defined(_WIN32)

TEST(DurabilityTest, AckSurvivesKillNine) {
  const auto wal_path = TempPath("ack_kill9.wal");
  const int port = PickFreePort(19661);
  ASSERT_GT(port, 0);

  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    WalFile wal{wal_path};
    std::string error;
    if (!wal.Open(&error)) {
      ::_exit(2);
    }
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&wal);
    if (!env.Build() || !env.Server().Start()) {
      ::_exit(3);
    }
    while (true) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  ASSERT_TRUE(TcpTransport::Probe(port, 5000)) << "子进程没起来";
  TcpTransport transport{std::vector<int>{port}};
  const auto reply = Append(&transport, 1, 0, 0, 0, MakeEntries(1, 3, 1));
  ASSERT_TRUE(reply.success) << "follower 应该先落盘再回 ACK";

  ::kill(child, SIGKILL);
  int status = 0;
  ::waitpid(child, &status, 0);

  WalFile reader{wal_path};
  std::string error;
  ASSERT_TRUE(reader.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reader.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 3U) << "收到过 ACK 的日志在 kill -9 后必须还在";
  EXPECT_EQ(entries[0].payload, "payload-1");
  EXPECT_EQ(entries[2].lsn, 3);
}

TEST(DurabilityTest, VoteSurvivesKillNine) {
  const auto hs_path = TempPath("vote_kill9.hardstate");
  const int port = PickFreePort(19671);
  ASSERT_GT(port, 0);

  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    HardState hard_state{hs_path};
    std::string error;
    if (!hard_state.Load(&error)) {
      ::_exit(2);
    }
    ReplicaTestEnv env{0, port};
    env.WithHardState(&hard_state);
    if (!env.Build() || !env.Server().Start()) {
      ::_exit(3);
    }
    while (true) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  ASSERT_TRUE(TcpTransport::Probe(port, 5000)) << "子进程没起来";
  TcpTransport transport{std::vector<int>{port}};
  RequestVoteRequest vote;
  vote.term = 9;
  vote.candidate_id = 1;
  RequestVoteReply reply;
  ASSERT_TRUE(transport.RequestVote(0, vote, &reply));
  ASSERT_TRUE(reply.granted);

  ::kill(child, SIGKILL);
  int status = 0;
  ::waitpid(child, &status, 0);

  HardState restored{hs_path};
  std::string error;
  ASSERT_TRUE(restored.Load(&error)) << error;
  EXPECT_EQ(restored.Term(), 9);
  EXPECT_EQ(restored.VotedFor(), 1) << "投出去的票在 kill -9 后必须还在";
}

#endif

}  // namespace bustub::replication
