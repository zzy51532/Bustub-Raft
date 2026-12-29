//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_config_fence_test.cpp
//
// Identification: test/replica/membership_config_fence_test.cpp
//
// Fail-closed tests for membership config advancement: invalid committed/applied/
// latest config entries must fence the node, must not advance config scan
// watermarks past the bad entry, and must block later writes/reads/votes/
// elections/membership admin RPCs.
//
//===----------------------------------------------------------------------===//

#include "membership_test_support.h"

namespace bustub::replication {
namespace {

struct FenceFixture {
  explicit FenceFixture(const RaftNode::MembershipBootstrap &bootstrap) {
    node.SetNodeId(0);
    node.SetElectionTimeoutMs(60);
    node.SetHeartbeatMs(15);
    node.Deps().state_machine_host = &host;
    node.EnableMembership(bootstrap, nullptr);
  }

  RaftNode node;
  RecordingStateMachine state_machine;
  StateMachineHost host{&state_machine};
};

auto BootstrapMembers() -> RaftNode::MembershipBootstrap { return BootstrapFor({0, 1, 2}, 32100); }

auto MalformedConfigEntry() -> std::string {
  return std::string(kMembershipEntryPrefix.data(), kMembershipEntryPrefix.size()) + "garbage";
}

auto BootstrapConfigFrom(const RaftNode::MembershipBootstrap &bootstrap) -> MembershipConfig {
  MembershipConfig config;
  config.revision = 1;
  config.index = 0;
  config.term = 0;
  config.members = bootstrap.members;
  return NormalizeMembershipConfig(std::move(config));
}

/** Valid learner-only successor config; `index` is caller-controlled to build bad chains. */
auto AddLearnerConfigFrom(const RaftNode::MembershipBootstrap &bootstrap, int index, int term) -> MembershipConfig {
  MembershipConfig config = BootstrapConfigFrom(bootstrap);
  config.revision = 2;
  config.index = index;
  config.term = term;
  config.parent_revision = 1;
  config.parent_index = 0;
  config.members.push_back(
      MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 32400}});
  return NormalizeMembershipConfig(std::move(config));
}

auto MakeEntry(int term, int index, int lsn, std::string payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.index = index;
  entry.lsn = lsn;
  entry.payload = std::move(payload);
  return entry;
}

TEST(MembershipConfigFenceTest, NormalConfigCommitAndApplyDoNotFence) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  const auto next = AddLearnerConfigFrom(bootstrap, 1, 1);
  std::string error;
  ASSERT_TRUE(ValidateMembershipConfig(next, &error)) << error;

  AppendEntriesRequest request;
  request.term = 1;
  request.leader_id = 1;
  request.prev_log_index = 0;
  request.prev_log_term = 0;
  request.leader_commit = 1;
  request.entries.push_back(MakeEntry(1, 1, 1, EncodeMembershipEntry(next)));

  const auto reply = fixture.node.AppendEntries(request);
  EXPECT_TRUE(reply.success) << "term=" << reply.term;
  EXPECT_EQ(reply.term, 1);
  EXPECT_EQ(reply.match_index, 1);
  EXPECT_FALSE(fixture.node.MembershipFenced());
  EXPECT_FALSE(fixture.node.InstallFenced());
  EXPECT_TRUE(fixture.node.MembershipFenceReason().empty());
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 1);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 1);
  EXPECT_EQ(fixture.node.CommitIndex(), 1);
  EXPECT_EQ(fixture.node.LastApplied(), 1);

  const auto status = fixture.node.HandleMembershipStatus();
  EXPECT_TRUE(status.success);
  const MembershipConfig latest = DecodeConfig(status.latest_config);
  const MembershipConfig committed = DecodeConfig(status.committed_config);
  const MembershipConfig applied = DecodeConfig(status.applied_config);
  for (const auto *config : {&latest, &committed, &applied}) {
    EXPECT_EQ(config->revision, 2);
    EXPECT_EQ(config->index, 1);
    EXPECT_TRUE(config->IsLearner(100));
  }
  EXPECT_TRUE(fixture.state_machine.applied.empty());  // config entries never reach the state machine
}

TEST(MembershipConfigFenceTest, ApplyFencesBeforeApplyingEntriesPastInvalidConfig) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  const auto valid = AddLearnerConfigFrom(bootstrap, 1, 1);
  fixture.node.Log().Append(MakeEntry(1, 1, 1, EncodeMembershipEntry(valid)));
  fixture.node.Log().Append(MakeEntry(1, 2, 2, MalformedConfigEntry()));
  fixture.node.Log().Append(MakeEntry(1, 3, 3, "late-business-entry"));
  fixture.node.State().SetCurrentTerm(1);
  fixture.node.State().SetRole(Role::LEADER);
  fixture.node.State().SetLeaderId(0);
  fixture.node.SetCommitIndex(3);
  fixture.node.SetLastApplied(0);

  EXPECT_FALSE(fixture.node.ApplyCommitted());
  EXPECT_TRUE(fixture.node.MembershipFenced());
  EXPECT_TRUE(fixture.node.InstallFenced());
  const auto reason = fixture.node.MembershipFenceReason();
  EXPECT_NE(reason.find("applied config invalid at index 2"), std::string::npos) << reason;
  EXPECT_EQ(fixture.node.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(fixture.node.LeaderId(), -1);
  EXPECT_EQ(fixture.node.Term(), 1);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.LastApplied(), 0);
  EXPECT_TRUE(fixture.state_machine.applied.empty());  // index 3 must not be applied past the bad config

  const auto status = fixture.node.HandleMembershipStatus();
  EXPECT_FALSE(status.success);
  EXPECT_EQ(DecodeConfig(status.latest_config).revision, 1);
  EXPECT_EQ(DecodeConfig(status.committed_config).revision, 1);
  EXPECT_EQ(DecodeConfig(status.applied_config).revision, 1);

  const auto propose = fixture.node.Propose("blocked", 4);
  EXPECT_FALSE(propose.success);
  EXPECT_EQ(propose.index, -1);
  const auto query = fixture.node.Query(QueryRequest{});
  EXPECT_FALSE(query.success);
  EXPECT_EQ(query.read_index, -1);

  AppendEntriesRequest heartbeat;
  heartbeat.term = 1;
  heartbeat.leader_id = 1;
  heartbeat.prev_log_index = 3;
  heartbeat.prev_log_term = 1;
  heartbeat.leader_commit = 3;
  const auto appended = fixture.node.AppendEntries(heartbeat);
  EXPECT_FALSE(appended.success);
  EXPECT_EQ(appended.term, 1);
  EXPECT_FALSE(fixture.node.ApplyCommitted());

  RequestVoteRequest vote;
  vote.term = 9;
  vote.candidate_id = 1;
  vote.last_log_index = 3;
  vote.last_log_term = 1;
  const auto vote_reply = fixture.node.Vote(vote);
  EXPECT_FALSE(vote_reply.granted);
  EXPECT_EQ(vote_reply.term, 1);
  EXPECT_EQ(fixture.node.Term(), 1);

  MembershipChangeRequest change;
  change.op = kMembershipOpAddLearner;
  change.node_id = 101;
  change.host = "127.0.0.1";
  change.port = 32401;
  const auto change_reply = fixture.node.HandleMembershipChange(change);
  EXPECT_FALSE(change_reply.success);
  EXPECT_EQ(change_reply.error, "membership_config_fenced");
  const auto join_reply = fixture.node.HandleJoin(JoinRequest{});
  EXPECT_FALSE(join_reply.success);
  EXPECT_EQ(join_reply.error, "membership_config_fenced");
  EXPECT_EQ(fixture.node.LogSize(), 3);
  EXPECT_TRUE(fixture.state_machine.applied.empty());
}

TEST(MembershipConfigFenceTest, FencedNodeDoesNotCampaignInRaftLoop) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  fixture.node.Log().Append(MakeEntry(1, 1, 1, MalformedConfigEntry()));
  fixture.node.SetCommitIndex(1);
  fixture.node.SetLastApplied(0);
  ASSERT_FALSE(fixture.node.ApplyCommitted());
  ASSERT_TRUE(fixture.node.MembershipFenced());

  InMemoryRaftTransport transport;
  std::atomic<int> vote_requests{0};
  transport.vote_handler = [&vote_requests](int /*peer*/, const RequestVoteRequest &request,
                                            RequestVoteReply *reply) {
    vote_requests.fetch_add(1);
    reply->term = 0;
    reply->granted = false;
    return true;
  };
  fixture.node.SetTransportLocked(&transport);
  fixture.node.SetElectionTimeoutMs(15);
  fixture.node.SetHeartbeatMs(5);
  fixture.node.StartRaft();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  fixture.node.StopRaft();

  EXPECT_EQ(vote_requests.load(), 0);
  EXPECT_EQ(fixture.node.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(fixture.node.Term(), 0);
}

TEST(MembershipConfigFenceTest, ApplyFencesOnNonAdvancingConfigChain) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  // A structurally valid encoded config that claims index 2 while sitting at log index 1.
  const auto non_advancing = AddLearnerConfigFrom(bootstrap, 2, 1);
  fixture.node.Log().Append(MakeEntry(1, 1, 1, EncodeMembershipEntry(non_advancing)));
  fixture.node.SetCommitIndex(1);
  fixture.node.SetLastApplied(0);

  EXPECT_FALSE(fixture.node.ApplyCommitted());
  EXPECT_TRUE(fixture.node.MembershipFenced());
  const auto reason = fixture.node.MembershipFenceReason();
  EXPECT_NE(reason.find("applied config invalid at index 1"), std::string::npos) << reason;
  EXPECT_NE(reason.find("config index/term does not match its log entry"), std::string::npos) << reason;
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.LastApplied(), 0);
  EXPECT_TRUE(fixture.state_machine.applied.empty());
}

TEST(MembershipConfigFenceTest, ApplyValidatesExactTargetOnEachCall) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  const auto valid = AddLearnerConfigFrom(bootstrap, 1, 1);
  fixture.node.Log().Append(MakeEntry(1, 1, 1, EncodeMembershipEntry(valid)));
  fixture.node.Log().Append(MakeEntry(1, 2, 2, MalformedConfigEntry()));
  fixture.node.Log().Append(MakeEntry(1, 3, 3, "later-business-entry"));

  // First call is pinned to target=1: the uncommitted malformed config at index 2 must not
  // affect it, and it must not apply anything beyond target 1.
  fixture.node.SetCommitIndex(1);
  fixture.node.SetLastApplied(0);
  EXPECT_TRUE(fixture.node.ApplyCommitted());
  EXPECT_FALSE(fixture.node.MembershipFenced());
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 1);
  EXPECT_EQ(fixture.node.LastApplied(), 1);
  EXPECT_TRUE(fixture.state_machine.applied.empty());

  // Next call captures target=3 and validates the exact target before applying the business
  // entry at index 3: the newly committed malformed config at index 2 must fence it.
  fixture.node.SetCommitIndex(3);
  EXPECT_FALSE(fixture.node.ApplyCommitted());
  EXPECT_TRUE(fixture.node.MembershipFenced());
  const auto reason = fixture.node.MembershipFenceReason();
  EXPECT_NE(reason.find("applied config invalid at index 2"), std::string::npos) << reason;
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 1);
  EXPECT_EQ(fixture.node.LastApplied(), 1);
  EXPECT_TRUE(fixture.state_machine.applied.empty());
}

TEST(MembershipConfigFenceTest, CommitSyncFencesAndDoesNotAdvanceScanned) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  const auto valid = AddLearnerConfigFrom(bootstrap, 1, 1);
  fixture.node.Log().Append(MakeEntry(1, 1, 1, EncodeMembershipEntry(valid)));
  fixture.node.Log().Append(MakeEntry(1, 2, 2, MalformedConfigEntry()));
  fixture.node.Log().Append(MakeEntry(1, 3, 3, "plain-entry"));
  // Commit index is already past the valid prefix while the config scanner is still at 0.
  fixture.node.SetCommitIndex(2);

  AppendEntriesRequest heartbeat;
  heartbeat.term = 1;
  heartbeat.leader_id = 1;
  heartbeat.prev_log_index = 3;
  heartbeat.prev_log_term = 1;
  heartbeat.leader_commit = 3;
  const auto reply = fixture.node.AppendEntries(heartbeat);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.match_index, 0);
  EXPECT_EQ(reply.term, 1);
  EXPECT_TRUE(fixture.node.MembershipFenced());
  EXPECT_TRUE(fixture.node.InstallFenced());
  const auto reason = fixture.node.MembershipFenceReason();
  EXPECT_NE(reason.find("committed config invalid at index 2"), std::string::npos) << reason;
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.CommitIndex(), 3);

  const auto status = fixture.node.HandleMembershipStatus();
  EXPECT_FALSE(status.success);
  EXPECT_EQ(DecodeConfig(status.latest_config).revision, 1);
  EXPECT_EQ(DecodeConfig(status.committed_config).revision, 1);
  EXPECT_EQ(DecodeConfig(status.applied_config).revision, 1);
  EXPECT_TRUE(fixture.state_machine.applied.empty());
  const auto propose = fixture.node.Propose("after-fence", 4);
  EXPECT_FALSE(propose.success);
  EXPECT_EQ(fixture.node.LogSize(), 3);
}

TEST(MembershipConfigFenceTest, AppendEntriesFencesWhenLatestRebuildFails) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  fixture.node.Log().Append(MakeEntry(1, 1, 1, MalformedConfigEntry()));

  AppendEntriesRequest heartbeat;
  heartbeat.term = 1;
  heartbeat.leader_id = 1;
  heartbeat.prev_log_index = 1;
  heartbeat.prev_log_term = 1;
  heartbeat.leader_commit = 0;
  const auto reply = fixture.node.AppendEntries(heartbeat);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.term, 1);
  EXPECT_EQ(reply.match_index, 0);
  EXPECT_TRUE(fixture.node.MembershipFenced());
  EXPECT_NE(fixture.node.MembershipFenceReason().find("latest config invalid at index 1"), std::string::npos);
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 0);
  const auto status = fixture.node.HandleMembershipStatus();
  EXPECT_FALSE(status.success);
  EXPECT_EQ(DecodeConfig(status.latest_config).revision, 1);
  EXPECT_TRUE(fixture.state_machine.applied.empty());
}

TEST(MembershipConfigFenceTest, MembershipChangeFencesWhenConfigRebuildFails) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  fixture.node.Log().Append(MakeEntry(1, 1, 1, MalformedConfigEntry()));
  fixture.node.State().SetCurrentTerm(1);
  fixture.node.State().SetRole(Role::LEADER);
  fixture.node.State().SetLeaderId(0);

  MembershipChangeRequest request;
  request.op = kMembershipOpAddLearner;
  request.node_id = 100;
  request.host = "127.0.0.1";
  request.port = 32400;
  const auto reply = fixture.node.HandleMembershipChange(request);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.error, "membership_config_fenced");
  EXPECT_TRUE(fixture.node.MembershipFenced());
  EXPECT_NE(fixture.node.MembershipFenceReason().find("latest config invalid at index 1"), std::string::npos);
  EXPECT_EQ(fixture.node.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 0);
}

TEST(MembershipConfigFenceTest, V1InstallSnapshotValidConfigSucceeds) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  const auto next = AddLearnerConfigFrom(bootstrap, 1, 1);

  SnapshotRequest request;
  request.last_index = 1;
  request.last_term = 1;
  request.entries.push_back(MakeEntry(1, 1, 1, EncodeMembershipEntry(next)));
  const auto reply = fixture.node.InstallSnapshot(request);
  EXPECT_TRUE(reply.success);
  EXPECT_FALSE(fixture.node.MembershipFenced());
  EXPECT_FALSE(fixture.node.InstallFenced());
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 1);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 1);
  EXPECT_EQ(fixture.node.CommitIndex(), 1);
  EXPECT_EQ(fixture.node.LastApplied(), 1);
  const auto status = fixture.node.HandleMembershipStatus();
  EXPECT_TRUE(status.success);
  EXPECT_EQ(DecodeConfig(status.latest_config).revision, 2);
  EXPECT_EQ(DecodeConfig(status.committed_config).revision, 2);
  EXPECT_EQ(DecodeConfig(status.applied_config).revision, 2);
  EXPECT_TRUE(DecodeConfig(status.applied_config).IsLearner(100));
  EXPECT_TRUE(fixture.state_machine.applied.empty());
}

TEST(MembershipConfigFenceTest, V1InstallSnapshotInvalidConfigFailsWithoutSuccess) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);

  SnapshotRequest request;
  request.last_index = 1;
  request.last_term = 1;
  request.entries.push_back(MakeEntry(1, 1, 1, MalformedConfigEntry()));
  const auto reply = fixture.node.InstallSnapshot(request);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.term, 0);
  EXPECT_TRUE(fixture.node.MembershipFenced());
  EXPECT_TRUE(fixture.node.InstallFenced());
  const auto reason = fixture.node.MembershipFenceReason();
  EXPECT_NE(reason.find("v1 snapshot config invalid at index 1"), std::string::npos) << reason;
  EXPECT_FALSE(fixture.node.HandleMembershipStatus().success);
  EXPECT_EQ(fixture.node.CommitIndex(), 1);
  EXPECT_EQ(fixture.node.LastApplied(), 0);
  EXPECT_TRUE(fixture.state_machine.applied.empty());

  // A fenced node rejects any subsequent snapshot/apply/propose attempt.
  EXPECT_FALSE(fixture.node.InstallSnapshot(request).success);
  EXPECT_FALSE(fixture.node.ApplyCommitted());
  EXPECT_FALSE(fixture.node.Propose("blocked", 2).success);
}

}  // namespace
}  // namespace bustub::replication
