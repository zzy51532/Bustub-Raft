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
#include "replication/in_memory_raft_transport.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
// P4b：集群装配统一走 ReplicaBuilder（test/support/replica_test_env.h）。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)

// P4b 保留的局部 pragma（无法迁移的部分）：
//   - LeaseRejectsUnsafeConfig 在 StartRaft **之后**用运行期 setter 改 election_timeout /
//     heartbeat / lease_duration / max_clock_drift / lease_read，验证"leader 运行中换 lease
//     参数 → 准入校验重新判定"。Builder 的配置在 Build 时一次冻结（C15-8：运行期 setter
//     只告警、不拒绝），无法用 Build 表达"运行中换配置再重新校验"；该用例因此保留运行期
//     setter 并局部关闭告警。
//   - 其余启动装配（Cluster / 两个定向用例的初始配置）已迁到 ReplicaTestEnv。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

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
      auto state_machine = std::make_unique<KvStateMachine>();
      // P4b：ReplicaTestEnv 装配（Config 字段 + With* 取代 12 个旧 setter）。
      auto env = std::make_unique<ReplicaTestEnv>(i, ports_[i]);
      env->Config().peers = ports_;
      env->Config().election_timeout_ms = 250;
      env->Config().heartbeat_ms = 50;
      env->Config().lease_read = lease_read_;
      env->Config().lease_duration_ms = 60;
      env->Config().max_clock_drift_ms = 10;
      env->WithStateMachine(state_machine.get()).WithTransport(transport_.get());
      state_machines_.push_back(std::move(state_machine));
      if (!env->Build()) {
        return false;
      }
      auto *server = &env->Server();
      if (!server->Start()) {
        return false;
      }
      servers_.push_back(server);
      envs_.push_back(std::move(env));
    }
    for (auto *server : servers_) {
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
    servers_[index] = nullptr;
    envs_[index].reset();
  }

  void StopAll() {
    for (auto *server : servers_) {
      if (server != nullptr) {
        server->StopRaft();
        server->Stop();
      }
    }
    servers_.clear();
    // 先释放 env（App→Server 的析构会再 Shutdown 一次，幂等），再释放借用的依赖。
    envs_.clear();
    state_machines_.clear();
    transport_.reset();
    ports_.clear();
  }

  auto Size() const -> int { return static_cast<int>(servers_.size()); }
  auto Server(int index) -> ReplicaServer * { return servers_[index]; }
  auto Transport() -> TcpTransport * { return transport_.get(); }

 private:
  int nodes_{0};
  bool lease_read_{false};
  std::vector<int> ports_;
  std::unique_ptr<TcpTransport> transport_;
  // 借用依赖（state machine / transport）先声明 → env（含 App→Server）后声明、先析构，
  // 保证 server 线程停掉之后才释放它借用的对象（R-TH-07）。
  std::vector<std::unique_ptr<KvStateMachine>> state_machines_;
  std::vector<std::unique_ptr<ReplicaTestEnv>> envs_;
  std::vector<ReplicaServer *> servers_;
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

//===----------------------------------------------------------------------===//
// T14 定向测试（doc17 T14 C1/C2，R-INV-11 / R-INV-14）：
//   T-09 LeaseRejectsUnsafeConfig：lease_duration + max_clock_drift + heartbeat
//        不满足 < election_timeout 时，SetLeaseReadEnabled 必须拒绝开启（LeaseValid 恒 false）。
//   T-10 ReadIndexRequiresCurrentTermAck：伪造 peer 回包（旧 term / success=false）不得计入
//        ReadIndex 的多数派确认；5 节点只有 2 个真实 ack 时 Query.success 必须为 false。
// 两个用例都用 InMemoryRaftTransport（不占真实端口，断言确定）。
//===----------------------------------------------------------------------===//

namespace {

/** 让 0 号节点当选并提交 no-op 的内存 peer：所有回包 term 与请求一致、success=true。 */
class InMemoryQuorumPeers {
 public:
  InMemoryQuorumPeers() {
    transport_.vote_handler = [](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->granted = true;
      return true;
    };
    transport_.append_handler = [](int /*peer*/, const AppendEntriesRequest &request, AppendEntriesReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->success = true;
      reply->match_index = request.prev_log_index + static_cast<int>(request.entries.size());
      return true;
    };
  }

  auto Transport() -> InMemoryRaftTransport * { return &transport_; }

 private:
  InMemoryRaftTransport transport_;
};

}  // namespace

TEST(MultiNodeTest, LeaseRejectsUnsafeConfig) {
  const std::vector<int> ports{27001, 27002, 27003};
  InMemoryQuorumPeers peers;
  // P4b：初始装配走 ReplicaTestEnv；下面的运行期改配置保留 setter（见文件头局部 pragma 说明）。
  ReplicaTestEnv env{0, ports[0]};
  env.Config().peers = ports;
  env.Config().election_timeout_ms = 60;
  env.Config().heartbeat_ms = 5;
  env.WithTransport(peers.Transport());
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  server.StartRaft();
  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000));
  ASSERT_TRUE(WaitUntil([&server] { return server.CurrentTermCommitted(); }, 5000));

  // 非法配置（doc17 T-09 原例的边界）：lease(400) + drift(20) + heartbeat(5) = 425ms，
  // 不小于 election_timeout(300ms) → 必须拒绝开启，且多轮心跳后 LeaseValid 仍恒 false。
  server.SetElectionTimeoutMs(300);
  server.SetHeartbeatMs(5);
  server.SetLeaseDurationMs(400);
  server.SetMaxClockDriftMs(20);
  server.SetLeaseReadEnabled(true);
  for (int i = 0; i < 5; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_FALSE(server.LeaseValid()) << "R-INV-14：非法 lease 配置不能被当作有效（第 " << i << " 次检查）";
  }

  // 合法配置：425ms < 2000ms 选举超时 → 允许开启，并在下一轮心跳续约后生效。
  // 这一半证明"拒绝"是参数相关的准入校验，而不是 lease 开关坏了。
  server.SetElectionTimeoutMs(2000);
  server.SetLeaseReadEnabled(true);
  EXPECT_TRUE(WaitUntil([&server] { return server.LeaseValid(); }, 3000))
      << "合法 lease 配置开启后应生效（R-INV-14 准入校验不能误杀安全配置）";
  server.StopRaft();
}

/** 可切换行为的假 peer：peer 1..3 按 mode 伪造回包，peer 4 始终真实成功。 */
class ForgingPeers {
 public:
  enum Mode : int { kNormal = 0, kStaleTerm = 1, kSameTermFailure = 2 };

  ForgingPeers() {
    transport_.vote_handler = [](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->granted = true;
      return true;
    };
    transport_.append_handler = [this](int peer, const AppendEntriesRequest &request, AppendEntriesReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      const Mode mode = static_cast<Mode>(mode_.load());
      if (mode != kNormal && peer >= 1 && peer <= 3) {
        if (mode == kStaleTerm) {
          // 旧 term + success=true：旧实现只看 term <= 当前 term 就计 ack。
          reply->term = request.term - 1;
          reply->success = true;
        } else {
          // 同 term 但 success=false：follower 并未接受这批心跳。
          reply->term = request.term;
          reply->success = false;
        }
        return true;
      }
      reply->term = request.term;
      reply->success = true;
      reply->match_index = request.prev_log_index + static_cast<int>(request.entries.size());
      return true;
    };
  }

  auto Transport() -> InMemoryRaftTransport * { return &transport_; }
  void SetMode(Mode mode) { mode_.store(static_cast<int>(mode)); }

 private:
  InMemoryRaftTransport transport_;
  std::atomic<int> mode_{kNormal};
};

TEST(MultiNodeTest, ReadIndexRequiresCurrentTermAck) {
  const std::vector<int> ports{27011, 27012, 27013, 27014, 27015};
  ForgingPeers peers;
  KvStateMachine state_machine;  // 没有状态机时 ApplyCommitted 直接跳过，LastApplied 永远追不平
  // P4b：装配走 ReplicaTestEnv；后续无运行期 setter。
  ReplicaTestEnv env{0, ports[0]};
  env.Config().peers = ports;
  env.Config().election_timeout_ms = 100;
  env.Config().heartbeat_ms = 10;
  env.WithStateMachine(&state_machine).WithTransport(peers.Transport());
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  server.StartRaft();
  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000));
  ASSERT_TRUE(WaitUntil([&server] { return server.CurrentTermCommitted(); }, 5000));
  ASSERT_TRUE(WaitUntil([&server] { return server.LastApplied() >= server.CommitIndex(); }, 5000));

  QueryRequest query;
  query.term = server.Term();  // 客户端以当前 term 读
  query.key = "k";
  // 对照：全部回包正常时 ReadIndex 必须成功（证明用例本身能读出结果）。
  const auto healthy = server.Query(query);
  ASSERT_TRUE(healthy.success) << "正常回包下 ReadIndex 应成功";

  // 冻住后台循环：伪造回包只影响本次 ReadIndex，不会被下一轮心跳冲掉。
  server.StopRaft();

  // 场景 1：peer 1..3 回旧 term（term-1）但 success=true。严格 ReadIndex 只认 reply.term == term，
  // 旧回包不是"承认本任期领导权"；真实 ack 只有自己 + peer 4 = 2 < quorum(3) → 读必须失败。
  peers.SetMode(ForgingPeers::kStaleTerm);
  const auto stale = server.Query(query);
  EXPECT_FALSE(stale.success) << "R-INV-11：旧 term 的回包不能计入 ReadIndex 多数派确认";

  // 场景 2：peer 1..3 回同 term 但 success=false。follower 没有接受心跳，同样不算确认。
  peers.SetMode(ForgingPeers::kSameTermFailure);
  const auto failed = server.Query(query);
  EXPECT_FALSE(failed.success) << "R-INV-11：success=false 的回包不能计入 ReadIndex 多数派确认";

  // 恢复真实回包后应能再次读成功（失败不是因为 stop/leader 丢失）。
  peers.SetMode(ForgingPeers::kNormal);
  const auto recovered = server.Query(query);
  EXPECT_TRUE(recovered.success) << "真实回包恢复后 ReadIndex 应成功";
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
