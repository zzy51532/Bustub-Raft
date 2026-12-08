//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// cluster_faults_test.cpp
//
// 真集群 + 真网络故障注入 + 线性一致性检查。
//
//   1) 3 节点正常情况下：写 8 次、读若干次，把历史交给检查器 → 必须线性一致；
//   2) 读只能由 leader 回答：向 follower 读必须失败并带回 leader 提示；
//   3) 单向分区：leader → follower 丢 100%，多数派还在，写必须继续成功；
//      恢复之后 follower 追平，读到最新值；
//   4) 50% 丢包：重试足以让提交继续，历史仍然线性一致。
//
// POSIX-only：靠真实选举与 socket，Windows 上时序不稳（和其他对称集群测试一致）。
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
#include "replication/linearizability.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_cluster_faults_test" / name;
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

auto NowMs() -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

#if !defined(_WIN32)
TEST(ClusterFaultsTest, RealClusterHistoryIsLinearizableUnderFaults) {
  const auto base = TempDir("linearizable");
  const int base_port = PickFreePort(20201);
  ASSERT_GT(base_port, 0);
  std::vector<int> ports;
  for (int i = 0; i < 3; i++) {
    const int port = PickFreePort(base_port + i * 20);
    ASSERT_GT(port, 0);
    ports.push_back(port);
  }

  struct Node {
    std::unique_ptr<WalLog> wal;
    std::unique_ptr<KvStateMachine> kv;
    std::unique_ptr<SnapshotStore> store;
    std::unique_ptr<ReplicaServer> server;
  };
  std::vector<std::unique_ptr<Node>> nodes;
  for (int i = 0; i < 3; i++) {
    auto node = std::make_unique<Node>();
    node->wal = std::make_unique<WalLog>((std::filesystem::path(base) / ("wal-" + std::to_string(i))).string());
    node->kv = std::make_unique<KvStateMachine>();
    node->store =
        std::make_unique<SnapshotStore>((std::filesystem::path(base) / ("snap-" + std::to_string(i))).string());
    node->server = std::make_unique<ReplicaServer>(i, ports[i]);
    node->server->SetWalStorage(node->wal.get());
    node->server->SetStateMachine(node->kv.get());
    node->server->SetSnapshotStore(node->store.get());
    node->server->SetClusterPorts(ports);
    node->server->SetElectionTimeoutMs(200);
    node->server->SetHeartbeatMs(50);
    std::string error;
    ASSERT_TRUE(node->wal->Open(&error)) << error;
    ASSERT_TRUE(node->server->RecoverFromWal(&error)) << error;
    ASSERT_TRUE(node->server->Start());
    nodes.push_back(std::move(node));
  }
  TcpTransport transport{ports};
  for (auto &node : nodes) {
    node->server->SetTransport(&transport);
    node->server->StartRaft();
  }

  auto wait_leader = [&](int timeout_ms) -> int {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      for (int i = 0; i < 3; i++) {
        if (nodes[i]->server->GetRole() == Role::LEADER) {
          return i;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return -1;
  };

  const int leader = wait_leader(10000);
  ASSERT_GE(leader, 0) << "no leader";
  const int follower = (leader + 1) % 3;

  std::vector<LinearizabilityOp> history;
  auto propose = [&](const std::string &value, lsn_t lsn) -> bool {
    const auto start = NowMs();
    ProposeReply reply;
    const bool ok = transport.Propose(leader, "k=" + value, lsn, &reply) && reply.success;
    history.push_back(LinearizabilityOp{LinearizabilityOp::Kind::kWrite, value, start, NowMs()});
    return ok;
  };
  auto read = [&](int node, std::string *value) -> bool {
    const auto start = NowMs();
    QueryRequest request;
    request.term = 0;
    request.key = "k";
    QueryReply reply;
    if (!transport.Query(node, request, &reply) || !reply.success) {
      return false;
    }
    history.push_back(LinearizabilityOp{LinearizabilityOp::Kind::kRead, reply.value, start, NowMs()});
    *value = reply.value;
    return true;
  };

  for (int i = 1; i <= 8; i++) {
    ASSERT_TRUE(propose("v" + std::to_string(i), i)) << "propose " << i;
    std::string value;
    ASSERT_TRUE(read(leader, &value)) << "read after write " << i;
    EXPECT_EQ(value, "v" + std::to_string(i)) << "读到的必须是刚提交的值";
  }

  // follower 不能回答读：必须失败并带回 leader 提示。
  {
    QueryRequest request;
    request.term = 0;
    request.key = "k";
    QueryReply reply;
    ASSERT_TRUE(transport.Query(follower, request, &reply));
    EXPECT_FALSE(reply.success) << "follower 不能给出线性一致读";
    EXPECT_EQ(reply.leader_id, leader);
  }

  // 单向分区：leader → follower 100% 丢包，多数派（2/3）仍然可写。
  transport.SetNetworkFaults(follower, NetworkFaults{true, 0, 0});
  for (int i = 9; i <= 12; i++) {
    EXPECT_TRUE(propose("v" + std::to_string(i), i)) << "partitioned majority should still commit " << i;
  }
  EXPECT_GT(transport.DroppedCount(), 0U);

  // 恢复网络：follower 必须追平，读到最后一个值。
  transport.ClearNetworkFaults();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (std::chrono::steady_clock::now() < deadline && nodes[follower]->server->LogSize() < 12) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_GE(nodes[follower]->server->LogSize(), 12) << "healed follower should catch up（no-op 可能占一个下标）";
  {
    std::string value;
    ASSERT_TRUE(read(leader, &value));
    EXPECT_EQ(value, "v12");
  }

  // 50% 丢包：靠重试继续提交，历史仍然必须线性一致。
  transport.SetNetworkFaults(follower, NetworkFaults{false, 2, 0});
  for (int i = 13; i <= 16; i++) {
    EXPECT_TRUE(propose("v" + std::to_string(i), i)) << "50% loss should still commit " << i;
  }
  transport.ClearNetworkFaults();
  std::string final_value;
  ASSERT_TRUE(read(leader, &final_value));
  EXPECT_EQ(final_value, "v16");

  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;

  for (auto &node : nodes) {
    node->server->StopRaft();
    node->server->Stop();
  }
}
#endif  // !defined(_WIN32)

}  // namespace bustub::replication
