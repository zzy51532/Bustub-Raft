//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// symmetric_raft_test.cpp
//
// 对称 Raft：每个节点都是完整的 Raft 节点（自己选举、自己复制、自己提交），
// 没有"只当 leader"的特殊进程。三个节点之间是真的 TCP。
//
//   1) 三节点选出唯一 leader；
//   2) 通过 leader 的 Propose 提交，所有节点日志一致；
//   3) 杀掉 leader，剩下两个节点重新选主并继续提交；
//   4) 旧 leader 用 WAL 重启后追平。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/hard_state.h"
#include "replication/replicated_wal.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"

namespace bustub::replication {

namespace {

auto TempPath(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_symmetric_test";
  std::filesystem::create_directories(dir);
  const auto path = dir / name;
  std::filesystem::remove(path);
  return path.string();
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

struct Node {
  std::unique_ptr<WalFile> wal;
  std::unique_ptr<HardState> hard_state;
  std::unique_ptr<ReplicaServer> server;
  std::unique_ptr<TcpTransport> transport;
};

}  // namespace

TEST(SymmetricRaftTest, ThreeNodesElectReplicateAndFailover) {
#if defined(_WIN32)
  GTEST_SKIP() << "对称 Raft 目前只在 Linux 上验证（Windows 走 ReplicatedWal 那条路径）";
#endif
  constexpr int kNodes = 3;
  std::vector<int> ports;
  for (int i = 0; i < kNodes; i++) {
    const int port = PickFreePort(18801 + i * 20);
    ASSERT_GT(port, 0);
    ports.push_back(port);
  }

  std::vector<std::unique_ptr<Node>> nodes;
  for (int i = 0; i < kNodes; i++) {
    auto node = std::make_unique<Node>();
    node->wal = std::make_unique<WalFile>(TempPath("node-" + std::to_string(i) + ".wal"));
    std::string error;
    ASSERT_TRUE(node->wal->Open(&error)) << error;
    node->hard_state = std::make_unique<HardState>(TempPath("node-" + std::to_string(i) + ".hs"));
    ASSERT_TRUE(node->hard_state->Load(&error)) << error;
    node->transport = std::make_unique<TcpTransport>(ports);

    node->server = std::make_unique<ReplicaServer>(i, ports[i]);
    node->server->SetWalFile(node->wal.get());
    node->server->SetHardState(node->hard_state.get());
    ASSERT_TRUE(node->server->RecoverFromWal(&error)) << error;
    ASSERT_TRUE(node->server->LoadHardState(&error)) << error;
    node->server->SetClusterPorts(ports);
    node->server->SetTransport(node->transport.get());
    ASSERT_TRUE(node->server->Start());
    node->server->StartRaft();
    nodes.push_back(std::move(node));
  }

  // 1) 选出唯一 leader。
  int leader = -1;
  ASSERT_TRUE(WaitUntil(
      [&] {
        int count = 0;
        for (int i = 0; i < kNodes; i++) {
          if (nodes[i]->server->GetRole() == Role::LEADER) {
            leader = i;
            count++;
          }
        }
        return count == 1;
      },
      8000))
      << "三节点没有选出唯一 leader";

  // 2) 通过 leader 提交 10 条，三个节点都要有。
  // 选举刚结束时可能还在 CheckQuorum 宽限期/心跳未稳定；客户端按 Raft 惯例重试，
  // 这里用带重试的 propose，避免 sanitizer/CI 负载下偶发 leader 切换造成假失败。
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  auto propose_with_retry = [&](int lsn, ProposeReply *reply) -> bool {
    for (int attempt = 0; attempt < 20; attempt++) {
      int current_leader = -1;
      for (int i = 0; i < kNodes; i++) {
        if (nodes[i]->server->GetRole() == Role::LEADER) {
          current_leader = i;
          break;
        }
      }
      if (current_leader >= 0) {
        leader = current_leader;
        if (nodes[current_leader]->transport->Propose(current_leader, "v" + std::to_string(lsn), lsn, reply) &&
            reply->success) {
          return true;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
  };
  for (int i = 1; i <= 10; i++) {
    ProposeReply reply;
    ASSERT_TRUE(propose_with_retry(i, &reply)) << "propose " << i << " failed (term=" << reply.term << ")";
    EXPECT_GE(reply.index, i) << "提交下标应至少覆盖第 i 条";
  }
  ASSERT_TRUE(WaitUntil(
      [&] {
        for (int i = 0; i < kNodes; i++) {
          if (nodes[i]->server->LogSize() < 10) {
            return false;
          }
        }
        return true;
      },
      5000))
      << "10 条没有复制到全部节点";

  // 3) 杀掉 leader，剩下两个重新选主并继续提交。
  const int old_leader = leader;
  nodes[old_leader]->server->StopRaft();
  nodes[old_leader]->server->Stop();

  int new_leader = -1;
  ASSERT_TRUE(WaitUntil(
      [&] {
        int count = 0;
        for (int i = 0; i < kNodes; i++) {
          if (i == old_leader) {
            continue;
          }
          if (nodes[i]->server->GetRole() == Role::LEADER) {
            new_leader = i;
            count++;
          }
        }
        return count == 1;
      },
      8000))
      << "leader 挂掉后没有选出新 leader";
  ASSERT_NE(new_leader, old_leader);

  for (int i = 11; i <= 15; i++) {
    ProposeReply reply;
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(nodes[new_leader]->transport->Propose(new_leader, "v" + std::to_string(i), i, &reply));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    ASSERT_TRUE(reply.success) << "propose " << i << " after failover: term=" << reply.term
                               << " leader_id=" << reply.leader_id << " index=" << reply.index
                               << " elapsed_ms=" << elapsed;
    EXPECT_GE(reply.index, i) << "提交下标应至少覆盖第 i 条（no-op 会占下标）";
  }

  // 4) 旧 leader 用自己的 WAL 重启，追上 15 条。
  Node &restarting = *nodes[old_leader];
  restarting.server.reset();
  std::string error;
  restarting.server = std::make_unique<ReplicaServer>(old_leader, ports[old_leader]);
  restarting.server->SetWalFile(restarting.wal.get());
  restarting.server->SetHardState(restarting.hard_state.get());
  ASSERT_TRUE(restarting.server->RecoverFromWal(&error)) << error;
  ASSERT_TRUE(restarting.server->LoadHardState(&error)) << error;
  restarting.server->SetClusterPorts(ports);
  restarting.server->SetTransport(restarting.transport.get());
  ASSERT_TRUE(restarting.server->Start());
  restarting.server->StartRaft();

  EXPECT_TRUE(WaitUntil([&] { return restarting.server->LogSize() >= 15; }, 8000))
      << "重启的旧 leader 没有追平，实际 " << restarting.server->LogSize();

  for (auto &node : nodes) {
    node->server->StopRaft();
  }
}

}  // namespace bustub::replication
