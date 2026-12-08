//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// dst_test.cpp
//
// 确定性模拟测试：同一个种子 → 同一个事件序列；每个事件后检查 Raft 不变量。
//
//   1) 单节点能选主、提交、进状态机；
//   2) 3 节点无故障收敛（日志逐条一致）；
//   3) 少数派被分区：不能提交，恢复后追平；
//   4) 崩溃恢复：已提交的条目不丢；
//   5) torn write（最后一条只写一半）：恢复后靠重新复制补齐；
//   6) 种子化混沌：丢包 + 分区 + 崩溃随机组合，不变量全程成立；
//   7) 可复现：同一种子跑两次，事件数与状态摘要完全一致。
//
// 边界（写在设计文档里）：模拟器实现的是协议状态机，不含快照/PreVote/CheckQuorum；
// 真实 socket/线程路径由 P4/P5 的进程级测试覆盖。
//
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "dst_sim.h"
#include "gtest/gtest.h"

namespace bustub::replication::dst {

namespace {

auto MakeConfig(int nodes) -> SimConfig {
  SimConfig config;
  config.nodes = nodes;
  config.tick_ms = 5;
  config.heartbeat_ms = 20;
  config.election_min_ms = 100;
  config.election_max_ms = 160;
  config.rpc_delay_ms = 4;
  return config;
}

/** 推进虚拟时间，并在每一步之后检查不变量。 */
auto Advance(Simulator *sim, int64_t virtual_ms) -> bool {
  sim->RunUntilQuiet(virtual_ms);
  std::string error;
  return sim->CheckInvariants(&error);
}

}  // namespace

TEST(DstTest, SingleNodeElectsAndCommits) {
  Simulator sim{MakeConfig(1), 11};
  ASSERT_TRUE(Advance(&sim, 800)) << sim.LastError();
  ASSERT_EQ(sim.FindLeader(), 0);

  const auto [leader, index] = sim.Propose("k=v1");
  ASSERT_EQ(leader, 0);
  ASSERT_TRUE(Advance(&sim, 300));
  EXPECT_GE(sim.Nodes()[0].commit, index);
  EXPECT_EQ(sim.Nodes()[0].state_machine->Get("k"), "v1");
}

TEST(DstTest, ThreeNodesConvergeWithoutFaults) {
  Simulator sim{MakeConfig(3), 21};
  ASSERT_TRUE(Advance(&sim, 1500)) << sim.LastError();
  ASSERT_GE(sim.FindLeader(), 0) << "no leader elected";

  int last_index = 0;
  for (int i = 1; i <= 20; i++) {
    const auto [leader, index] = sim.Propose("k=v" + std::to_string(i));
    ASSERT_GE(leader, 0);
    last_index = index;
    ASSERT_TRUE(Advance(&sim, 80)) << sim.LastError();
  }
  ASSERT_TRUE(Advance(&sim, 1000)) << sim.LastError();

  std::string error;
  EXPECT_TRUE(sim.VerifyConvergence(&error)) << error;
  for (const auto &node : sim.Nodes()) {
    EXPECT_GE(node.commit, last_index) << "node " << node.id << " did not commit everything";
    EXPECT_EQ(node.state_machine->Get("k"), "v20");
  }
}

TEST(DstTest, PartitionedMinorityCannotCommit) {
  Simulator sim{MakeConfig(3), 31};
  ASSERT_TRUE(Advance(&sim, 1500)) << sim.LastError();
  const int leader = sim.FindLeader();
  ASSERT_GE(leader, 0);

  int isolated = -1;
  for (int id = 0; id < 3; id++) {
    if (id != leader) {
      isolated = id;
      break;
    }
  }
  const int other = 3 - leader - isolated;

  // 双向切断：孤立节点既收不到心跳，也拉不到票。
  sim.Partition(leader, isolated);
  sim.Partition(other, isolated);
  sim.Partition(isolated, leader);
  sim.Partition(isolated, other);

  for (int i = 1; i <= 5; i++) {
    const auto [proposer, index] = sim.Propose("k=p" + std::to_string(i));
    ASSERT_GE(proposer, 0);
    ASSERT_TRUE(Advance(&sim, 100)) << sim.LastError();
    EXPECT_GE(sim.Nodes()[leader].commit, index) << "majority side must commit";
    EXPECT_LT(sim.Nodes()[isolated].commit, index) << "isolated node must not commit";
  }

  sim.HealAll();
  ASSERT_TRUE(Advance(&sim, 2000)) << sim.LastError();
  std::string error;
  EXPECT_TRUE(sim.VerifyConvergence(&error)) << error;
  EXPECT_EQ(sim.Nodes()[isolated].commit, sim.Nodes()[leader].commit);
}

TEST(DstTest, CrashedNodeRecoversCommittedEntries) {
  Simulator sim{MakeConfig(3), 41};
  ASSERT_TRUE(Advance(&sim, 1500)) << sim.LastError();
  const int leader = sim.FindLeader();
  ASSERT_GE(leader, 0);

  int victim = -1;
  for (int id = 0; id < 3; id++) {
    if (id != leader) {
      victim = id;
      break;
    }
  }

  for (int i = 1; i <= 10; i++) {
    sim.Propose("k=a" + std::to_string(i));
    ASSERT_TRUE(Advance(&sim, 60)) << sim.LastError();
  }
  const int committed_before = sim.Nodes()[leader].commit;
  ASSERT_GE(committed_before, 10);

  sim.Crash(victim);
  for (int i = 11; i <= 15; i++) {
    sim.Propose("k=a" + std::to_string(i));
    ASSERT_TRUE(Advance(&sim, 60)) << sim.LastError();
  }
  EXPECT_GE(sim.Nodes()[leader].commit, 15) << "majority must keep committing without the victim";

  sim.Restart(victim);
  ASSERT_TRUE(Advance(&sim, 2500)) << sim.LastError();
  std::string error;
  EXPECT_TRUE(sim.VerifyConvergence(&error)) << error;
  EXPECT_EQ(sim.Nodes()[victim].commit, sim.Nodes()[leader].commit);
  EXPECT_EQ(sim.Nodes()[victim].state_machine->Get("k"), "a15");
}

TEST(DstTest, TornLastWriteIsRepairedByReplication) {
  Simulator sim{MakeConfig(3), 51};
  ASSERT_TRUE(Advance(&sim, 1500)) << sim.LastError();
  const int leader = sim.FindLeader();
  ASSERT_GE(leader, 0);
  int victim = -1;
  for (int id = 0; id < 3; id++) {
    if (id != leader) {
      victim = id;
      break;
    }
  }

  for (int i = 1; i <= 8; i++) {
    sim.Propose("k=t" + std::to_string(i));
    ASSERT_TRUE(Advance(&sim, 60)) << sim.LastError();
  }
  // 崩溃时最后一条只写了一半：恢复后它必须被重新复制，而不是永久缺失。
  sim.Crash(victim, /*torn_last_write=*/true);
  sim.Restart(victim);
  ASSERT_TRUE(Advance(&sim, 2500)) << sim.LastError();

  std::string error;
  EXPECT_TRUE(sim.VerifyConvergence(&error)) << error;
  EXPECT_EQ(sim.Nodes()[victim].state_machine->Get("k"), "t8");
}

TEST(DstTest, SeededChaosKeepsInvariants) {
  for (std::uint64_t seed = 1; seed <= 40; seed++) {
    auto config = MakeConfig(3);
    config.drop_probability = 0.15;
    Simulator sim{config, seed};
    std::mt19937_64 actions{seed * 7919 + 13};

    auto check = [&](int step) -> bool {
      std::string error;
      if (!sim.CheckInvariants(&error)) {
        ADD_FAILURE() << "seed=" << seed << " step=" << step << " invariant: " << error;
        return false;
      }
      return true;
    };

    ASSERT_TRUE(Advance(&sim, 1200)) << "seed=" << seed << " " << sim.LastError();
    int crashed = -1;
    for (int step = 0; step < 30; step++) {
      const auto action = actions() % 6;
      if (action == 0) {
        // 崩溃一个随机节点（一半概率模拟 torn write）
        const int victim = static_cast<int>(actions() % 3);
        sim.Crash(victim, (actions() % 2) == 0);
        crashed = victim;
      } else if (action == 1 && crashed >= 0) {
        sim.Restart(crashed);
      } else if (action == 2) {
        const int a = static_cast<int>(actions() % 3);
        const int b = static_cast<int>(actions() % 3);
        if (a != b) {
          sim.Partition(a, b);
        }
      } else if (action == 3) {
        sim.HealAll();
      } else if (action == 4) {
        sim.Propose("k=s" + std::to_string(seed) + "_" + std::to_string(step));
      }
      sim.RunUntilQuiet(120);
      if (!check(step)) {
        return;
      }
    }
    sim.HealAll();
    sim.Restart(0);
    sim.Restart(1);
    sim.Restart(2);
    ASSERT_TRUE(Advance(&sim, 3000)) << "seed=" << seed << " " << sim.LastError();
    std::string error;
    EXPECT_TRUE(sim.VerifyConvergence(&error)) << "seed=" << seed << " " << error;
  }
}

TEST(DstTest, MutationCommitAnythingIsCaught) {
  // 把"只能提交当前任期"这条规则关掉：典型的 Raft 提交 bug。
  // DST 如果抓不到它，说明不变量/故障组合太弱，这个测试就没有意义。
  bool caught = false;
  for (std::uint64_t seed = 1; seed <= 80 && !caught; seed++) {
    auto config = MakeConfig(3);
    config.drop_probability = 0.2;
    Simulator sim{config, seed};
    sim.SetCommitAnything(true);
    std::mt19937_64 actions{seed * 104729 + 3};
    sim.RunUntilQuiet(1200);
    for (int step = 0; step < 25 && !caught; step++) {
      const auto action = actions() % 4;
      if (action == 0) {
        sim.Crash(static_cast<int>(actions() % 3), (actions() % 2) == 0);
      } else if (action == 1) {
        for (int id = 0; id < 3; id++) {
          sim.Restart(id);
        }
      } else if (action == 2) {
        sim.Propose("k=m" + std::to_string(seed) + "_" + std::to_string(step));
      }
      sim.RunUntilQuiet(120);
      std::string error;
      if (!sim.CheckInvariants(&error)) {
        caught = true;
      }
    }
    if (!caught) {
      sim.HealAll();
      for (int id = 0; id < 3; id++) {
        sim.Restart(id);
      }
      sim.RunUntilQuiet(3000);
      std::string error;
      if (!sim.CheckInvariants(&error) || !sim.VerifyConvergence(&error)) {
        caught = true;
      }
    }
  }
  EXPECT_TRUE(caught) << "DST 没抓到一个故意写错的提交规则：不变量太弱";
}

TEST(DstTest, SameSeedProducesIdenticalRun) {
  auto run_once = [](std::uint64_t seed) -> std::pair<std::uint64_t, std::string> {
    auto config = MakeConfig(3);
    config.drop_probability = 0.1;
    Simulator sim{config, seed};
    std::mt19937_64 actions{seed * 31 + 7};
    sim.RunUntilQuiet(1200);
    for (int step = 0; step < 10; step++) {
      if (actions() % 3 == 0) {
        sim.Crash(static_cast<int>(actions() % 3), (actions() % 2) == 0);
      } else if (actions() % 3 == 1) {
        sim.Propose("k=d" + std::to_string(step));
      } else {
        sim.HealAll();
      }
      sim.RunUntilQuiet(100);
    }
    sim.HealAll();
    for (int id = 0; id < 3; id++) {
      sim.Restart(id);
    }
    sim.RunUntilQuiet(2000);
    return {sim.EventCount(), sim.StateDigest()};
  };

  const auto first = run_once(77);
  const auto second = run_once(77);
  EXPECT_EQ(first.first, second.first) << "同一种子必须产生同样多的事件";
  EXPECT_EQ(first.second, second.second) << "同一种子必须产生同样的状态";
}

}  // namespace bustub::replication::dst
