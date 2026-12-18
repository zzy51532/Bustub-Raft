//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_raft_test.cpp
//
// M1 in-memory Raft membership tests: learner join via config log entry, learner
// read-only/no-vote, learner not counted in quorum, reserved prefix rejection,
// config three states, config log recovery from WAL.
//===----------------------------------------------------------------------===//

#include "membership_test_support.h"

namespace bustub::replication {

TEST(MembershipRaftTest, LearnerJoinReplicatesButDoesNotVoteOrCountForQuorum) {
  InMemoryCluster cluster;
  cluster.Add(0, true);
  cluster.Add(1, true);
  cluster.Add(2, true);
  cluster.Add(100, false);
  cluster.StartAll();
  RaftNode *leader = FindStableLeader(cluster, 8000);
  ASSERT_NE(leader, nullptr);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("a=1", 1).success;
      },
      8000));

  MembershipChangeRequest request;
  request.op = kMembershipOpAddLearner;
  request.node_id = 100;
  request.host = "127.0.0.1";
  request.port = 31000 + 100;
  MembershipChangeReply change;
  for (int attempt = 0; attempt < 4; attempt++) {
    RaftNode *current = cluster.Leader();
    if (current == nullptr) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    change = current->HandleMembershipChange(request);
    if (change.success) {
      leader = current;
      break;
    }
    if (!change.not_leader) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  ASSERT_TRUE(change.success) << change.error;
  EXPECT_EQ(change.revision, 2);
  EXPECT_GT(change.config_index, 0);

  RaftNode *learner = cluster.Node(100);
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto status = learner->HandleMembershipStatus();
        const auto applied = DecodeConfig(status.applied_config);
        return applied.revision == 2 && applied.IsLearner(100);
      },
      5000));
  const auto learner_status = learner->HandleMembershipStatus();
  EXPECT_EQ(learner_status.role, static_cast<int>(Role::FOLLOWER));
  EXPECT_EQ(DecodeConfig(learner_status.latest_config).revision, 2);
  EXPECT_EQ(DecodeConfig(learner_status.committed_config).revision, 2);
  EXPECT_FALSE(learner_status.has_pending_config);

  // learner 不投票：更高 term 的拉票被直接拒绝，且不改变自己的 term。
  leader = cluster.Leader();
  ASSERT_NE(leader, nullptr);
  const int leader_id = leader->NodeId();
  const int learner_term = learner->Term();
  RequestVoteRequest vote;
  vote.term = leader->Term() + 10;
  vote.candidate_id = leader_id;
  vote.last_log_index = learner_status.log_last_index;
  vote.last_log_term = learner->Term();
  EXPECT_FALSE(learner->Vote(vote).granted);
  EXPECT_EQ(learner->Term(), learner_term);
  // learner 不竞选：等待若干选举超时后仍是 follower。
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(learner->GetRole(), Role::FOLLOWER);

  // 屏蔽一个 voter：只剩 leader + 1 voter + learner；voter 多数派仍是 2 → 仍可提交。
  leader = cluster.Leader();
  ASSERT_NE(leader, nullptr);
  const int active_leader_id = leader->NodeId();
  int blocked_voter = -1;
  for (const int id : {0, 1, 2}) {
    if (id != active_leader_id) {
      blocked_voter = id;
      break;
    }
  }
  cluster.Block(blocked_voter, true);
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  const auto after = leader->Propose("b=2", 2);
  EXPECT_TRUE(after.success) << "leader=" << (leader->GetRole() == Role::LEADER);
  cluster.Block(blocked_voter, false);
}

TEST(MembershipRaftTest, ProposeRejectsReservedConfigPrefix) {
  RaftNode node;
  node.SetNodeId(0);
  node.SetElectionTimeoutMs(60);
  node.SetHeartbeatMs(15);
  InMemoryRaftTransport transport;
  node.SetTransportLocked(&transport);
  RaftNode::MembershipBootstrap bootstrap = BootstrapFor({0}, 31100);
  node.EnableMembership(bootstrap, nullptr);
  node.StartRaft();
  ASSERT_TRUE(WaitUntil([&] { return node.GetRole() == Role::LEADER; }, 3000));
  ASSERT_TRUE(node.Propose("ok=1", 1).success);
  MembershipConfig parent = DecodeConfig(node.HandleMembershipStatus().latest_config);
  MembershipConfig next = parent;
  next.revision = parent.revision + 1;
  next.index = node.LogSize() + 1;
  next.term = node.Term();
  next.parent_revision = parent.revision;
  next.parent_index = parent.index;
  next.members.push_back(MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 31200}});
  const int before = node.LogSize();
  const auto reply = node.Propose(EncodeMembershipEntry(next), 2);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.index, -1);
  EXPECT_EQ(node.LogSize(), before);
  EXPECT_TRUE(node.Propose("ok=2", 3).success);
  node.StopRaft();
}

TEST(MembershipRaftTest, ConfigLogRecoveredFromWalAfterRestart) {
  const auto wal_path = TempPath("membership_config.wal");
  std::filesystem::remove(wal_path);
  const auto bootstrap = BootstrapFor({0}, 31300);
  {
    WalFile wal(wal_path);
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    WalWriter writer(&wal);
    ASSERT_TRUE(writer.Start(&error)) << error;
    RaftNode node;
    node.SetNodeId(0);
    node.SetElectionTimeoutMs(60);
    node.SetHeartbeatMs(15);
    InMemoryRaftTransport transport;
    node.SetTransportLocked(&transport);
    node.Deps().wal_storage = &wal;
    node.Deps().wal_writer = &writer;
    node.EnableMembership(bootstrap, nullptr);
    node.StartRaft();
    ASSERT_TRUE(WaitUntil([&] { return node.GetRole() == Role::LEADER; }, 3000));
    ASSERT_TRUE(node.Propose("recover=yes", 1).success);
    MembershipChangeRequest request;
    request.op = kMembershipOpAddLearner;
    request.node_id = 100;
    request.host = "127.0.0.1";
    request.port = 41300;
    const auto change = node.HandleMembershipChange(request);
    ASSERT_TRUE(change.success) << change.error;
    ASSERT_TRUE(
        WaitUntil([&] { return DecodeConfig(node.HandleMembershipStatus().committed_config).revision == 2; }, 3000));
    node.StopRaft();
    writer.Stop();
  }
  WalFile reopened(wal_path);
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  RaftNode restored;
  restored.SetNodeId(0);
  restored.Deps().wal_storage = &reopened;
  restored.EnableMembership(bootstrap, nullptr);
  ASSERT_TRUE(restored.RecoverFromWal(&error)) << error;
  const auto status = restored.HandleMembershipStatus();
  const auto latest = DecodeConfig(status.latest_config);
  EXPECT_EQ(latest.revision, 2);
  EXPECT_TRUE(latest.IsLearner(100));
  EXPECT_EQ(latest.parent_revision, 1);
  EXPECT_EQ(latest.parent_index, 0);
  EXPECT_EQ(status.role, static_cast<int>(Role::FOLLOWER));
  // 重启恢复后未提交尾部不计入 committed（commit=base=0），latest 来自 WAL 扫描。
  EXPECT_EQ(DecodeConfig(status.committed_config).revision, 1);
}

}  // namespace bustub::replication
