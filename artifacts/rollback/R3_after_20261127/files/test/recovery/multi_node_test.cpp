//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// multi_node_test.cpp
//
// Identification: test/recovery/multi_node_test.cpp
//
// T1：参数化节点数（N=5）的集群用例，和产品路径一样用真实 socket + ReplicaServer。
// 覆盖：
//   1) 5 节点选举 + 日志复制；
//   2) 5 节点挂 2 个 follower 仍可提交（quorum=3）；
//   3) 5 节点挂 3 个（含 leader）失去 quorum：无 leader、写失败。
//
// POSIX-only：集群测试对 Windows 调度时序敏感，仓库里其它集群测试也按此约定。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"

#if !defined(_WIN32)

namespace bustub::replication {

namespace {

auto PickFreePort(int base_port, const std::vector<int> &used) -> int {
  for (int port = base_port; port < base_port + 120; port++) {
    bool duplicate = false;
    for (int old : used) {
      if (old == port) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      continue;
    }
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return predicate();
}

/** 5 节点真实 socket 集群。 */
class Cluster {
 public:
  auto Start(int nodes, int base_port, bool lease_read = false) -> bool {
    nodes_ = nodes;
    lease_read_ = lease_read;
    for (int i = 0; i < nodes; i++) {
      const int port = PickFreePort(base_port + i * 200, ports_);
      if (port <= 0) {
        return false;
      }
      ports_.push_back(port);
    }
    transport_ = std::make_unique<TcpTransport>(ports_);
    for (int i = 0; i < nodes; i++) {
      auto server = std::make_unique<ReplicaServer>(i, ports_[i]);
      auto state_machine = std::make_unique<KvStateMachine>();
      server->SetStateMachine(state_machine.get());
      state_machines_.push_back(std::move(state_machine));
      server->SetClusterPorts(ports_);
      server->SetElectionTimeoutMs(250);
      server->SetHeartbeatMs(50);
      server->SetLeaseReadEnabled(lease_read_);
      server->SetLeaseDurationMs(60);
      server->SetMaxClockDriftMs(10);
      server->SetTransport(transport_.get());
      if (!server->Start()) {
        return false;
      }
      servers_.push_back(std::move(server));
    }
    for (auto &server : servers_) {
      server->StartRaft();
    }
    return WaitLeader(8000);
  }

  auto WaitLeader(int timeout_ms) -> bool {
    return WaitUntil([this] { return LeaderCount() == 1; }, timeout_ms);
  }

  auto LeaderCount() -> int {
    int count = 0;
    for (auto &server : servers_) {
      if (server != nullptr && server->GetRole() == Role::LEADER) {
        count++;
      }
    }
    return count;
  }

  auto LeaderIndex() -> int {
    for (int i = 0; i < static_cast<int>(servers_.size()); i++) {
      if (servers_[i] != nullptr && servers_[i]->GetRole() == Role::LEADER) {
        return i;
      }
    }
    return -1;
  }

  auto Propose(const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool {
    const int leader = LeaderIndex();
    if (leader < 0) {
      return false;
    }
    return transport_->Propose(leader, payload, lsn, reply);
  }

  auto AllLogsAtLeast(int target, int timeout_ms) -> bool {
    return WaitUntil(
        [this, target] {
          for (auto &server : servers_) {
            if (server != nullptr && server->GetRole() != Role::LEADER && server->LogSize() < target) {
              return false;
            }
            if (server != nullptr && server->GetRole() == Role::LEADER && server->LogSize() < target) {
              return false;
            }
          }
          return true;
        },
        timeout_ms);
  }

  void StopNode(int index) {
    if (index < 0 || index >= static_cast<int>(servers_.size()) || servers_[index] == nullptr) {
      return;
    }
    servers_[index]->StopRaft();
    servers_[index]->Stop();
    servers_[index].reset();
  }

  void StopAll() {
    for (auto &server : servers_) {
      if (server != nullptr) {
        server->StopRaft();
        server->Stop();
        server.reset();
      }
    }
    servers_.clear();
    state_machines_.clear();
    transport_.reset();
    ports_.clear();
  }

  auto Size() const -> int { return static_cast<int>(servers_.size()); }
  auto Server(int index) -> ReplicaServer * { return servers_[index].get(); }
  auto Transport() -> TcpTransport * { return transport_.get(); }

 private:
  int nodes_{0};
  bool lease_read_{false};
  std::vector<int> ports_;
  std::unique_ptr<TcpTransport> transport_;
  std::vector<std::unique_ptr<ReplicaServer>> servers_;
  std::vector<std::unique_ptr<KvStateMachine>> state_machines_;
};

}  // namespace

TEST(MultiNodeTest, FiveNodesElectAndReplicate) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(5, 26100)) << "5 节点集群没有选出唯一 leader";

  for (int i = 1; i <= 20; i++) {
    ProposeReply reply;
    ASSERT_TRUE(cluster.Propose("k=v" + std::to_string(i), i, &reply)) << "propose " << i;
    ASSERT_TRUE(reply.success) << "propose " << i << " term=" << reply.term;
  }
  EXPECT_TRUE(cluster.AllLogsAtLeast(20, 5000));

  cluster.StopAll();
}

TEST(MultiNodeTest, FiveNodesTolerateTwoFollowerFailures) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(5, 26300));
  const int leader = cluster.LeaderIndex();
  ASSERT_GE(leader, 0);

  // 挂掉两个非 leader：quorum 仍为 3/5，写必须成功。
  int killed = 0;
  for (int i = 0; i < cluster.Size() && killed < 2; i++) {
    if (i == leader) {
      continue;
    }
    cluster.StopNode(i);
    killed++;
  }
  ASSERT_EQ(killed, 2);

  ProposeReply reply;
  ASSERT_TRUE(cluster.Propose("survive", 1, &reply));
  EXPECT_TRUE(reply.success) << "5 节点挂 2 个仍应满足 quorum=3";

  cluster.StopAll();
}

TEST(MultiNodeTest, FiveNodesLoseQuorumWithoutThree) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(5, 26500));
  const int leader = cluster.LeaderIndex();
  ASSERT_GE(leader, 0);

  // 挂掉 leader + 两个其它节点：只剩 2 个，少于 quorum=3。
  cluster.StopNode(leader);
  int killed = 1;
  for (int i = 0; i < cluster.Size() && killed < 3; i++) {
    if (i == leader || cluster.Server(i) == nullptr) {
      continue;
    }
    cluster.StopNode(i);
    killed++;
  }
  ASSERT_EQ(killed, 3);

  EXPECT_TRUE(WaitUntil([&cluster] { return cluster.LeaderCount() == 0; }, 3000)) << "失去 quorum 后不应再有 leader";

  ProposeReply reply;
  const bool transport_ok = cluster.Propose("should-fail", 1, &reply);
  if (transport_ok) {
    EXPECT_FALSE(reply.success) << "没有 quorum 时写入必须失败";
  }

  cluster.StopAll();
}

TEST(MultiNodeTest, ReadIndexRejectsStaleLeaderAfterPartition) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(5, 26700));
  int leader = cluster.LeaderIndex();
  ASSERT_GE(leader, 0);

  // 先写一个已提交的值，保证隔离后旧 leader 本地仍有它。
  ProposeReply write_reply;
  ASSERT_TRUE(cluster.Propose("k=v", 1, &write_reply));
  ASSERT_TRUE(write_reply.success);

  // 把 leader → 所有 peer 的方向全部丢包；旧实现靠 last_ack_ 近似，可能仍返回成功。
  for (int peer = 0; peer < cluster.Size(); peer++) {
    if (peer != leader) {
      cluster.Transport()->SetNetworkFaults(peer, NetworkFaults{true, 0, 0});
    }
  }
  QueryRequest query;
  query.key = "k";
  QueryReply partitioned_reply;
  const bool rpc_ok = cluster.Transport()->Query(leader, query, &partitioned_reply);
  EXPECT_TRUE(!rpc_ok || !partitioned_reply.success) << "旧 leader 失去多数派联系后，ReadIndex 必须失败而不是返回旧值";

  // 恢复网络，让集群重新确认 leader；查询应成功。
  cluster.Transport()->ClearNetworkFaults();
  ASSERT_TRUE(cluster.WaitLeader(8000));
  const auto new_leader = cluster.LeaderIndex();
  ASSERT_GE(new_leader, 0);
  QueryReply healed_reply;
  ASSERT_TRUE(cluster.Transport()->Query(new_leader, query, &healed_reply));
  EXPECT_TRUE(healed_reply.success);
  EXPECT_TRUE(healed_reply.found);
  EXPECT_EQ(healed_reply.value, "v");

  cluster.StopAll();
}

TEST(MultiNodeTest, LeaderNoopCommitsBeforeRead) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(5, 26850));
  int leader = -1;
  ASSERT_TRUE(WaitUntil(
      [&cluster, &leader] {
        leader = cluster.LeaderIndex();
        return leader >= 0 && cluster.Server(leader)->CurrentTermCommitted();
      },
      5000))
      << "leader 上任后没有提交当前任期 no-op";

  // 选举/心跳可能刚好换主：重试几次，始终用当前 leader。
  QueryReply reply;
  for (int attempt = 0; attempt < 20; attempt++) {
    leader = cluster.LeaderIndex();
    if (leader < 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    QueryRequest query;
    query.key = "missing";
    if (cluster.Transport()->Query(leader, query, &reply) && reply.success) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_TRUE(reply.success) << "no-op 提交后读必须成功";
  EXPECT_FALSE(reply.found);
  cluster.StopAll();
}

TEST(MultiNodeTest, LeaseReadFastPathAndPartitionFallback) {
  Cluster cluster;
  ASSERT_TRUE(cluster.Start(5, 26950, true));

  int leader = cluster.LeaderIndex();
  ASSERT_GE(leader, 0);
  ProposeReply write_reply;
  ASSERT_TRUE(cluster.Propose("k=v", 1, &write_reply));
  ASSERT_TRUE(write_reply.success);
  ASSERT_TRUE(WaitUntil(
      [&cluster, &leader] {
        leader = cluster.LeaderIndex();
        return leader >= 0 && cluster.Server(leader)->LeaseValid();
      },
      5000))
      << "leader 没有获得 lease";

  QueryRequest query;
  query.key = "k";
  QueryReply reply;
  ASSERT_TRUE(cluster.Transport()->Query(leader, query, &reply));
  EXPECT_TRUE(reply.success);
  EXPECT_TRUE(reply.found);
  EXPECT_EQ(reply.value, "v");
  EXPECT_GT(cluster.Server(leader)->LeaseReads(), 0U) << "lease 有效时应走本地快路径";

  // 隔离当前 leader 的所有出站方向：lease 过期后必须回退/失败，不能一直读旧值。
  const int old_leader = leader;
  for (int peer = 0; peer < cluster.Size(); peer++) {
    if (peer != old_leader) {
      cluster.Transport()->SetNetworkFaults(peer, NetworkFaults{true, 0, 0});
    }
  }
  EXPECT_TRUE(WaitUntil([&cluster, old_leader] { return !cluster.Server(old_leader)->LeaseValid(); }, 2000))
      << "分区后旧 leader 的 lease 应很快失效";
  QueryReply partitioned_reply;
  const bool rpc_ok = cluster.Transport()->Query(old_leader, query, &partitioned_reply);
  EXPECT_TRUE(!rpc_ok || !partitioned_reply.success) << "lease 过期后旧 leader 必须拒绝读";

  cluster.Transport()->ClearNetworkFaults();
  ASSERT_TRUE(cluster.WaitLeader(8000));
  const auto new_leader = cluster.LeaderIndex();
  ASSERT_GE(new_leader, 0);
  QueryReply healed_reply;
  ASSERT_TRUE(cluster.Transport()->Query(new_leader, query, &healed_reply));
  EXPECT_TRUE(healed_reply.success);
  EXPECT_TRUE(healed_reply.found);
  EXPECT_EQ(healed_reply.value, "v");
  cluster.StopAll();
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
