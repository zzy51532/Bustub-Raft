//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// append_batch_test.cpp
//
// Identification: test/recovery/append_batch_test.cpp
//
// 回归：AppendEntries 必须分批。
//
// 背景：协议单帧上限 8MiB、单次条目上限 4096。之前 ReplicateOnce 把
// `Slice(next, LastIndex)` 整包塞进一帧：一旦 follower 落后超过 4096 条（或 payload
// 撑爆 8MiB），EncodeAppendRequest 直接失败，传输层把它当网络失败，next_index 不前进，
// 复制永久停滞。这个测试就是钉住“落后很多也能分窗追上”。
//
// 两个用例：
//   1) 5000 条小记录（超过 4096 条目上限）；
//   2) 10 条 900KiB 大记录（总 9MiB，超过 8MiB 帧上限）。
//
// POSIX-only：依赖真实 socket + 2 节点选举（Windows 上集群测试时序不稳）。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_append_batch_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

auto MakeEntries(int count, std::size_t payload_bytes) -> std::vector<WalEntry> {
  std::vector<WalEntry> entries;
  entries.reserve(static_cast<std::size_t>(count));
  for (int i = 1; i <= count; i++) {
    WalEntry entry;
    entry.term = 1;
    entry.lsn = i;
    // 大 payload 用例：填到指定字节数；小 payload 用例：短字符串。
    entry.payload = "k=v" + std::to_string(i);
    if (payload_bytes > entry.payload.size()) {
      entry.payload.resize(payload_bytes, 'x');
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

/**
 * 起一个 2 节点集群：leader 的 WAL 预先装满 entries，follower 从空开始。
 * 只让 leader 跑 RaftLoop（follower 只被动响应投票/复制），保证选举时序确定。
 */
auto RunCatchUp(const std::string &name, const std::vector<WalEntry> &entries, int base_port) -> bool {
  const auto dir = TempDir(name);
  const auto wal_path = (std::filesystem::path(dir) / "leader.wal").string();
  WalFile wal{wal_path};
  std::string error;
  if (!wal.Open(&error) || !wal.AppendBatch(entries, &error)) {
    std::fprintf(stderr, "setup wal failed: %s\n", error.c_str());
    return false;
  }

  const int leader_port = PickFreePort(base_port);
  const int follower_port = PickFreePort(base_port + 60);
  if (leader_port <= 0 || follower_port <= 0 || leader_port == follower_port) {
    std::fprintf(stderr, "no free ports\n");
    return false;
  }
  std::vector<int> ports{leader_port, follower_port};
  TcpTransport transport{ports};

  ReplicaTestEnv leader_env{0, leader_port};
  leader_env.Config().peers = ports;
  leader_env.Config().election_timeout_ms = 120;
  leader_env.Config().heartbeat_ms = 20;
  // 旧写法 SetWalFile + RecoverFromWal 由 Builder 的固定序列 + WithRecovery()（Build 内
  // RecoverFromWal，顺带启动 WalWriter）等价完成。
  leader_env.WithStorageEngine(&wal).WithTransport(&transport);
  if (!leader_env.Build()) {
    std::fprintf(stderr, "leader build failed: %s\n", leader_env.Error().c_str());
    return false;
  }
  auto &leader = leader_env.Server();

  ReplicaTestEnv follower_env{1, follower_port};
  follower_env.Config().peers = ports;
  follower_env.Config().election_timeout_ms = 120;
  follower_env.Config().heartbeat_ms = 20;
  follower_env.WithTransport(&transport);
  if (!follower_env.Build()) {
    std::fprintf(stderr, "follower build failed: %s\n", follower_env.Error().c_str());
    return false;
  }
  auto &follower = follower_env.Server();

  if (!leader.Start() || !follower.Start()) {
    return false;
  }
  leader.StartRaft();

  const auto elected = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < elected && leader.GetRole() != Role::LEADER) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (leader.GetRole() != Role::LEADER) {
    std::fprintf(stderr, "leader not elected\n");
    leader.StopRaft();
    leader.Stop();
    follower.Stop();
    return false;
  }

  const auto target = static_cast<int>(entries.size());
  const auto catch_up = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (std::chrono::steady_clock::now() < catch_up && follower.LogSize() < target) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const bool logs_match = follower.LogSize() >= target;

  // leader 的条目 term 与当前任期相同，所以追平后 commit 也应该推到 target；
  // follower 的 commit 要等下一次心跳携带 leader_commit。
  const auto committed = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < committed && follower.CommitIndex() < target) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const bool commits_match = follower.CommitIndex() >= target;

  if (!logs_match) {
    std::fprintf(stderr, "stalled at log %d/%d — AppendEntries batching regression?\n", follower.LogSize(), target);
  }
  if (!commits_match) {
    std::fprintf(stderr, "commit %d/%d\n", follower.CommitIndex(), target);
  }

  leader.StopRaft();
  leader.Stop();
  follower.Stop();
  return logs_match && commits_match;
}

}  // namespace

TEST(AppendBatchTest, FollowerCatchesUp5000EntryBacklog) {
  // 5000 > kMaxEntriesPerRequest(4096)：修复前整包编码失败，复制永久停滞。
  ASSERT_TRUE(RunCatchUp("small-5000", MakeEntries(5000, 0), 25101));
}

TEST(AppendBatchTest, LargePayloadsStayUnderFrameBudget) {
  // 10 × 900KiB = 9MiB > 8MiB 帧上限：修复前同样编码失败；修复后按字节预算分批（约 8+2）。
  ASSERT_TRUE(RunCatchUp("large-9mib", MakeEntries(10, 900U * 1024U), 25201));
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
