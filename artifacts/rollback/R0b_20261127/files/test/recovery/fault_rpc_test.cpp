//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// fault_rpc_test.cpp
//
// 回归：网络故障注入必须能通过 RPC 远程设置（演示控制台/演练用）。
//
// 之前 SetNetworkFaults 只在进程内测试里用；现在加了一个无认证的演示 RPC：
//   client --SetPeerFaults--> node → node.transport->SetNetworkFaults(peer)
// 这个测试验证：设置后节点发往该 peer 的 RPC 真的被丢掉（dropped 计数增长），
// 清除后节点还能正常选举（隔离确实被解除）。
//
// POSIX-only：依赖真实 socket + 2 节点选举时序。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdint>
#include <functional>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/tcp_transport.h"

#if !defined(_WIN32)

namespace bustub::replication {

namespace {

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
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
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return predicate();
}

}  // namespace

TEST(FaultRpcTest, SetPeerFaultsDropsOutgoingRpcAndCanBeHealed) {
  const int port_a = PickFreePort(25601);
  const int port_b = PickFreePort(25641);
  ASSERT_GT(port_a, 0);
  ASSERT_GT(port_b, 0);
  const std::vector<int> ports{port_a, port_b};
  TcpTransport transport{ports};

  ReplicaServer node_a{0, port_a};
  node_a.SetClusterPorts(ports);
  node_a.SetElectionTimeoutMs(60);
  node_a.SetHeartbeatMs(20);
  node_a.SetTransport(&transport);
  // 故障注入 RPC 默认关闭；测试里显式打开。
  node_a.SetFaultInjectionEnabled(true);
  ReplicaServer node_b{1, port_b};
  node_b.SetClusterPorts(ports);
  node_b.SetElectionTimeoutMs(60);
  node_b.SetHeartbeatMs(20);
  node_b.SetTransport(&transport);
  ASSERT_TRUE(node_a.Start());
  ASSERT_TRUE(node_b.Start());

  // 0. 未打开 --allow-fault-rpc 时必须拒绝（安全默认值）。
  {
    PeerFaultsRequest denied_request;
    denied_request.peer = 1;
    denied_request.partition = true;
    PeerFaultsReply denied_reply;
    ASSERT_TRUE(transport.SetPeerFaults(1, denied_request, &denied_reply));
    EXPECT_FALSE(denied_reply.success) << "node_b 没有显式打开故障注入，必须拒绝";
  }

  // 1. 从外部把 node_a → node_b 方向丢包（node_b 只做被动投票者，不跑 RaftLoop）。
  PeerFaultsRequest request;
  request.peer = 1;
  request.partition = true;
  PeerFaultsReply reply;
  ASSERT_TRUE(transport.SetPeerFaults(0, request, &reply));
  ASSERT_TRUE(reply.success) << "节点没有接受故障注入 RPC";

  node_a.StartRaft();
  // node_a 会周期性选举，但发往 node_b 的 RequestVote 全被丢掉 → 选不出 leader，dropped 增长。
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  EXPECT_NE(node_a.GetRole(), Role::LEADER);

  request.partition = false;
  ASSERT_TRUE(transport.SetPeerFaults(0, request, &reply));
  EXPECT_TRUE(reply.success);
  EXPECT_GE(reply.dropped, 1U) << "隔离期间应该有 RPC 被丢弃；dropped=" << reply.dropped;

  // 2. 清除故障后，两节点（quorum=2）应该能选出 node_a 为 leader。
  EXPECT_TRUE(WaitUntil([&node_a] { return node_a.GetRole() == Role::LEADER; }, 5000)) << "恢复网络后仍然选不出 leader";

  node_a.StopRaft();
  node_a.Stop();
  node_b.Stop();
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
