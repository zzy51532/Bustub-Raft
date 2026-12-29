//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_retire_test.cpp
//
// Identification: test/replica/membership_retire_test.cpp
//
// 测试：remove learner/voter、replace（单个 + 批量）、remove/replace 上的
// joint quorum、C_new 提交后 leader 自移除退位、retired
// 节点隔离（不竞选 / 不投票 / 不提 term / 不可读写 / 不响应管理）、pending 门禁、
// 幂等性 / 错误码、截断回滚，以及 config 条目过滤。
//===----------------------------------------------------------------------===//

#include "membership_test_support.h"

namespace bustub::replication {

namespace {

auto VoterMembers(const std::vector<int> &ids, int base_port) -> std::vector<MembershipMember> {
  std::vector<MembershipMember> members;
  for (const int id : ids) {
    members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", base_port + id}});
  }
  return members;
}

auto ApplyChangeWithRetry(InMemoryCluster &cluster, const MembershipChangeRequest &request,
                          MembershipChangeReply *reply) -> RaftNode * {
  for (int attempt = 0; attempt < 30; attempt++) {
    RaftNode *current = cluster.Leader();
    if (current != nullptr) {
      *reply = current->HandleMembershipChange(request);
      if (reply->success || !reply->not_leader) {
        return current;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return nullptr;
}

auto AllNodesStable(InMemoryCluster &cluster, const std::vector<int> &ids, int revision, const std::vector<int> &voters,
                    const std::vector<int> &learners) -> bool {
  for (const int id : ids) {
    RaftNode *node = cluster.Node(id);
    if (node == nullptr ||
        !StatusIsStableSimpleWithMembers(node->HandleMembershipStatus(), revision, voters, learners)) {
      return false;
    }
  }
  return true;
}

auto LearnersCaughtUp(RaftNode *leader, const std::vector<int> &ids) -> bool {
  if (leader == nullptr) {
    return false;
  }
  const auto status = leader->HandleMembershipStatus();
  for (const int id : ids) {
    bool found = false;
    for (const auto &peer : status.peers) {
      if (peer.id == id && peer.lag_entries == 0) {
        found = true;
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

auto MakeRemoveRequest(const std::vector<int> &ids) -> MembershipChangeRequest {
  MembershipChangeRequest request;
  request.op = kMembershipOpRemove;
  request.node_ids = ids;
  request.node_id = ids.size() == 1 ? ids[0] : -1;
  return request;
}

auto MakeReplaceRequest(const std::vector<int> &old_ids, const std::vector<int> &new_ids) -> MembershipChangeRequest {
  MembershipChangeRequest request;
  request.op = kMembershipOpReplace;
  request.node_ids = old_ids;
  request.replace_ids = new_ids;
  return request;
}

}  // namespace

TEST(MembershipRetireTest, RemoveLearnerSimpleAndIdempotent) {
  InMemoryCluster cluster;
  const auto members = FiveMemberBootstrap(31000);  // voters {0,1,2}，learners {100,101}
  for (const int id : {0, 1, 2, 100, 101}) {
    cluster.AddWithMembers(id, members);
  }
  cluster.StartAll();
  RaftNode *leader = FindStableLeader(cluster, 8000);
  ASSERT_NE(leader, nullptr);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("seed=1", 1).success;
      },
      8000));
  ASSERT_TRUE(WaitUntil([&] { return LearnersCaughtUp(cluster.Leader(), {100, 101}); }, 8000));

  MembershipChangeReply reply;
  ASSERT_NE(ApplyChangeWithRetry(cluster, MakeRemoveRequest({100}), &reply), nullptr);
  ASSERT_TRUE(reply.success) << reply.error;
  EXPECT_EQ(reply.revision, 2);
  EXPECT_GT(reply.config_index, 0);
  const std::vector<int> voters{0, 1, 2};
  const std::vector<int> learners{101};
  ASSERT_TRUE(WaitUntil([&] { return AllNodesStable(cluster, {0, 1, 2, 101}, 2, voters, learners); }, 8000));
  // 被移除的 learner 100 不再是复制目标；它停留在旧
  // config（rev1 的 learner）上，永远不能竞选或计入 quorum。
  leader = cluster.Leader();
  ASSERT_NE(leader, nullptr);
  const auto status = leader->HandleMembershipStatus();
  bool lists_100 = false;
  for (const auto &peer : status.peers) {
    if (peer.id == 100) {
      lists_100 = true;
    }
  }
  EXPECT_FALSE(lists_100);
  EXPECT_EQ(cluster.Node(100)->GetRole(), Role::FOLLOWER);
  EXPECT_FALSE(cluster.Node(100)->IsRetired());  // 过时的旧 config 仍把它列为 learner
  EXPECT_TRUE(cluster.Node(100)->HandleMembershipChange(MakeRemoveRequest({101})).not_leader);

  // 重复 remove 是幂等的：成功且不产生新的日志条目 / revision。
  const auto before = leader->HandleMembershipStatus();
  const auto repeated = leader->HandleMembershipChange(MakeRemoveRequest({100}));
  EXPECT_TRUE(repeated.success) << repeated.error;
  EXPECT_TRUE(repeated.already_member);
  EXPECT_EQ(repeated.revision, 2);
  EXPECT_EQ(leader->HandleMembershipStatus().log_last_index, before.log_last_index);
  // remove 批次中的未知 id 被忽略；全部不存在时是幂等成功。
  const auto unknown = leader->HandleMembershipChange(MakeRemoveRequest({999, 100}));
  EXPECT_TRUE(unknown.success) << unknown.error;
  EXPECT_TRUE(unknown.already_member);
  EXPECT_EQ(leader->HandleMembershipStatus().log_last_index, before.log_last_index);

  ASSERT_TRUE(WaitUntil([&] { return leader->Propose("after=remove_learner", 2).success; }, 5000));
  QueryRequest query;
  query.key = "seed";
  const auto query_reply = leader->Query(query);
  EXPECT_TRUE(query_reply.success);
  EXPECT_TRUE(query_reply.found);
  EXPECT_EQ(query_reply.value, "1");
  EXPECT_EQ(cluster.Node(100)->GetRole(), Role::FOLLOWER);
}

TEST(MembershipRetireTest, RemoveVotersFiveToThreeAutoCompletesAndRemovedCannotWin) {
  InMemoryCluster cluster;
  const auto members = VoterMembers({0, 1, 2, 3, 4}, 31600);
  for (const int id : {0, 1, 2, 3, 4}) {
    cluster.AddWithMembers(id, members);
  }
  cluster.StartAll();
  ASSERT_NE(FindStableLeader(cluster, 8000), nullptr);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("seed=1", 1).success;
      },
      8000));
  MembershipChangeReply reply;
  RaftNode *leader = ApplyChangeWithRetry(cluster, MakeRemoveRequest({3, 4}), &reply);
  ASSERT_NE(leader, nullptr);
  ASSERT_TRUE(reply.success) << reply.error;
  EXPECT_EQ(reply.revision, 2);  // 两次移除共用同一个 joint
  const std::vector<int> voters{0, 1, 2};
  const std::vector<int> none;
  ASSERT_TRUE(WaitUntil([&] { return AllNodesStable(cluster, {0, 1, 2}, 3, voters, none); }, 10000));
  leader = cluster.Leader();
  ASSERT_NE(leader, nullptr);
  const int leader_id = leader->NodeId();
  ASSERT_TRUE(leader_id >= 0 && leader_id <= 2);
  const int term_after_remove = leader->Term();
  const auto status = leader->HandleMembershipStatus();
  EXPECT_EQ(status.peers.size(), 3U);  // 复制目标恰好是 latest voters {0,1,2}

  // 被移除的节点 3 和 4 保留 joint config（或被视为无关）：它们绝不能
  // 成为 leader，且当前成员会拒绝它们更高 term 的投票尝试
  // 而不提升集群 term。
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  EXPECT_EQ(leader->GetRole(), Role::LEADER);
  EXPECT_EQ(leader->Term(), term_after_remove);
  EXPECT_NE(cluster.Node(3)->GetRole(), Role::LEADER);
  EXPECT_NE(cluster.Node(4)->GetRole(), Role::LEADER);
  RequestVoteRequest stale_vote;
  stale_vote.term = term_after_remove + 7;
  stale_vote.candidate_id = 3;
  stale_vote.last_log_index = 1000;
  stale_vote.last_log_term = stale_vote.term;
  const auto vote_reply = cluster.Node(0)->Vote(stale_vote);
  EXPECT_FALSE(vote_reply.granted);
  EXPECT_EQ(cluster.Node(0)->Term(), term_after_remove);

  ASSERT_TRUE(WaitUntil([&] { return leader->Propose("after=remove_voters", 2).success; }, 5000));
  QueryRequest query;
  query.key = "seed";
  const auto query_reply = leader->Query(query);
  EXPECT_TRUE(query_reply.success);
  EXPECT_EQ(query_reply.value, "1");
  // 移除最后一批 voter 会被拒绝；重复 remove 是幂等的。
  const auto last = leader->HandleMembershipChange(MakeRemoveRequest({0, 1, 2}));
  EXPECT_FALSE(last.success);
  EXPECT_EQ(last.error, "last_voter");
  const auto before_retry = leader->HandleMembershipStatus();
  const auto repeated = leader->HandleMembershipChange(MakeRemoveRequest({3, 4}));
  EXPECT_TRUE(repeated.success) << repeated.error;
  EXPECT_TRUE(repeated.already_member);
  EXPECT_EQ(leader->HandleMembershipStatus().log_last_index, before_retry.log_last_index);
}

TEST(MembershipRetireTest, ReplaceVoterWithCaughtUpLearnerThreeToThree) {
  InMemoryCluster cluster;
  const auto members = FiveMemberBootstrap(31000);  // voters {0,1,2}，learners {100,101}
  for (const int id : {0, 1, 2, 100, 101}) {
    cluster.AddWithMembers(id, members);
  }
  cluster.StartAll();
  ASSERT_NE(FindStableLeader(cluster, 8000), nullptr);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("seed=1", 1).success;
      },
      8000));
  ASSERT_TRUE(WaitUntil([&] { return LearnersCaughtUp(cluster.Leader(), {100, 101}); }, 8000));
  RaftNode *leader = cluster.Leader();
  const int leader_id = leader->NodeId();
  const int old_voter = leader_id == 1 ? 2 : 1;  // 在新 core 中保留旧 leader
  MembershipChangeReply reply;
  ASSERT_NE(ApplyChangeWithRetry(cluster, MakeReplaceRequest({old_voter}, {100}), &reply), nullptr);
  ASSERT_TRUE(reply.success) << reply.error;
  EXPECT_EQ(reply.revision, 2);  // 只用一个 joint，绝不先 remove 再 add
  std::vector<int> expected_voters;
  for (const int id : {0, 1, 2}) {
    if (id != old_voter) {
      expected_voters.push_back(id);
    }
  }
  expected_voters.push_back(100);
  std::sort(expected_voters.begin(), expected_voters.end());
  const std::vector<int> learners{101};
  std::vector<int> member_nodes = expected_voters;
  member_nodes.push_back(101);
  ASSERT_TRUE(WaitUntil([&] { return AllNodesStable(cluster, member_nodes, 3, expected_voters, learners); }, 10000));
  leader = cluster.Leader();
  ASSERT_NE(leader, nullptr);
  EXPECT_NE(leader->NodeId(), old_voter);
  // 被移除的旧 voter 保留 joint config；它无法当选，也不干扰写入。
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  EXPECT_NE(cluster.Node(old_voter)->GetRole(), Role::LEADER);
  EXPECT_EQ(cluster.Node(100)->HandleMembershipStatus().peers.size(), 4U);
  ASSERT_TRUE(WaitUntil([&] { return leader->Propose("after=replace", 2).success; }, 5000));
  QueryRequest query;
  query.key = "after";
  EXPECT_EQ(leader->Query(query).value, "replace");
}

TEST(MembershipRetireTest, BatchReplaceTwoVotersInOneJoint) {
  InMemoryCluster cluster;
  const auto members = FiveMemberBootstrap(31000);  // voters {0,1,2}，learners {100,101}
  for (const int id : {0, 1, 2, 100, 101}) {
    cluster.AddWithMembers(id, members);
  }
  cluster.StartAll();
  ASSERT_NE(FindStableLeader(cluster, 8000), nullptr);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Leader();
        return current != nullptr && current->Propose("seed=1", 1).success;
      },
      8000));
  ASSERT_TRUE(WaitUntil([&] { return LearnersCaughtUp(cluster.Leader(), {100, 101}); }, 8000));
  RaftNode *leader = cluster.Leader();
  const int leader_id = leader->NodeId();
  std::vector<int> old_ids;
  for (const int id : {0, 1, 2}) {
    if (id != leader_id) {
      old_ids.push_back(id);
    }
  }
  MembershipChangeReply reply;
  ASSERT_NE(ApplyChangeWithRetry(cluster, MakeReplaceRequest(old_ids, {100, 101}), &reply), nullptr);
  ASSERT_TRUE(reply.success) << reply.error;
  EXPECT_EQ(reply.revision, 2);  // 两次替换合并在同一个 joint revision 中
  std::vector<int> expected_voters{leader_id, 100, 101};
  std::sort(expected_voters.begin(), expected_voters.end());
  ASSERT_TRUE(WaitUntil([&] { return AllNodesStable(cluster, expected_voters, 3, expected_voters, {}); }, 10000));
  leader = cluster.Leader();
  ASSERT_NE(leader, nullptr);
  EXPECT_TRUE(std::find(expected_voters.begin(), expected_voters.end(), leader->NodeId()) != expected_voters.end());
  const auto status = leader->HandleMembershipStatus();
  EXPECT_EQ(status.peers.size(), 3U);
  ASSERT_TRUE(WaitUntil([&] { return leader->Propose("after=batch_replace", 2).success; }, 5000));
}

TEST(MembershipRetireTest, LeaderSelfReplaceStepsDownAfterCNewCommits) {
  const auto stable = StableSimpleConfig(31000);  // voters {0,1,2}，learners {100,101}
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {0}, {100}, 1, 1, &joint, &error)) << error;
  FakeRaftNode fake(stable, 0, 300, 20);
  ASSERT_TRUE(fake.FeedConfigEntry(1, 1, joint, 0));
  fake.SetPreVotePeers({1, 100});  // 旧侧多数派 self 0 + 1；新侧多数派 1 + 100
  fake.SetVotePeers({1, 100});
  fake.SetAckPeers({1});  // 仅旧侧：新侧 {1,2,100} 只拿到 1 票
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  for (int i = 0; i < 4; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    EXPECT_EQ(fake.Node()->CommitIndex(), 0) << "joint remove of the leader needs the new-voter majority too";
  }
  {
    const auto latest = DecodeStatusConfig(fake.Status().latest_config);
    EXPECT_TRUE(latest.joint);
    EXPECT_EQ(latest.revision, 2);
    EXPECT_TRUE(latest.IsVoter(0));  // 旧侧身份保留到 C_new 提交
  }
  EXPECT_FALSE(fake.Node()->LeaseValid());
  QueryRequest query;
  query.key = "k";
  auto query_reply = fake.Node()->Query(query);
  EXPECT_FALSE(query_reply.success);
  EXPECT_EQ(query_reply.read_index, -1);

  // 两侧多数派（旧 self 0 + 1；新 1 + 100）：joint 提交，C_new
  // 被自动追加并在新 voters {1,2,100} 下提交，随后
  // 旧 leader 退位 / 进入 retired。
  fake.SetAckPeers({1, 100});
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimpleWithMembers(fake.Status(), 3, {1, 2, 100}, {101}); }, 4000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->GetRole() != Role::LEADER; }, 2000));
  EXPECT_EQ(fake.Node()->GetRole(), Role::FOLLOWER);
  EXPECT_TRUE(fake.Node()->IsRetired());
  EXPECT_TRUE(StatusIsRetired(fake.Status()));
  const int retired_term = fake.Node()->Term();
  EXPECT_FALSE(fake.Node()->Propose("after=self_remove", 1).success);
  EXPECT_FALSE(fake.Node()->Query(query).success);
  EXPECT_FALSE(fake.Node()->LeaseValid());
  RequestVoteRequest vote;
  vote.term = retired_term + 5;
  vote.candidate_id = 1;
  vote.last_log_index = 100;
  vote.last_log_term = vote.term;
  EXPECT_FALSE(fake.Node()->Vote(vote).granted);
  EXPECT_EQ(fake.Node()->Term(), retired_term);
  vote.pre_vote = true;
  EXPECT_FALSE(fake.Node()->Vote(vote).granted);
  EXPECT_EQ(fake.Node()->Term(), retired_term);
  AppendEntriesRequest append;
  append.term = retired_term + 9;
  append.leader_id = 1;
  append.prev_log_index = 0;
  append.prev_log_term = 0;
  append.leader_commit = 0;
  EXPECT_FALSE(fake.Node()->AppendEntries(append).success);
  EXPECT_EQ(fake.Node()->Term(), retired_term);
  const auto remove = fake.Node()->HandleMembershipChange(MakeRemoveRequest({1}));
  EXPECT_FALSE(remove.success);
  EXPECT_EQ(remove.error, "not_member");
  fake.Stop();
}

TEST(MembershipRetireTest, LeaderSelfRemoveByRemoveOpStepsDownAfterCNewCommits) {
  const auto stable = StableSimpleConfig(31000);  // voters {0,1,2}，learners {100,101}
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeRemoveConfig(stable, {0}, 1, 1, &joint, &error)) << error;
  FakeRaftNode fake(stable, 0, 300, 20);
  ASSERT_TRUE(fake.FeedConfigEntry(1, 1, joint, 0));
  fake.SetPreVotePeers({1, 2});
  fake.SetVotePeers({1, 2});
  fake.SetAckPeers({1});  // 旧侧多数派 self 0 + 1；新 voters {1,2} 只有 2 个中的 1 个
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  for (int i = 0; i < 4; i++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    EXPECT_EQ(fake.Node()->CommitIndex(), 0);
  }
  const auto pending_latest = DecodeStatusConfig(fake.Status().latest_config);
  EXPECT_TRUE(pending_latest.joint);
  EXPECT_TRUE(pending_latest.IsVoter(0));  // 旧侧身份保留到 C_new 提交
  EXPECT_EQ(pending_latest.next_voters, (std::vector<int>{1, 2}));
  EXPECT_EQ(pending_latest.next_learners, (std::vector<int>{100, 101}));
  fake.SetAckPeers({1, 2});
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimpleWithMembers(fake.Status(), 3, {1, 2}, {100, 101}); }, 4000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->GetRole() != Role::LEADER; }, 2000));
  EXPECT_EQ(fake.Node()->GetRole(), Role::FOLLOWER);
  EXPECT_TRUE(fake.Node()->IsRetired());
  EXPECT_TRUE(StatusIsRetired(fake.Status()));
  const int retired_term = fake.Node()->Term();
  EXPECT_FALSE(fake.Node()->Propose("after=self_remove", 1).success);
  QueryRequest query;
  query.key = "k";
  query.term = retired_term + 3;
  const auto query_reply = fake.Node()->Query(query);
  EXPECT_FALSE(query_reply.success);
  EXPECT_EQ(query_reply.read_index, -1);
  EXPECT_EQ(fake.Node()->Term(), retired_term);  // client 携带更高 term 不会唤醒 retired 节点
  fake.Stop();
}

TEST(MembershipRetireTest, RetiredNodeIsolationRejectsHigherTermAndAdmin) {
  MembershipConfig stable;
  stable.revision = 1;
  for (int id = 0; id < 3; id++) {
    stable.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 31700 + id}});
  }
  stable.members.push_back(MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 31800}});
  stable = NormalizeMembershipConfig(stable);
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {0}, {100}, 1, 1, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 2, 1, &c_new, &error)) << error;

  RaftNode node;
  node.SetNodeId(0);
  node.SetElectionTimeoutMs(60);
  node.SetHeartbeatMs(15);
  InMemoryRaftTransport transport;
  node.SetTransportLocked(&transport);
  KvStateMachine kv;
  StateMachineHost host(&kv);
  node.Deps().state_machine_host = &host;
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = stable.members;
  node.EnableMembership(bootstrap, nullptr);

  // 一条 AppendEntries 携带完整的 replace joint + C_new 并将其标记为已提交；
  // 节点 0（旧 leader）已不再是 C_new 的成员。
  AppendEntriesRequest request;
  request.term = 1;
  request.leader_id = 1;
  request.prev_log_index = 0;
  request.prev_log_term = 0;
  request.leader_commit = 2;
  WalEntry joint_entry{1, 1, 0, EncodeMembershipEntry(joint)};
  WalEntry cnew_entry{1, 2, 1, EncodeMembershipEntry(c_new)};
  request.entries = {joint_entry, cnew_entry};
  ASSERT_TRUE(node.AppendEntries(request).success);
  const auto status = node.HandleMembershipStatus();
  const auto latest = DecodeConfigBlob(status.latest_config);
  const auto committed = DecodeConfigBlob(status.committed_config);
  const auto applied = DecodeConfigBlob(status.applied_config);
  EXPECT_EQ(latest.revision, 3);
  EXPECT_EQ(committed.revision, 3);
  EXPECT_EQ(applied.revision, 3);
  EXPECT_EQ(latest.VoterIds(), (std::vector<int>{1, 2, 100}));
  EXPECT_FALSE(latest.IsMember(0));
  EXPECT_TRUE(StatusIsRetired(status));
  EXPECT_TRUE(node.IsRetired());
  EXPECT_EQ(node.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(node.Term(), 1);
  bool lists_self = false;
  for (const auto &peer : status.peers) {
    if (peer.id == 0) {
      lists_self = true;
    }
  }
  EXPECT_FALSE(lists_self);

  // retired 节点在 Raft 循环运行期间：从不竞选，term 保持不变。
  node.StartRaft();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(node.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(node.Term(), 1);
  RequestVoteRequest vote;
  vote.term = 9;
  vote.candidate_id = 1;
  vote.last_log_index = 100;
  vote.last_log_term = vote.term;
  EXPECT_FALSE(node.Vote(vote).granted);
  EXPECT_EQ(node.Term(), 1);
  vote.pre_vote = true;
  EXPECT_FALSE(node.Vote(vote).granted);
  EXPECT_EQ(node.Term(), 1);
  AppendEntriesRequest higher;
  higher.term = 12;
  higher.leader_id = 1;
  higher.prev_log_index = 2;
  higher.prev_log_term = 1;
  higher.leader_commit = 2;
  WalEntry extra{12, 3, 2, "should-not-apply"};
  higher.entries = {extra};
  const auto append_reply = node.AppendEntries(higher);
  EXPECT_FALSE(append_reply.success);
  EXPECT_EQ(append_reply.term, 1);
  EXPECT_EQ(node.Term(), 1);
  EXPECT_EQ(node.LogSize(), 2);
  SnapshotRequest snapshot;
  snapshot.last_index = 2;
  snapshot.last_term = 12;
  snapshot.entries = {extra, extra};
  EXPECT_FALSE(node.InstallSnapshot(snapshot).success);
  EXPECT_EQ(node.Term(), 1);
  EXPECT_EQ(node.LogSize(), 2);
  EXPECT_FALSE(node.Propose("k=v", 1).success);
  QueryRequest query;
  query.key = "k";
  const auto query_reply = node.Query(query);
  EXPECT_FALSE(query_reply.success);
  EXPECT_EQ(query_reply.read_index, -1);
  query.term = 11;
  EXPECT_FALSE(node.Query(query).success);
  EXPECT_EQ(node.Term(), 1);
  EXPECT_FALSE(node.LeaseValid());
  EXPECT_FALSE(node.CurrentTermCommitted());
  const auto change = node.HandleMembershipChange(MakeRemoveRequest({1}));
  EXPECT_FALSE(change.success);
  EXPECT_EQ(change.error, "not_member");
  JoinRequest join;
  join.node_id = 5;
  join.host = "127.0.0.1";
  join.port = 31905;
  const auto join_reply = node.HandleJoin(join);
  EXPECT_FALSE(join_reply.success);
  EXPECT_EQ(join_reply.error, "not_member");
  node.StopRaft();
  EXPECT_EQ(node.GetRole(), Role::FOLLOWER);
  EXPECT_TRUE(node.IsRetired());
}

TEST(MembershipRetireTest, RemoveReplaceRequestValidationErrors) {
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 200, 20);
  fake.SetPreVotePeers({1});
  fake.SetVotePeers({1});
  fake.SetAckPeers({1, 2, 100, 101});
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->CurrentTermCommitted(); }, 2000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *node = fake.Node();
        return node->PeerMatchIndex(100) >= node->LogSize() && node->PeerMatchIndex(101) >= node->LogSize();
      },
      2000));
  const auto expect_error = [&](const MembershipChangeRequest &request, const std::string &code) {
    const auto reply = fake.Node()->HandleMembershipChange(request);
    EXPECT_FALSE(reply.success);
    EXPECT_EQ(reply.error, code);
  };
  MembershipChangeRequest request;
  request.op = kMembershipOpRemove;
  expect_error(request, "empty_remove_ids");
  request.node_ids = {-3};
  expect_error(request, "invalid_remove_target");
  request.node_ids = {0, 1, 2};
  expect_error(request, "last_voter");
  request = MembershipChangeRequest{};
  request.op = kMembershipOpReplace;
  request.node_ids = {1};
  expect_error(request, "invalid_replace_pairs");
  request = MakeReplaceRequest({1}, {2});
  expect_error(request, "new_already_voter");
  request = MakeReplaceRequest({100}, {101});
  expect_error(request, "old_not_voter");
  request = MakeReplaceRequest({1}, {999});
  expect_error(request, "unknown_replica");
  request = MakeReplaceRequest({1}, {1});
  expect_error(request, "invalid_replace_target");
  request = MakeReplaceRequest({1, 1}, {100, 101});
  expect_error(request, "duplicate_replace_source");
  request = MakeReplaceRequest({1, 2}, {100, 100});
  expect_error(request, "duplicate_replace_target");
  request = MembershipChangeRequest{};
  request.op = 99;
  expect_error(request, "not_implemented");
  // 被拒绝的请求没有追加任何内容。
  EXPECT_EQ(DecodeStatusConfig(fake.Status().latest_config).revision, 1);
  fake.Stop();

  // 落后的 learner 在 promote/replace 时被拒绝，但仍可被 remove。
  FakeRaftNode lag(StableSimpleConfig(31000), 0, 200, 20);
  lag.SetPreVotePeers({1});
  lag.SetVotePeers({1});
  lag.SetAckPeers({1});  // voter 会 ack；learner 100/101 永远追不上
  lag.Start();
  ASSERT_TRUE(WaitForRole(lag.Node(), Role::LEADER, 3000));
  ASSERT_TRUE(WaitUntil([&] { return lag.Node()->CurrentTermCommitted(); }, 2000));
  const auto replace_reply = lag.Node()->HandleMembershipChange(MakeReplaceRequest({1}, {100}));
  EXPECT_FALSE(replace_reply.success);
  EXPECT_EQ(replace_reply.error, "not_caught_up");
  MembershipChangeRequest promote;
  promote.op = kMembershipOpPromote;
  promote.node_ids = {100};
  const auto promote_reply = lag.Node()->HandleMembershipChange(promote);
  EXPECT_FALSE(promote_reply.success);
  EXPECT_EQ(promote_reply.error, "not_caught_up");
  const auto remove_reply = lag.Node()->HandleMembershipChange(MakeRemoveRequest({100}));
  EXPECT_TRUE(remove_reply.success) << remove_reply.error;
  EXPECT_EQ(remove_reply.revision, 2);
  lag.Stop();
}

TEST(MembershipRetireTest, PendingRemoveReplacePromoteGateAndIdempotence) {
  FakeRaftNode fake(StableSimpleConfig(31000), 0, 300, 20);
  fake.EnableLease(30, 5);
  fake.SetPreVotePeers({1});
  fake.SetVotePeers({1});
  fake.SetAckPeers({1, 2, 100, 101});
  fake.Start();
  ASSERT_TRUE(WaitForRole(fake.Node(), Role::LEADER, 3000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->CurrentTermCommitted(); }, 2000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->LeaseValid(); }, 1500));
  QueryRequest query;
  query.key = "k";
  EXPECT_TRUE(fake.Node()->Query(query).success);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *node = fake.Node();
        return node->PeerMatchIndex(100) >= node->LogSize() && node->PeerMatchIndex(101) >= node->LogSize();
      },
      2000));

  fake.SetPauseAcks(true);
  MembershipChangeReply remove_reply;
  std::thread remove_thread([&] { remove_reply = fake.Node()->HandleMembershipChange(MakeRemoveRequest({1})); });
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto status = fake.Status();
        const auto latest = DecodeStatusConfig(status.latest_config);
        const auto committed = DecodeStatusConfig(status.committed_config);
        return latest.joint && latest.revision == 2 && !committed.joint && committed.revision == 1 &&
               status.has_pending_config;
      },
      1500));
  EXPECT_FALSE(fake.Node()->LeaseValid());
  auto query_reply = fake.Node()->Query(query);
  EXPECT_FALSE(query_reply.success);
  EXPECT_EQ(query_reply.read_index, -1);
  auto expect_pending = [&](const MembershipChangeRequest &request) {
    const auto reply = fake.Node()->HandleMembershipChange(request);
    EXPECT_FALSE(reply.success);
    EXPECT_EQ(reply.error, "change_in_progress");
  };
  expect_pending(MakeRemoveRequest({2}));
  expect_pending(MakeReplaceRequest({2}, {100}));
  MembershipChangeRequest promote;
  promote.op = kMembershipOpPromote;
  promote.node_ids = {100};
  expect_pending(promote);
  MembershipChangeRequest add;
  add.op = kMembershipOpAddLearner;
  add.node_id = 102;
  add.host = "127.0.0.1";
  add.port = 31102;
  expect_pending(add);

  fake.SetPauseAcks(false);
  remove_thread.join();
  ASSERT_TRUE(remove_reply.success) << remove_reply.error;
  EXPECT_EQ(remove_reply.revision, 2);
  ASSERT_TRUE(WaitUntil([&] { return StatusIsStableSimpleWithMembers(fake.Status(), 3, {0, 2}, {100, 101}); }, 4000));
  ASSERT_TRUE(WaitUntil([&] { return fake.Node()->LeaseValid(); }, 1500));
  EXPECT_TRUE(fake.Node()->Query(query).success);
  EXPECT_TRUE(fake.Node()->Propose("after=remove_pending", 5).success);
  const auto before = fake.Status();
  const auto repeated = fake.Node()->HandleMembershipChange(MakeRemoveRequest({1}));
  EXPECT_TRUE(repeated.success) << repeated.error;
  EXPECT_TRUE(repeated.already_member);
  EXPECT_EQ(repeated.revision, 3);
  EXPECT_EQ(fake.Status().log_last_index, before.log_last_index);
  const auto unknown = fake.Node()->HandleMembershipChange(MakeRemoveRequest({999}));
  EXPECT_TRUE(unknown.success) << unknown.error;
  EXPECT_TRUE(unknown.already_member);
  EXPECT_EQ(fake.Status().log_last_index, before.log_last_index);
  fake.Stop();
}

TEST(MembershipRetireTest, UncommittedRemoveConfigTruncatesAndConfigEntriesFiltered) {
  RaftNode node;
  node.SetNodeId(0);
  InMemoryRaftTransport transport;
  node.SetTransportLocked(&transport);
  RecordingStateMachine state_machine;
  StateMachineHost host(&state_machine);
  node.Deps().state_machine_host = &host;
  const auto stable = StableSimpleConfig(31000);  // voters {0,1,2}，learners {100,101}
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = stable.members;
  node.EnableMembership(bootstrap, nullptr);
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeRemoveConfig(stable, {1}, 2, 1, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 3, 1, &c_new, &error)) << error;

  AppendEntriesRequest first;
  first.term = 1;
  first.leader_id = 2;
  first.prev_log_index = 0;
  first.prev_log_term = 0;
  first.leader_commit = 1;
  WalEntry normal{1, 1, 0, "a=1"};
  WalEntry joint_entry{1, 2, 1, EncodeMembershipEntry(joint)};
  first.entries = {normal, joint_entry};
  ASSERT_TRUE(node.AppendEntries(first).success);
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
    ASSERT_EQ(state_machine.applied.size(), 1U);
    EXPECT_EQ(state_machine.applied[0].payload, "a=1");
  }
  // 更高 term 的 leader 覆盖未提交的 joint：latest 回滚。
  AppendEntriesRequest overwrite;
  overwrite.term = 2;
  overwrite.leader_id = 2;
  overwrite.prev_log_index = 1;
  overwrite.prev_log_term = 1;
  overwrite.leader_commit = 1;
  WalEntry replacement{2, 2, 1, "b=2"};
  overwrite.entries = {replacement};
  ASSERT_TRUE(node.AppendEntries(overwrite).success);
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
    ASSERT_EQ(state_machine.applied.size(), 1U);
  }
  // 已提交 joint + 未提交 C_new（term 3）；随后 C_new 被覆盖。
  ASSERT_TRUE(MakeRemoveConfig(stable, {1}, 2, 3, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 3, 3, &c_new, &error)) << error;
  AppendEntriesRequest commit_joint;
  commit_joint.term = 3;
  commit_joint.leader_id = 2;
  commit_joint.prev_log_index = 1;
  commit_joint.prev_log_term = 1;
  commit_joint.leader_commit = 2;
  joint_entry = WalEntry{3, 2, 1, EncodeMembershipEntry(joint)};
  WalEntry cnew_entry{3, 3, 2, EncodeMembershipEntry(c_new)};
  commit_joint.entries = {joint_entry, cnew_entry};
  ASSERT_TRUE(node.AppendEntries(commit_joint).success);
  {
    const auto status = node.HandleMembershipStatus();
    const auto latest = DecodeConfigBlob(status.latest_config);
    const auto committed = DecodeConfigBlob(status.committed_config);
    const auto applied = DecodeConfigBlob(status.applied_config);
    EXPECT_FALSE(latest.joint);
    EXPECT_EQ(latest.revision, 3);
    EXPECT_EQ(latest.VoterIds(), (std::vector<int>{0, 2}));
    EXPECT_TRUE(committed.joint);
    EXPECT_EQ(committed.revision, 2);
    EXPECT_TRUE(applied.joint);
    EXPECT_EQ(applied.revision, 2);
    EXPECT_TRUE(status.has_pending_config);
    ASSERT_EQ(state_machine.applied.size(), 1U);
  }
  AppendEntriesRequest override_cnew;
  override_cnew.term = 4;
  override_cnew.leader_id = 2;
  override_cnew.prev_log_index = 2;
  override_cnew.prev_log_term = 3;
  override_cnew.leader_commit = 2;
  WalEntry tail_normal{4, 3, 2, "c=3"};
  override_cnew.entries = {tail_normal};
  ASSERT_TRUE(node.AppendEntries(override_cnew).success);
  {
    const auto status = node.HandleMembershipStatus();
    const auto latest = DecodeConfigBlob(status.latest_config);
    const auto committed = DecodeConfigBlob(status.committed_config);
    const auto applied = DecodeConfigBlob(status.applied_config);
    EXPECT_TRUE(latest.joint);
    EXPECT_EQ(latest.revision, 2);
    EXPECT_TRUE(committed.joint);
    EXPECT_EQ(committed.revision, 2);
    EXPECT_TRUE(applied.joint);
    EXPECT_EQ(applied.revision, 2);
    EXPECT_TRUE(status.has_pending_config);
    EXPECT_EQ(node.LogSize(), 3);
    ASSERT_EQ(state_machine.applied.size(), 1U);
  }
}

TEST(MembershipRetireTest, UncommittedReplaceConfigTruncatesAndRollsBack) {
  RaftNode node;
  node.SetNodeId(0);
  InMemoryRaftTransport transport;
  node.SetTransportLocked(&transport);
  RecordingStateMachine state_machine;
  StateMachineHost host(&state_machine);
  node.Deps().state_machine_host = &host;
  const auto stable = StableSimpleConfig(31000);
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = stable.members;
  node.EnableMembership(bootstrap, nullptr);
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {1}, {100}, 2, 1, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 3, 1, &c_new, &error)) << error;
  AppendEntriesRequest request;
  request.term = 1;
  request.leader_id = 2;
  request.prev_log_index = 0;
  request.prev_log_term = 0;
  request.leader_commit = 2;  // joint 已提交；C_new 未提交
  request.entries = {WalEntry{1, 1, 0, "seed=1"}, WalEntry{1, 2, 1, EncodeMembershipEntry(joint)},
                     WalEntry{1, 3, 2, EncodeMembershipEntry(c_new)}};
  ASSERT_TRUE(node.AppendEntries(request).success);
  {
    const auto status = node.HandleMembershipStatus();
    const auto latest = DecodeConfigBlob(status.latest_config);
    const auto committed = DecodeConfigBlob(status.committed_config);
    const auto applied = DecodeConfigBlob(status.applied_config);
    EXPECT_FALSE(latest.joint);
    EXPECT_EQ(latest.revision, 3);
    EXPECT_EQ(latest.VoterIds(), (std::vector<int>{0, 2, 100}));
    EXPECT_TRUE(committed.joint);
    EXPECT_EQ(committed.revision, 2);
    EXPECT_TRUE(applied.joint);
    EXPECT_EQ(applied.revision, 2);
    EXPECT_TRUE(status.has_pending_config);
    ASSERT_EQ(state_machine.applied.size(), 1U);  // config 条目永远不会到达 state machine
    EXPECT_EQ(state_machine.applied[0].payload, "seed=1");
  }
  AppendEntriesRequest overwrite;
  overwrite.term = 2;
  overwrite.leader_id = 2;
  overwrite.prev_log_index = 2;
  overwrite.prev_log_term = 1;
  overwrite.leader_commit = 2;
  overwrite.entries = {WalEntry{2, 3, 2, "tail=3"}};
  ASSERT_TRUE(node.AppendEntries(overwrite).success);
  {
    const auto status = node.HandleMembershipStatus();
    const auto latest = DecodeConfigBlob(status.latest_config);
    const auto committed = DecodeConfigBlob(status.committed_config);
    const auto applied = DecodeConfigBlob(status.applied_config);
    EXPECT_TRUE(latest.joint);
    EXPECT_EQ(latest.revision, 2);
    EXPECT_TRUE(committed.joint);
    EXPECT_EQ(committed.revision, 2);
    EXPECT_TRUE(applied.joint);
    EXPECT_EQ(applied.revision, 2);
    EXPECT_TRUE(status.has_pending_config);  // 已提交 joint 再次等待其 C_new
    EXPECT_EQ(node.LogSize(), 3);
    ASSERT_EQ(state_machine.applied.size(), 1U);
  }
}

}  // namespace bustub::replication
