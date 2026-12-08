//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// election_test.cpp
//
// P0-4：选举不再在进程内"模拟投票"，而是真的发 RequestVote RPC：
//   1) 候选人拿到多数派 grant 才成为 leader；
//   2) PreVote 只探口风，不改对端的 term/votedFor；
//   3) CheckQuorum：多数派失联时旧 leader 必须退位；
//   4) 心跳定时器让 leader 在空闲时也持续刷新 follower 的"我还在"。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <functional>
#include <memory>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "legacy/replication/replicated_wal.h"
#include "replication/tcp_transport.h"

// P4b：本文件回归的是 legacy 的进程内 Raft harness `ReplicatedWal`（已标 [[deprecated]]：
// 仅测试保留，生产 target 不链接）。它的进程内同步复制语义无法机械迁移到 ReplicaServer
// 的 socket 语义，因此测试保留，并在本 TU 内局部关闭 deprecation 警告。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

namespace bustub::replication {

namespace {

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 30; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/** 起 N 个 follower 进程对象（真实 TCP 服务端）。 */
struct Cluster {
  std::vector<std::unique_ptr<ReplicaServer>> servers;
  std::vector<int> ports;

  auto Start(int count, int base_port) -> bool {
    for (int i = 0; i < count; i++) {
      const int port = PickFreePort(base_port + i * 20);
      if (port < 0) {
        return false;
      }
      ports.push_back(port);
      auto server = std::make_unique<ReplicaServer>(i, port);
      if (!server->Start()) {
        return false;
      }
      servers.push_back(std::move(server));
    }
    return true;
  }
};

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return predicate();
}

}  // namespace

TEST(ElectionTest, ElectionUsesRequestVoteRpc) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(3, 19501));

  TcpTransport transport{cluster.ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(200);
  wal.SetHeartbeatMs(40);
  wal.SetRaftTransport(&transport);

  const int leader = wal.ElectLeaderOverRpc();
  EXPECT_EQ(leader, 0) << "TCP 模式下候选人固定是本地副本 0";
  EXPECT_EQ(wal.LeaderId(), 0);

  // 被拉票的 follower（id 1、2）任期必须被真实投票抬到 1；
  // 副本 0 是本进程自己，不需要给自己发 RPC。
  EXPECT_EQ(cluster.servers[1]->Term(), 1);
  EXPECT_EQ(cluster.servers[2]->Term(), 1);
}

TEST(ElectionTest, PreVoteDoesNotChangeTerm) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(1, 19551));
  TcpTransport transport{cluster.ports};

  RequestVoteRequest request;
  request.term = 5;
  request.candidate_id = 0;
  request.last_log_index = 0;
  request.last_log_term = 0;
  request.pre_vote = true;

  RequestVoteReply reply;
  ASSERT_TRUE(transport.RequestVote(0, request, &reply));
  EXPECT_TRUE(reply.granted);
  EXPECT_EQ(cluster.servers[0]->Term(), 0) << "PreVote 不能抬对端任期";

  request.pre_vote = false;
  ASSERT_TRUE(transport.RequestVote(0, request, &reply));
  EXPECT_TRUE(reply.granted);
  EXPECT_EQ(cluster.servers[0]->Term(), 5) << "正式投票才抬任期";
}

TEST(ElectionTest, LeaderStepsDownWithoutQuorum) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(3, 19601));

  TcpTransport transport{cluster.ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(150);
  wal.SetHeartbeatMs(30);
  wal.SetRaftTransport(&transport);
  ASSERT_EQ(wal.ElectLeaderOverRpc(), 0);

  // 多数派失联：CheckQuorum 必须在几个 election timeout 内让旧 leader 退位。
  wal.KillReplica(1);
  wal.KillReplica(2);
  EXPECT_TRUE(WaitUntil([&wal] { return wal.LeaderId() < 0; }, 3000))
      << "多数派失联后 leader 仍然在位（CheckQuorum 没生效）";
}

TEST(ElectionTest, HeartbeatKeepsLeaderAlive) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(3, 19651));

  TcpTransport transport{cluster.ports};
  ReplicatedWal wal{3};
  wal.SetElectionTimeoutMs(200);
  wal.SetHeartbeatMs(30);
  wal.SetRaftTransport(&transport);
  ASSERT_EQ(wal.ElectLeaderOverRpc(), 0);

  // 空闲 1s（> 5 个 election timeout）：心跳必须持续刷新 last_ack_，否则 leader 会退位。
  std::this_thread::sleep_for(std::chrono::milliseconds(1000));
  EXPECT_EQ(wal.LeaderId(), 0) << "空闲时心跳没续上，leader 被 CheckQuorum 误杀";
}

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
