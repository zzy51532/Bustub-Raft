//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_config_fence_test.cpp
//
// Identification: test/replica/membership_config_fence_test.cpp
//
// membership config 推进的 fail-closed 测试：无效的 committed/applied/
// latest config entry 必须 fence 节点，且不得把 config 扫描水位
// 推进越过坏条目，并必须阻断后续的写 / 读 / 投票 /
// 选举 / membership 管理 RPC。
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

/** 合法的仅含 learner 的后继 config；`index` 由调用方控制以构造坏链。 */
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
  EXPECT_TRUE(fixture.state_machine.applied.empty());  // config entry 永远不会到达 state machine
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
  EXPECT_TRUE(fixture.state_machine.applied.empty());  // 坏 config 之后的 index 3 不得被应用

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
  // 结构上合法的编码 config：声称 index 为 2，实际位于日志 index 1。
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

  // 第一次调用固定 target=1：index 2 处未提交的畸形 config 不得影响它，
  // 且它不得应用 target 1 之后的任何条目。
  fixture.node.SetCommitIndex(1);
  fixture.node.SetLastApplied(0);
  EXPECT_TRUE(fixture.node.ApplyCommitted());
  EXPECT_FALSE(fixture.node.MembershipFenced());
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 1);
  EXPECT_EQ(fixture.node.LastApplied(), 1);
  EXPECT_TRUE(fixture.state_machine.applied.empty());

  // 下一次调用捕获 target=3，并在应用 index 3 的业务条目之前校验准确的目标：
  // index 2 处新提交的畸形 config 必须将其 fence。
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
  // commit index 已越过合法前缀，而 config 扫描器仍停在 0。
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
  const auto status = fixture.node.HandleMembershipStatus();
  EXPECT_FALSE(status.success);
  EXPECT_EQ(DecodeConfig(status.latest_config).revision, 1);
  EXPECT_EQ(fixture.node.CommitIndex(), 0);
  EXPECT_EQ(fixture.node.Log().BaseIndex(), 0);
  EXPECT_EQ(fixture.node.Log().LastIndex(), 0);
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.LastApplied(), 0);
  EXPECT_TRUE(fixture.state_machine.applied.empty());

  // 已 fence 的节点拒绝后续任何 snapshot/apply/propose 尝试。
  EXPECT_FALSE(fixture.node.InstallSnapshot(request).success);
  EXPECT_FALSE(fixture.node.ApplyCommitted());
  EXPECT_FALSE(fixture.node.Propose("blocked", 2).success);
}

TEST(MembershipConfigFenceTest, V1InstallSnapshotInvalidSecondConfigDoesNotPartiallyApply) {
  const auto bootstrap = BootstrapMembers();
  FenceFixture fixture(bootstrap);
  const auto first = AddLearnerConfigFrom(bootstrap, 1, 1);

  SnapshotRequest request;
  request.last_index = 2;
  request.last_term = 1;
  request.entries.push_back(MakeEntry(1, 1, 1, EncodeMembershipEntry(first)));
  request.entries.push_back(MakeEntry(1, 2, 2, MalformedConfigEntry()));
  const auto reply = fixture.node.InstallSnapshot(request);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.term, 0);
  EXPECT_TRUE(fixture.node.MembershipFenced());
  EXPECT_NE(fixture.node.MembershipFenceReason().find("v1 snapshot config invalid at index 2"), std::string::npos);
  // 前缀中第一条是合法配置：失败后仍不得把它写入三态配置，也不得推进 log/commit/scanned。
  const auto status = fixture.node.HandleMembershipStatus();
  EXPECT_FALSE(status.success);
  const MembershipConfig latest = DecodeConfig(status.latest_config);
  const MembershipConfig committed = DecodeConfig(status.committed_config);
  const MembershipConfig applied = DecodeConfig(status.applied_config);
  for (const auto *config : {&latest, &committed, &applied}) {
    EXPECT_EQ(config->revision, 1);
    EXPECT_FALSE(config->IsLearner(100));
  }
  EXPECT_EQ(fixture.node.CommitIndex(), 0);
  EXPECT_EQ(fixture.node.Log().BaseIndex(), 0);
  EXPECT_EQ(fixture.node.Log().LastIndex(), 0);
  EXPECT_EQ(fixture.node.CommittedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.AppliedConfigScanned(), 0);
  EXPECT_EQ(fixture.node.LastApplied(), 0);
  EXPECT_TRUE(fixture.state_machine.applied.empty());
}

}  // namespace
}  // namespace bustub::replication
