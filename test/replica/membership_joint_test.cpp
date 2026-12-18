//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_joint_test.cpp
//
// M2 joint consensus tests: promote (batch 3->5, 1->3), joint commit/election/
// CheckQuorum old+new majorities, ReadIndex/lease gates, promote error and
// pending gates, and log truncation/config filtering behavior.
//===----------------------------------------------------------------------===//

#include "membership_test_support.h"

namespace bustub::replication {

TEST(MembershipRaftTest, PromoteBatchThreeToFiveAutoCompletesAndIsIdempotent) {
  InMemoryCluster cluster;
  const auto members = FiveMemberBootstrap(31000);
  for (const int id : {0, 1, 2, 100, 101}) {
    cluster.AddWithMembers(id, members);
  }
  cluster.StartAll();
  ASSERT_NE(FindStableLeader(cluster, 8000), nullptr);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("a=1", 1).success;
      },
      8000));
  // Both learners must have replicated the leader's current log end (bootstrap
  // already contains them as learners, so no Join/AddLearner is needed here).
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        if (current == nullptr) {
          return false;
        }
        const auto status = current->HandleMembershipStatus();
        int caught_up = 0;
        for (const auto &peer : status.peers) {
          if ((peer.id == 100 || peer.id == 101) && peer.lag_entries == 0) {
            caught_up++;
          }
        }
        return caught_up == 2;
      },
      8000));

  MembershipChangeRequest request;
  request.op = kMembershipOpPromote;
  request.node_ids = {100, 101};
  MembershipChangeReply change;
  RaftNode *leader = nullptr;
  for (int attempt = 0; attempt < 6; attempt++) {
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
  EXPECT_EQ(change.revision, 2);  // the joint config is the change entry
  EXPECT_GT(change.config_index, 0);

  // The leader must automatically append/commit C_new (rev3) and all nodes must
  // converge on a stable simple config with voters {0,1,2,100,101}.
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        if (current == nullptr || !StatusIsStableSimple(current->HandleMembershipStatus(), 3, {0, 1, 2, 100, 101})) {
          return false;
        }
        for (const int id : {100, 101}) {
          if (!StatusIsStableSimple(cluster.Node(id)->HandleMembershipStatus(), 3, {0, 1, 2, 100, 101})) {
            return false;
          }
        }
        return true;
      },
      8000));
  {
    const auto status = leader->HandleMembershipStatus();
    const auto latest = DecodeConfigBlob(status.latest_config);
    const auto committed = DecodeConfigBlob(status.committed_config);
    const auto applied = DecodeConfigBlob(status.applied_config);
    EXPECT_FALSE(latest.joint);
    EXPECT_EQ(latest.VoterIds(), (std::vector<int>{0, 1, 2, 100, 101}));
    EXPECT_TRUE(latest.LearnerIds().empty());
    EXPECT_EQ(committed.VoterIds(), (std::vector<int>{0, 1, 2, 100, 101}));
    EXPECT_EQ(applied.VoterIds(), (std::vector<int>{0, 1, 2, 100, 101}));
    EXPECT_FALSE(status.has_pending_config);
    // Promoted learners show up as voters in the leader's progress view.
    for (const auto &peer : status.peers) {
      if (peer.id == 100 || peer.id == 101) {
        EXPECT_EQ(peer.role, static_cast<int>(MemberRole::kVoter));
      }
    }
  }
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("b=2", 2).success;
      },
      8000));
  // Repeating the promote after completion is an idempotent success and does not
  // append another configuration revision.
  const auto before = cluster.Leader()->HandleMembershipStatus();
  const auto repeated = cluster.Leader()->HandleMembershipChange(request);
  EXPECT_TRUE(repeated.success) << repeated.error;
  EXPECT_TRUE(repeated.already_member);
  EXPECT_EQ(repeated.revision, 3);
  const auto after = cluster.Leader()->HandleMembershipStatus();
  EXPECT_EQ(DecodeConfigBlob(after.latest_config).revision, DecodeConfigBlob(before.latest_config).revision);
  EXPECT_EQ(after.log_last_index, before.log_last_index);
}

TEST(MembershipRaftTest, PromoteOneToThreeThenLeaderFailover) {
  InMemoryCluster cluster;
  cluster.AddWithMembers(0, BootstrapFor({0}, 31400).members);
  cluster.AddWithMembers(1, {});
  cluster.AddWithMembers(2, {});
  cluster.StartAll();
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("x=1", 1).success;
      },
      8000));
  // Add nodes 1 and 2 as learners one by one (empty-disk nodes adopt the config
  // chain from the leader's replicated log).
  for (const int id : {1, 2}) {
    MembershipChangeRequest add;
    add.op = kMembershipOpAddLearner;
    add.node_id = id;
    add.host = "127.0.0.1";
    add.port = 31400 + id;
    auto reply = cluster.Leader()->HandleMembershipChange(add);
    ASSERT_TRUE(reply.success) << reply.error;
  }
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        if (current == nullptr) {
          return false;
        }
        const auto status = current->HandleMembershipStatus();
        const auto latest = DecodeConfigBlob(status.latest_config);
        if (latest.revision != 3 || latest.joint) {
          return false;
        }
        int caught = 0;
        for (const auto &peer : status.peers) {
          if ((peer.id == 1 || peer.id == 2) && peer.lag_entries == 0) {
            caught++;
          }
        }
        return caught == 2;
      },
      8000));
  MembershipChangeRequest promote;
  promote.op = kMembershipOpPromote;
  promote.node_ids = {1, 2};
  const auto change = cluster.Leader()->HandleMembershipChange(promote);
  ASSERT_TRUE(change.success) << change.error;
  EXPECT_EQ(change.revision, 4);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        if (current == nullptr || !StatusIsStableSimple(current->HandleMembershipStatus(), 5, {0, 1, 2})) {
          return false;
        }
        for (const int id : {1, 2}) {
          if (!StatusIsStableSimple(cluster.Node(id)->HandleMembershipStatus(), 5, {0, 1, 2})) {
            return false;
          }
        }
        return true;
      },
      8000));

  // Isolate the old single-node leader: the two promoted voters must elect a new
  // leader and keep serving writes.
  cluster.Block(0, true);
  ASSERT_TRUE(WaitUntil(
      [&] {
        for (const int id : {1, 2}) {
          RaftNode *node = cluster.Node(id);
          if (node->GetRole() == Role::LEADER && node->Propose("after=leader", 3).success) {
            return true;
          }
        }
        return false;
      },
      8000));
  EXPECT_TRUE(StatusIsStableSimple(cluster.Node(1)->GetRole() == Role::LEADER
                                       ? cluster.Node(1)->HandleMembershipStatus()
                                       : cluster.Node(2)->HandleMembershipStatus(),
                                   5, {0, 1, 2}));
}

TEST(MembershipRaftTest, JointCommitNeedsBothMajoritiesOldOnlyThenBoth) {
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 300, 20);
  const auto stable = StableSimpleConfig(31000);
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 1, 1, &joint, &error)) << error;
  ASSERT_TRUE(fake.FeedConfigEntry(1, 1, joint, 0));
  fake.SetPreVotePeers({1, 100});
  fake.SetVotePeers({1, 100});
  fake.SetAckPeers({1});  // old majority only: self 0 + peer 1 = 2/3, new 2/5
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  for (int i = 0; i < 4; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(70));
    EXPECT_EQ(fake.Node()->CommitIndex(), 0) << "joint must not commit with only an old-voter majority";
    const auto latest = DecodeStatusConfig(fake.Status().latest_config);
    EXPECT_TRUE(latest.joint);
    EXPECT_EQ(latest.revision, 2);
  }
  // Both majorities: old {0,1}=2/3 AND new {0,1,100}=3/5 -> joint commits, then
  // the leader auto-appends C_new and commits it under the new voter set.
  fake.SetAckPeers({1, 100});
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimple(fake.Status(), 3, {0, 1, 2, 100, 101}); }, 3000));
  EXPECT_TRUE(fake.Node()->Propose("after=joint", 1).success);
  fake.Stop();
}

TEST(MembershipRaftTest, JointCommitNeedsBothMajoritiesNewOnly) {
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 300, 20);
  const auto stable = StableSimpleConfig(31000);
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 1, 1, &joint, &error)) << error;
  ASSERT_TRUE(fake.FeedConfigEntry(1, 1, joint, 0));
  fake.SetPreVotePeers({1, 100});
  fake.SetVotePeers({1, 100});
  fake.SetAckPeers({100, 101});  // new majority only: old self 0 = 1/3
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  for (int i = 0; i < 4; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(70));
    EXPECT_EQ(fake.Node()->CommitIndex(), 0) << "joint must not commit with only a new-voter majority";
    const auto latest = DecodeStatusConfig(fake.Status().latest_config);
    EXPECT_TRUE(latest.joint);
  }
  fake.SetAckPeers({1, 100});
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimple(fake.Status(), 3, {0, 1, 2, 100, 101}); }, 3000));
  fake.Stop();
}

TEST(MembershipRaftTest, JointElectionPreVoteAndVoteNeedBothMajorities) {
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 80, 20);
  const auto stable = StableSimpleConfig(31000);
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 1, 1, &joint, &error)) << error;
  ASSERT_TRUE(fake.FeedConfigEntry(1, 1, joint, 0));
  // No grants: PreVote fails without raising the term (term stays 1 from the AE).
  fake.SetPreVotePeers({});
  fake.SetVotePeers({});
  fake.Start();
  std::this_thread::sleep_for(std::chrono::milliseconds(320));
  EXPECT_NE(fake.Node()->GetRole(), Role::LEADER);
  EXPECT_EQ(fake.Node()->Term(), 1);
  // Old-voter majority only (self 0 + peer 1 = 2/3; new 2/5): PreVote fails, no term bump.
  fake.SetPreVotePeers({1});
  std::this_thread::sleep_for(std::chrono::milliseconds(320));
  EXPECT_NE(fake.Node()->GetRole(), Role::LEADER);
  EXPECT_EQ(fake.Node()->Term(), 1);
  // New-voter majority only (self 0 + 100 + 101 = 3/5; old 1/3): PreVote fails, no term bump.
  fake.SetPreVotePeers({100, 101});
  std::this_thread::sleep_for(std::chrono::milliseconds(320));
  EXPECT_NE(fake.Node()->GetRole(), Role::LEADER);
  EXPECT_EQ(fake.Node()->Term(), 1);
  // Both majorities pass PreVote; formal votes only from the old majority + self
  // (self 0 + peer 1 = 2/3 old, 2/5 new) must NOT win.
  fake.SetPreVotePeers({1, 100});
  fake.SetVotePeers({1});
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->Term() >= 2; }, 2000));
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  EXPECT_NE(fake.Node()->GetRole(), Role::LEADER);
  EXPECT_GE(fake.Node()->Term(), 2);
  // Formal votes from both majorities (self 0 + 1 + 100) win the election.
  fake.SetVotePeers({1, 100});
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  EXPECT_GE(fake.Node()->Term(), 2);
  fake.Stop();
}

TEST(MembershipRaftTest, JointLearnerNeverVotesOrCampaigns) {
  auto config = StableSimpleConfig(31000);
  // Node 101 is a learner in the bootstrap; feed a joint that promotes only 100,
  // so 101 remains a learner in both cores.
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(config, {100}, 1, 1, &joint, &error)) << error;
  FakeRaftNode learner(config, 101, 80, 20);
  ASSERT_TRUE(learner.FeedConfigEntry(1, 1, joint, 0));
  learner.SetPreVotePeers({0, 1, 2, 100});
  learner.SetVotePeers({0, 1, 2, 100});
  learner.Start();
  std::this_thread::sleep_for(std::chrono::milliseconds(320));
  EXPECT_EQ(learner.Node()->GetRole(), Role::FOLLOWER);
  EXPECT_EQ(learner.Node()->Term(), 1);  // never campaigned, never bumped term
  // Learner 101 also refuses to vote for an eligible candidate and does not bump term.
  RequestVoteRequest vote;
  vote.term = 5;
  vote.candidate_id = 0;
  vote.last_log_index = 10;
  vote.last_log_term = 5;
  EXPECT_FALSE(learner.Node()->Vote(vote).granted);
  EXPECT_EQ(learner.Node()->Term(), 1);
  vote.pre_vote = true;
  EXPECT_FALSE(learner.Node()->Vote(vote).granted);
  EXPECT_EQ(learner.Node()->Term(), 1);
  learner.Stop();
}

TEST(MembershipRaftTest, CheckQuorumJointRequiresBothSides) {
  const auto run_case = [](const std::set<int> &ack_peers, bool expect_stay_leader) {
    FakeRaftNode fake(StableSimpleConfig(31000), 0, 80, 20);
    const auto stable = StableSimpleConfig(31000);
    MembershipConfig joint;
    std::string error;
    EXPECT_TRUE(MakeJointConfig(stable, {100, 101}, 1, 1, &joint, &error)) << error;
    EXPECT_TRUE(fake.FeedConfigEntry(1, 1, joint, 0));
    fake.SetPreVotePeers({1, 100});
    fake.SetVotePeers({1, 100});
    fake.SetAckPeers(ack_peers);
    fake.Start();
    EXPECT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
    const int term = fake.Node()->Term();
    // Grace is 3*election_timeout = 240ms; wait well past grace + ack window.
    const bool stepped_down = WaitUntil([&] { return fake.Node()->GetRole() != Role::LEADER; }, 800);
    if (expect_stay_leader) {
      EXPECT_FALSE(stepped_down);
      EXPECT_EQ(fake.Node()->GetRole(), Role::LEADER);
    } else {
      EXPECT_TRUE(stepped_down);
      EXPECT_NE(fake.Node()->GetRole(), Role::LEADER);
    }
    EXPECT_EQ(fake.Node()->Term(), term);  // CheckQuorum step-down never bumps term
    fake.Stop();
  };
  // old majority only (self 0 + 1 = 2/3; new 2/5) -> steps down
  run_case({1}, false);
  // new majority only (self 0 + 100 + 101 = 3/5; old 1/3) -> steps down
  run_case({100, 101}, false);
  // both sides (self 0 + 1 + 100) -> stays leader
  run_case({1, 100}, true);
}

TEST(MembershipRaftTest, PromoteRejectsUnknownUncaughtUpAndEmpty) {
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 200, 20);
  fake.SetPreVotePeers({1});
  fake.SetVotePeers({1});
  fake.SetAckPeers({1});  // voters ack; learners 100/101 never ack -> not caught up
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  const bool committed_ok = WaitUntil([&] { return fake.Node()->CurrentTermCommitted(); }, 2000);
  if (!committed_ok) {
    const auto dbg = fake.Status();
    std::fprintf(stderr, "DEBUG role=%d term=%d commit=%d last_applied=%d log=%d\n", dbg.role, dbg.term,
                 dbg.commit_index, dbg.last_applied, dbg.log_last_index);
  }
  ASSERT_TRUE(committed_ok);

  auto try_promote = [&](std::vector<int> ids) {
    MembershipChangeRequest request;
    request.op = kMembershipOpPromote;
    request.node_ids = std::move(ids);
    return fake.Node()->HandleMembershipChange(request);
  };
  auto reply = try_promote({100});
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.error, "not_caught_up");
  reply = try_promote({999});
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.error, "unknown_replica");
  reply = try_promote({});
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.error, "empty_promote_ids");
  reply = try_promote({-3});
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.error, "invalid_promote_target");
  // Promoting an already committed voter is an idempotent success (no new entry).
  const int before_log = fake.Status().log_last_index;
  const auto before_latest = DecodeStatusConfig(fake.Status().latest_config);
  reply = try_promote({0});
  EXPECT_TRUE(reply.success) << reply.error;
  EXPECT_TRUE(reply.already_member);
  EXPECT_EQ(reply.revision, before_latest.revision);
  const auto after = fake.Status();
  EXPECT_EQ(after.log_last_index, before_log);
  EXPECT_FALSE(DecodeStatusConfig(after.latest_config).joint);
  fake.Stop();
}

TEST(MembershipRaftTest, PromotePendingConcurrencyJointGateAndCompletion) {
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 300, 20);
  fake.EnableLease(30, 5);
  fake.SetPreVotePeers({1});
  fake.SetVotePeers({1});
  fake.SetAckPeers({1, 100, 101});
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->CurrentTermCommitted(); }, 2000));
  // Stable simple read path & lease are available before the change.
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->LeaseValid(); }, 1000));
  QueryRequest query;
  query.key = "k";
  auto query_reply = fake.Node()->Query(query);
  EXPECT_TRUE(query_reply.success);
  EXPECT_GE(query_reply.read_index, 0);
  // Learners lag 0 (they acked the no-op); promote now passes the catch-up gate.
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *node = fake.Node();
        return node->PeerMatchIndex(100) >= node->LogSize() && node->PeerMatchIndex(101) >= node->LogSize();
      },
      2000));

  // Pause ACKs so the joint entry is appended (latest=joint) but cannot commit.
  fake.SetPauseAcks(true);
  MembershipChangeReply promote_reply;
  std::thread promote_thread([&] {
    MembershipChangeRequest request;
    request.op = kMembershipOpPromote;
    request.node_ids = {100, 101};
    promote_reply = fake.Node()->HandleMembershipChange(request);
  });
  const bool joint_pending = WaitUntil(
      [&] {
        const auto status = fake.Status();
        const auto latest = DecodeStatusConfig(status.latest_config);
        const auto committed = DecodeStatusConfig(status.committed_config);
        return latest.joint && latest.revision == 2 && !committed.joint && committed.revision == 1 &&
               status.has_pending_config;
      },
      1500);
  ASSERT_TRUE(joint_pending);
  // While the joint / pending change is in flight: reads and lease are rejected,
  // and no second configuration change (promote or add learner) is accepted.
  EXPECT_FALSE(fake.Node()->LeaseValid());
  query_reply = fake.Node()->Query(query);
  EXPECT_FALSE(query_reply.success);
  EXPECT_EQ(query_reply.read_index, -1);
  MembershipChangeRequest concurrent;
  concurrent.op = kMembershipOpPromote;
  concurrent.node_ids = {100};
  auto concurrent_reply = fake.Node()->HandleMembershipChange(concurrent);
  EXPECT_FALSE(concurrent_reply.success);
  EXPECT_EQ(concurrent_reply.error, "change_in_progress");
  MembershipChangeRequest add_learner;
  add_learner.op = kMembershipOpAddLearner;
  add_learner.node_id = 102;
  add_learner.host = "127.0.0.1";
  add_learner.port = 31102;
  auto add_reply = fake.Node()->HandleMembershipChange(add_learner);
  EXPECT_FALSE(add_reply.success);
  EXPECT_EQ(add_reply.error, "change_in_progress");
  fake.SetPauseAcks(false);
  promote_thread.join();
  EXPECT_TRUE(promote_reply.success) << promote_reply.error;
  EXPECT_EQ(promote_reply.revision, 2);
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimple(fake.Status(), 3, {0, 1, 2, 100, 101}); }, 3000));
  // Stable simple again: reads, lease and new writes work; C_new is the stable config.
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->LeaseValid(); }, 1500));
  query_reply = fake.Node()->Query(query);
  EXPECT_TRUE(query_reply.success);
  EXPECT_GE(query_reply.read_index, 0);
  EXPECT_TRUE(fake.Node()->Propose("after=promote", 7).success);
  // A subsequent add-learner is allowed again (pending cleared).
  MembershipChangeRequest add_after;
  add_after.op = kMembershipOpAddLearner;
  add_after.node_id = 102;
  add_after.host = "127.0.0.1";
  add_after.port = 31102;
  const auto added = fake.Node()->HandleMembershipChange(add_after);
  EXPECT_TRUE(added.success) << added.error;
  EXPECT_EQ(added.revision, 4);
  fake.Stop();
}

TEST(MembershipRaftTest, ReadIndexAndLeaseRejectPendingSimpleChange) {
  // Stable simple config: voters {0,1,2}, learners {100,101}; elect with votes {1}.
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 300, 20);
  fake.EnableLease(30, 5);
  fake.SetPreVotePeers({1});
  fake.SetVotePeers({1});
  fake.SetAckPeers({1});
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->CurrentTermCommitted(); }, 2000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->LeaseValid(); }, 1500));
  QueryRequest query;
  query.key = "k";
  auto reply = fake.Node()->Query(query);
  EXPECT_TRUE(reply.success);

  // Pause ACKs, then start an add-learner change: latest becomes the simple rev2
  // config (uncommitted) while committed stays rev1 -> pending simple config.
  fake.SetPauseAcks(true);
  MembershipChangeReply add_reply;
  std::thread add_thread([&] {
    MembershipChangeRequest request;
    request.op = kMembershipOpAddLearner;
    request.node_id = 102;
    request.host = "127.0.0.1";
    request.port = 31102;
    add_reply = fake.Node()->HandleMembershipChange(request);
  });
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto status = fake.Status();
        const auto latest = DecodeStatusConfig(status.latest_config);
        const auto committed = DecodeStatusConfig(status.committed_config);
        return !latest.joint && latest.revision == 2 && committed.revision == 1 && status.has_pending_config;
      },
      1500));
  // The config append must have invalidated the lease; reads must fail while pending.
  EXPECT_FALSE(fake.Node()->LeaseValid());
  reply = fake.Node()->Query(query);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.read_index, -1);
  fake.SetPauseAcks(false);
  add_thread.join();
  EXPECT_TRUE(add_reply.success) << add_reply.error;
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimple(fake.Status(), 2, {0, 1, 2}); }, 3000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->LeaseValid(); }, 1500));
  reply = fake.Node()->Query(query);
  EXPECT_TRUE(reply.success);
  EXPECT_GE(reply.read_index, 0);
  fake.Stop();
}

TEST(MembershipRaftTest, UncommittedJointTruncationRollsBackLatestConfig) {
  // ---- Uncommitted joint truncated by a conflicting entry from a new leader ----
  {
    RaftNode node;
    node.SetNodeId(0);
    InMemoryRaftTransport transport;
    node.SetTransportLocked(&transport);
    RecordingStateMachine state_machine;
    StateMachineHost host(&state_machine);
    node.Deps().state_machine_host = &host;
    RaftNode::MembershipBootstrap bootstrap;
    bootstrap.members = FiveMemberBootstrap(31000);
    node.EnableMembership(bootstrap, nullptr);

    const auto stable = StableSimpleConfig(31000);
    MembershipConfig joint;
    std::string error;
    ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 2, 1, &joint, &error)) << error;
    AppendEntriesRequest request;
    request.term = 1;
    request.leader_id = 0;
    request.prev_log_index = 0;
    request.prev_log_term = 0;
    request.leader_commit = 1;  // only index 1 ("a=1") is committed; joint@2 is not
    WalEntry first;
    first.index = 1;
    first.term = 1;
    first.payload = "a=1";
    WalEntry second;
    second.index = 2;
    second.term = 1;
    second.payload = EncodeMembershipEntry(joint);
    request.entries = {first, second};
    ASSERT_TRUE(node.AppendEntries(request).success);
    {
      const auto status = node.HandleMembershipStatus();
      const auto latest = DecodeConfigBlob(status.latest_config);
      const auto committed = DecodeConfigBlob(status.committed_config);
      const auto applied = DecodeConfigBlob(status.applied_config);
      EXPECT_TRUE(latest.joint);
      EXPECT_EQ(latest.revision, 2);
      EXPECT_FALSE(committed.joint);
      EXPECT_EQ(committed.revision, 1);
      EXPECT_FALSE(applied.joint);
      EXPECT_EQ(applied.revision, 1);
      EXPECT_TRUE(status.has_pending_config);
      EXPECT_EQ(node.LogSize(), 2);
      ASSERT_EQ(state_machine.applied.size(), 1U);
      EXPECT_EQ(state_machine.applied[0].payload, "a=1");
    }
    // New leader (term 2) overwrites the uncommitted joint at index 2 while the
    // committed prefix stays intact: latest must fall back to the retained
    // committed config; committed/applied never roll back.
    AppendEntriesRequest override_request;
    override_request.term = 2;
    override_request.leader_id = 1;
    override_request.prev_log_index = 1;
    override_request.prev_log_term = 1;
    override_request.leader_commit = 1;
    WalEntry replacement;
    replacement.index = 2;
    replacement.term = 2;
    replacement.payload = "b=2";
    override_request.entries = {replacement};
    ASSERT_TRUE(node.AppendEntries(override_request).success);
    {
      const auto status = node.HandleMembershipStatus();
      const auto latest = DecodeConfigBlob(status.latest_config);
      const auto committed = DecodeConfigBlob(status.committed_config);
      const auto applied = DecodeConfigBlob(status.applied_config);
      EXPECT_FALSE(latest.joint);
      EXPECT_EQ(latest.revision, 1);
      EXPECT_EQ(committed.revision, 1);
      EXPECT_EQ(applied.revision, 1);
      EXPECT_FALSE(status.has_pending_config);
      EXPECT_EQ(node.LogSize(), 2);
      ASSERT_EQ(state_machine.applied.size(), 1U);  // "b=2" is still uncommitted
      EXPECT_EQ(state_machine.applied[0].payload, "a=1");
    }
  }
}

TEST(MembershipRaftTest, CommittedJointCNewTruncationRollsBackLatestToJoint) {
  // ---- Committed joint + uncommitted C_new: C_new conflict rolls latest back to
  //      the committed joint; committed config never regresses ----
  {
    RaftNode node;
    node.SetNodeId(0);
    InMemoryRaftTransport transport;
    node.SetTransportLocked(&transport);
    RecordingStateMachine state_machine;
    StateMachineHost host(&state_machine);
    node.Deps().state_machine_host = &host;
    RaftNode::MembershipBootstrap bootstrap;
    bootstrap.members = FiveMemberBootstrap(31000);
    node.EnableMembership(bootstrap, nullptr);

    const auto stable = StableSimpleConfig(31000);
    MembershipConfig joint;
    std::string error;
    ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 2, 1, &joint, &error)) << error;
    MembershipConfig c_new;
    ASSERT_TRUE(MakeNewConfigFromJoint(joint, 3, 1, &c_new, &error)) << error;

    AppendEntriesRequest commit_joint;
    commit_joint.term = 1;
    commit_joint.leader_id = 0;
    commit_joint.prev_log_index = 0;
    commit_joint.prev_log_term = 0;
    commit_joint.leader_commit = 2;  // commit normal@1 + joint@2
    WalEntry first;
    first.index = 1;
    first.term = 1;
    first.payload = "a=1";
    WalEntry joint_entry;
    joint_entry.index = 2;
    joint_entry.term = 1;
    joint_entry.payload = EncodeMembershipEntry(joint);
    commit_joint.entries = {first, joint_entry};
    ASSERT_TRUE(node.AppendEntries(commit_joint).success);
    {
      const auto status = node.HandleMembershipStatus();
      const auto applied = DecodeConfigBlob(status.applied_config);
      EXPECT_TRUE(applied.joint);
      EXPECT_EQ(applied.revision, 2);
      EXPECT_TRUE(status.has_pending_config);  // committed joint waiting for C_new => pending
      ASSERT_EQ(state_machine.applied.size(), 1U);
      EXPECT_EQ(state_machine.applied[0].payload, "a=1");
    }
    // Append uncommitted C_new (leader_commit stays 2).
    AppendEntriesRequest append_c_new;
    append_c_new.term = 1;
    append_c_new.leader_id = 0;
    append_c_new.prev_log_index = 2;
    append_c_new.prev_log_term = 1;
    append_c_new.leader_commit = 2;
    WalEntry c_new_entry;
    c_new_entry.index = 3;
    c_new_entry.term = 1;
    c_new_entry.payload = EncodeMembershipEntry(c_new);
    append_c_new.entries = {c_new_entry};
    ASSERT_TRUE(node.AppendEntries(append_c_new).success);
    {
      const auto status = node.HandleMembershipStatus();
      const auto latest = DecodeConfigBlob(status.latest_config);
      const auto committed = DecodeConfigBlob(status.committed_config);
      const auto applied = DecodeConfigBlob(status.applied_config);
      EXPECT_FALSE(latest.joint);
      EXPECT_EQ(latest.revision, 3);
      EXPECT_EQ(latest.VoterIds(), (std::vector<int>{0, 1, 2, 100, 101}));
      EXPECT_TRUE(committed.joint);
      EXPECT_EQ(committed.revision, 2);
      EXPECT_TRUE(applied.joint);
      EXPECT_EQ(applied.revision, 2);
      EXPECT_TRUE(status.has_pending_config);
    }
    // A new leader (term 2) with the same committed joint prefix overwrites the
    // uncommitted C_new at index 3; latest must become the committed joint again.
    AppendEntriesRequest override_request;
    override_request.term = 2;
    override_request.leader_id = 1;
    override_request.prev_log_index = 2;
    override_request.prev_log_term = 1;
    override_request.leader_commit = 2;
    WalEntry replacement;
    replacement.index = 3;
    replacement.term = 2;
    replacement.payload = "c=3";
    override_request.entries = {replacement};
    ASSERT_TRUE(node.AppendEntries(override_request).success);
    {
      const auto status = node.HandleMembershipStatus();
      const auto latest = DecodeConfigBlob(status.latest_config);
      const auto committed = DecodeConfigBlob(status.committed_config);
      const auto applied = DecodeConfigBlob(status.applied_config);
      EXPECT_TRUE(latest.joint);
      EXPECT_EQ(latest.revision, 2);
      EXPECT_EQ(committed.revision, 2);
      EXPECT_TRUE(committed.joint);
      EXPECT_EQ(applied.revision, 2);
      EXPECT_TRUE(status.has_pending_config);
      EXPECT_EQ(node.LogSize(), 3);
      ASSERT_EQ(state_machine.applied.size(), 1U);
    }
  }
}

TEST(MembershipRaftTest, CNewWithoutJointParentRejectedByIncomingValidator) {
  // ---- C_new without its joint parent is rejected by the incoming-log validator ----
  {
    RaftNode node;
    node.SetNodeId(0);
    InMemoryRaftTransport transport;
    node.SetTransportLocked(&transport);
    RaftNode::MembershipBootstrap bootstrap;
    bootstrap.members = FiveMemberBootstrap(31000);
    node.EnableMembership(bootstrap, nullptr);
    const auto stable = StableSimpleConfig(31000);
    MembershipConfig joint;
    std::string error;
    ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 1, 1, &joint, &error)) << error;
    MembershipConfig c_new;
    ASSERT_TRUE(MakeNewConfigFromJoint(joint, 2, 1, &c_new, &error)) << error;
    AppendEntriesRequest bad;
    bad.term = 1;
    bad.leader_id = 0;
    bad.prev_log_index = 0;
    bad.prev_log_term = 0;
    bad.leader_commit = 0;
    WalEntry entry;
    entry.index = 1;
    entry.term = 1;
    entry.payload = EncodeMembershipEntry(c_new);  // skips the joint config
    bad.entries = {entry};
    EXPECT_FALSE(node.AppendEntries(bad).success);
    EXPECT_EQ(node.LogSize(), 0);
    const auto latest = DecodeStatusConfig(node.HandleMembershipStatus().latest_config);
    EXPECT_FALSE(latest.joint);
    EXPECT_EQ(latest.revision, 1);
  }
}

TEST(MembershipRaftTest, PromotedLearnerLeaderDoesNotStepDownBeforeJointCommits) {
  // A learner promoted by an uncommitted joint config is a voter in the latest
  // config but still a learner in the committed simple config.  If it wins a
  // joint-quorum election it must stay leader and drive joint + C_new to commit;
  // the self-removal step-down check applies only when it is no longer a voter
  // in both committed and latest configs.
  MembershipConfig stable;
  stable.revision = 1;
  for (int id = 0; id < 3; id++) {
    stable.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 31000 + id}});
  }
  for (const int id : {3, 4}) {
    stable.members.push_back(MembershipMember{id, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 31000 + id}});
  }
  stable = NormalizeMembershipConfig(std::move(stable));
  FakeRaftNode fake(stable, 3, 80, 20);
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {3, 4}, 1, 1, &joint, &error)) << error;
  ASSERT_TRUE(fake.FeedConfigEntry(1, 1, joint, 0));
  fake.SetPreVotePeers({0, 1});
  fake.SetVotePeers({0, 1});
  fake.SetAckPeers({0, 1});  // old {0,1}=2/3 and new {3,0,1}=3/5
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimple(fake.Status(), 3, {0, 1, 2, 3, 4}); }, 4000))
      << "promoted learner leader stepped down before committing joint/C_new";
  EXPECT_EQ(fake.Node()->GetRole(), Role::LEADER);
  EXPECT_GT(fake.Node()->CommitIndex(), 0);
  fake.Stop();
}

TEST(MembershipRaftTest, StaleTermVotesDoNotInstallLeaderAfterHigherTermVote) {
  // A candidate can receive a higher-term RequestVote while its own formal
  // RequestVote RPCs are in flight.  Those old-term granted votes must not
  // install it as leader of the newer term (which produced a transient
  // same-term dual-leader window in the membership-reconfig chaos run).
  RaftNode node;
  node.SetNodeId(0);
  node.SetElectionTimeoutMs(40);
  node.SetHeartbeatMs(10);
  InMemoryRaftTransport transport;
  node.SetTransportLocked(&transport);
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = FiveMemberBootstrap(31000);
  node.EnableMembership(bootstrap, nullptr);
  std::atomic<bool> started_higher_vote{false};
  std::atomic<bool> injected_higher_vote{false};
  std::atomic<bool> higher_granted{false};
  transport.vote_handler = [&](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool {
    reply->term = request.pre_vote ? node.Term() : request.term;
    reply->granted = true;
    if (!request.pre_vote && !started_higher_vote) {
      started_higher_vote.store(true);
      RequestVoteRequest higher;
      higher.term = request.term + 1;
      higher.candidate_id = 1;
      higher.last_log_index = 0;
      higher.last_log_term = 0;
      higher_granted.store(node.Vote(higher).granted);
      injected_higher_vote.store(true);
    }
    return true;
  };
  node.StartRaft();
  ASSERT_TRUE(WaitUntil([&] { return injected_higher_vote.load(); }, 2000));
  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  node.StopRaft();
  EXPECT_TRUE(higher_granted.load());
  EXPECT_EQ(node.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(node.Term(), 2);
  EXPECT_EQ(node.LogSize(), 0);
}

}  // namespace bustub::replication
