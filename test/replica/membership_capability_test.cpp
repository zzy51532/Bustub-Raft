//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_capability_test.cpp
//
// M4 capability negotiation / gate tests:
//   - append-only capability block round-trip + legacy (block-less) decode;
//   - pure evaluation: legacy binary, unsupported protocol, missing feature bits,
//     snapshot envelope version;
//   - node-level fail-closed gate: a legacy JoinRequest and an unreachable /
//     membership-disabled promote target are rejected BEFORE any config entry is
//     appended (latest/committed/applied revision and log stay unchanged).
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "../../src/replication/wire_codec_internal.h"
#include "gtest/gtest.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/membership.h"
#include "replication/membership_capability.h"
#include "replication/membership_messages.h"
#include "replication/raft_node.h"
#include "replication/tcp_transport.h"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace bustub::replication {
namespace {

auto CapProcessId() -> int {
#if defined(_WIN32)
  return _getpid();
#else
  return static_cast<int>(getpid());
#endif
}

auto CapWaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return predicate();
}

auto CapPickClosedPort(int slot) -> int {
  const int base = 33000 + (CapProcessId() % 60) * 40 + slot * 10;
  for (int port = base; port < base + 10; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      probe.Stop();
      return port;
    }
  }
  return 0;
}

auto EncodeStatusBytes(const MembershipStatusReply &reply) -> std::vector<char> {
  tcp_internal::ByteWriter writer;
  tcp_internal::EncodeMembershipStatusReply(reply, &writer);
  return writer.Data();
}

auto EncodeJoinRequestBytes(const JoinRequest &request) -> std::vector<char> {
  tcp_internal::ByteWriter writer;
  tcp_internal::EncodeJoinRequest(request, &writer);
  return writer.Data();
}

auto EncodeJoinReplyBytes(const JoinReply &reply) -> std::vector<char> {
  tcp_internal::ByteWriter writer;
  tcp_internal::EncodeJoinReply(reply, &writer);
  return writer.Data();
}

auto DecodeStatusBytes(const std::vector<char> &bytes, MembershipStatusReply *reply) -> bool {
  return tcp_internal::DecodeMembershipStatusReply(bytes, reply);
}

auto DecodeConfigBlob(const std::vector<char> &blob, MembershipConfig *config) -> bool {
  if (blob.empty()) {
    return false;
  }
  std::string error;
  return DecodeMembershipConfig(std::string(blob.begin(), blob.end()), config, &error);
}

/** Minimal single-node membership RaftNode that elects itself leader (no peers, real DynamicTcpTransport). */
class SingleVoterLeader {
 public:
  SingleVoterLeader(int port, std::unique_ptr<DynamicTcpTransport> transport) : transport_(std::move(transport)) {
    node_.SetNodeId(0);
    node_.SetElectionTimeoutMs(60);
    node_.SetHeartbeatMs(15);
    {
      std::scoped_lock lock(node_.Latch());
      node_.SetTransportLocked(transport_.get());
    }
    RaftNode::MembershipBootstrap bootstrap;
    bootstrap.advertise_host = "127.0.0.1";
    bootstrap.advertise_port = port;
    bootstrap.explicit_bootstrap = true;
    bootstrap.members.push_back(MembershipMember{0, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", port}});
    node_.EnableMembership(bootstrap, transport_.get());
    node_.StartRaft();
  }
  ~SingleVoterLeader() { node_.StopRaft(); }
  SingleVoterLeader(const SingleVoterLeader &) = delete;
  auto operator=(const SingleVoterLeader &) -> SingleVoterLeader & = delete;

  auto Ready() -> bool {
    return CapWaitUntil([&] { return node_.GetRole() == Role::LEADER && node_.CurrentTermCommitted(); }, 5000);
  }
  auto Node() -> RaftNode * { return &node_; }

 private:
  RaftNode node_;
  std::unique_ptr<DynamicTcpTransport> transport_;
};

}  // namespace

TEST(MembershipCapabilityTest, MessagesRoundTripAndLegacyDecode) {
  MembershipStatusReply status;
  status.term = 7;
  status.success = true;
  status.node_id = 2;
  status.role = 0;
  status.leader_id = 1;
  status.leader_host = "127.0.0.1";
  status.leader_port = 31001;
  status.membership_enabled = true;
  status.has_pending_config = true;
  status.pending_index = 9;
  status.pending_term = 7;
  status.log_last_index = 10;
  status.commit_index = 9;
  status.last_applied = 9;
  status.snapshot_index = 4;
  status.snapshot_unavailable_total = 3;
  status.snapshot_unavailable_reason = "peer=100: no CONFIG";
  PeerProgress peer;
  peer.id = 100;
  peer.role = 1;
  peer.host = "127.0.0.1";
  peer.port = 31003;
  peer.match_index = 8;
  peer.next_index = 9;
  peer.lag_entries = 2;
  peer.last_ack_seconds = 0.125;
  status.peers.push_back(peer);
  status.protocol_version = kMembershipProtocolVersion;
  status.min_protocol_version = kMembershipProtocolVersionMin;
  status.max_protocol_version = kMembershipProtocolVersionMax;
  status.capabilities = kMembershipCapabilitiesCurrent;
  status.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  status.retired = true;
  status.joiner = false;

  MembershipStatusReply decoded;
  ASSERT_TRUE(DecodeStatusBytes(EncodeStatusBytes(status), &decoded));
  EXPECT_EQ(decoded.protocol_version, status.protocol_version);
  EXPECT_EQ(decoded.min_protocol_version, status.min_protocol_version);
  EXPECT_EQ(decoded.max_protocol_version, status.max_protocol_version);
  EXPECT_EQ(decoded.capabilities, status.capabilities);
  EXPECT_EQ(decoded.snapshot_envelope_version, status.snapshot_envelope_version);
  EXPECT_TRUE(decoded.retired);
  EXPECT_FALSE(decoded.joiner);
  ASSERT_EQ(decoded.peers.size(), 1U);
  EXPECT_EQ(decoded.peers[0].id, 100);
  EXPECT_EQ(decoded.peers[0].lag_entries, 2);
  EXPECT_DOUBLE_EQ(decoded.peers[0].last_ack_seconds, 0.125);
  EXPECT_EQ(decoded.pending_index, 9);
  EXPECT_EQ(decoded.snapshot_unavailable_total, 3U);

  // Legacy status reply: protocol_version == 0 => encoder omits the capability block.
  MembershipStatusReply legacy_status;
  legacy_status.term = 3;
  legacy_status.success = true;
  legacy_status.node_id = 1;
  legacy_status.membership_enabled = true;
  MembershipStatusReply legacy_decoded;
  legacy_decoded.protocol_version = 99;  // must be overwritten by decode defaults
  ASSERT_TRUE(DecodeStatusBytes(EncodeStatusBytes(legacy_status), &legacy_decoded));
  EXPECT_EQ(legacy_decoded.protocol_version, 0U);
  EXPECT_EQ(legacy_decoded.capabilities, 0U);
  EXPECT_EQ(legacy_decoded.snapshot_envelope_version, 0U);
  EXPECT_FALSE(legacy_decoded.retired);
  EXPECT_EQ(legacy_decoded.term, 3);
  std::string error;
  EXPECT_FALSE(EvaluateStatusCapability(legacy_decoded, "voter 1", kMembershipCapabilitiesCurrent, &error));
  EXPECT_NE(error.find("membership_capability_unavailable"), std::string::npos) << error;
  EXPECT_NE(error.find("legacy"), std::string::npos) << error;
  EXPECT_TRUE(EvaluateStatusCapability(decoded, "voter 2", kMembershipCapabilitiesCurrent, &error)) << error;
}

TEST(MembershipCapabilityTest, JoinMessagesRoundTripAndLegacyAnnouncement) {
  std::string error;
  // JoinRequest: legacy (no announcement) vs new announcement.
  JoinRequest join;
  join.term = 2;
  join.node_id = 101;
  join.host = "127.0.0.1";
  join.port = 31004;
  JoinRequest legacy_join = join;
  legacy_join.protocol_version = 0;
  JoinRequest legacy_join_decoded;
  legacy_join_decoded.protocol_version = 42;
  ASSERT_TRUE(tcp_internal::DecodeJoinRequest(EncodeJoinRequestBytes(legacy_join), &legacy_join_decoded));
  EXPECT_EQ(legacy_join_decoded.node_id, 101);
  EXPECT_EQ(legacy_join_decoded.protocol_version, 0U);
  EXPECT_FALSE(EvaluateJoinRequestCapability(legacy_join_decoded, "joiner 101", &error));
  EXPECT_NE(error.find("membership_capability_unavailable"), std::string::npos) << error;

  join.protocol_version = kMembershipProtocolVersion;
  join.capabilities = kMembershipCapabilitiesCurrent;
  join.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  JoinRequest join_decoded;
  ASSERT_TRUE(tcp_internal::DecodeJoinRequest(EncodeJoinRequestBytes(join), &join_decoded));
  EXPECT_EQ(join_decoded.protocol_version, kMembershipProtocolVersion);
  EXPECT_EQ(join_decoded.capabilities, kMembershipCapabilitiesCurrent);
  EXPECT_EQ(join_decoded.snapshot_envelope_version, kMembershipSnapshotEnvelopeVersion);
  EXPECT_TRUE(EvaluateJoinRequestCapability(join_decoded, "joiner 101", &error)) << error;

  // JoinReply: new reply carries the block; legacy reply omits it.
  JoinReply reply;
  reply.term = 2;
  reply.success = true;
  reply.revision = 3;
  reply.config_index = 5;
  reply.protocol_version = kMembershipProtocolVersion;
  reply.min_protocol_version = kMembershipProtocolVersionMin;
  reply.max_protocol_version = kMembershipProtocolVersionMax;
  reply.capabilities = kMembershipCapabilitiesCurrent;
  reply.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  JoinReply reply_decoded;
  ASSERT_TRUE(tcp_internal::DecodeJoinReply(EncodeJoinReplyBytes(reply), &reply_decoded));
  EXPECT_TRUE(reply_decoded.success);
  EXPECT_EQ(reply_decoded.revision, 3);
  EXPECT_EQ(reply_decoded.protocol_version, kMembershipProtocolVersion);
  EXPECT_EQ(reply_decoded.capabilities, kMembershipCapabilitiesCurrent);
  JoinReply legacy_reply;
  legacy_reply.term = 2;
  legacy_reply.success = true;
  JoinReply legacy_reply_decoded;
  legacy_reply_decoded.protocol_version = 77;
  ASSERT_TRUE(tcp_internal::DecodeJoinReply(EncodeJoinReplyBytes(legacy_reply), &legacy_reply_decoded));
  EXPECT_EQ(legacy_reply_decoded.protocol_version, 0U);
  EXPECT_EQ(legacy_reply_decoded.capabilities, 0U);
}

TEST(MembershipCapabilityTest, EvaluationRejectsLegacyVersionBitsAndSnapshot) {
  std::string error;
  const std::string who = "voter 1";
  EXPECT_TRUE(EvaluatePeerCapability(kMembershipProtocolVersion, kMembershipProtocolVersionMin,
                                     kMembershipProtocolVersionMax, kMembershipCapabilitiesCurrent,
                                     kMembershipSnapshotEnvelopeVersion, who, kMembershipCapabilitiesCurrent, &error))
      << error;
  EXPECT_TRUE(error.empty());

  EXPECT_FALSE(EvaluatePeerCapability(0, 0, 0, 0, 0, who, kMembershipCapabilitiesCurrent, &error));
  EXPECT_NE(error.find("membership_capability_unavailable"), std::string::npos) << error;
  EXPECT_NE(error.find("legacy"), std::string::npos) << error;

  EXPECT_FALSE(EvaluatePeerCapability(99, 99, 99, kMembershipCapabilitiesCurrent, kMembershipSnapshotEnvelopeVersion,
                                      who, kMembershipCapabilitiesCurrent, &error));
  EXPECT_NE(error.find("unsupported_version"), std::string::npos) << error;

  const std::uint32_t without_joint = kMembershipCapabilitiesCurrent & ~kMembershipCapJoint;
  EXPECT_FALSE(EvaluatePeerCapability(kMembershipProtocolVersion, kMembershipProtocolVersionMin,
                                      kMembershipProtocolVersionMax, without_joint, kMembershipSnapshotEnvelopeVersion,
                                      who, kMembershipCapabilitiesCurrent, &error));
  EXPECT_NE(error.find("membership_capability_unavailable"), std::string::npos) << error;
  EXPECT_NE(error.find("joint"), std::string::npos) << error;

  EXPECT_FALSE(EvaluatePeerCapability(kMembershipProtocolVersion, kMembershipProtocolVersionMin,
                                      kMembershipProtocolVersionMax, kMembershipCapabilitiesCurrent, 0, who,
                                      kMembershipCapabilitiesCurrent, &error));
  EXPECT_NE(error.find("snapshot_envelope_version"), std::string::npos) << error;

  // Per-operation required feature masks (fail-closed: anything that can create a
  // joint config or retire a node requires the full M4 feature set).
  const std::uint32_t add_mask = RequiredCapabilitiesForOp(kMembershipOpAddLearner);
  EXPECT_NE(add_mask & kMembershipCapConfig, 0U);
  EXPECT_NE(add_mask & kMembershipCapSnapshotConfig, 0U);
  EXPECT_EQ(add_mask & kMembershipCapJoint, 0U);
  const std::uint32_t promote_mask = RequiredCapabilitiesForOp(kMembershipOpPromote);
  EXPECT_NE(promote_mask & kMembershipCapJoint, 0U);
  EXPECT_EQ(RequiredCapabilitiesForOp(kMembershipOpRemove), kMembershipCapabilitiesCurrent);
  EXPECT_EQ(RequiredCapabilitiesForOp(kMembershipOpReplace), kMembershipCapabilitiesCurrent);
  EXPECT_EQ(RequiredJoinerCapabilities(), kMembershipCapabilitiesCurrent);
  EXPECT_NE(DescribeMembershipCapabilities(kMembershipCapabilitiesCurrent).find("retired"), std::string::npos);

  // A joiner missing one bit or announcing an old envelope version is rejected.
  JoinRequest join;
  join.node_id = 100;
  join.protocol_version = kMembershipProtocolVersion;
  join.capabilities = kMembershipCapabilitiesCurrent;
  join.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  EXPECT_TRUE(EvaluateJoinRequestCapability(join, "joiner 100", &error)) << error;
  join.capabilities &= ~kMembershipCapSnapshotConfig;
  EXPECT_FALSE(EvaluateJoinRequestCapability(join, "joiner 100", &error));
  EXPECT_NE(error.find("snapshot_config"), std::string::npos) << error;
  join.capabilities = kMembershipCapabilitiesCurrent;
  join.snapshot_envelope_version = 0;
  EXPECT_FALSE(EvaluateJoinRequestCapability(join, "joiner 100", &error));
  EXPECT_NE(error.find("snapshot_envelope_version"), std::string::npos) << error;
  join.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  join.protocol_version = 9;
  EXPECT_FALSE(EvaluateJoinRequestCapability(join, "joiner 100", &error));
  EXPECT_NE(error.find("unsupported_version"), std::string::npos) << error;
}

TEST(MembershipCapabilityTest, LegacyJoinAndUnreachablePromoteAppendNoConfigEntry) {
  const int self_port = CapPickClosedPort(0);
  const int unreachable_port = CapPickClosedPort(1);
  const int static_peer_port = CapPickClosedPort(2);
  ASSERT_GT(self_port, 0);
  ASSERT_GT(unreachable_port, 0);
  ASSERT_GT(static_peer_port, 0);

  auto transport = std::make_unique<DynamicTcpTransport>(0);
  SingleVoterLeader leader(self_port, std::move(transport));
  ASSERT_TRUE(leader.Ready());
  RaftNode *node = leader.Node();

  const int log_before = node->LogSize();
  // 1) A legacy JoinRequest (no capability announcement) must be rejected with no config entry.
  JoinRequest legacy_join;
  legacy_join.node_id = 1;
  legacy_join.host = "127.0.0.1";
  legacy_join.port = unreachable_port;
  const JoinReply legacy_reply = node->HandleJoin(legacy_join);
  EXPECT_FALSE(legacy_reply.success);
  EXPECT_NE(legacy_reply.error.find("membership_capability_unavailable"), std::string::npos) << legacy_reply.error;
  MembershipStatusReply status = node->HandleMembershipStatus();
  MembershipConfig latest;
  ASSERT_TRUE(DecodeConfigBlob(status.latest_config, &latest));
  EXPECT_EQ(latest.revision, 1);
  EXPECT_EQ(latest.members.size(), 1U);
  EXPECT_EQ(node->LogSize(), log_before);
  EXPECT_GE(status.protocol_version, kMembershipProtocolVersion);
  EXPECT_EQ(status.snapshot_envelope_version, kMembershipSnapshotEnvelopeVersion);

  // 2) A capable JoinRequest is accepted as a learner (single-voter quorum commits it).
  JoinRequest good_join = legacy_join;
  good_join.protocol_version = kMembershipProtocolVersion;
  good_join.capabilities = kMembershipCapabilitiesCurrent;
  good_join.snapshot_envelope_version = kMembershipSnapshotEnvelopeVersion;
  const JoinReply good_reply = node->HandleJoin(good_join);
  EXPECT_TRUE(good_reply.success) << good_reply.error;
  EXPECT_EQ(good_reply.revision, 2);
  EXPECT_EQ(good_reply.protocol_version, kMembershipProtocolVersion);
  status = node->HandleMembershipStatus();
  ASSERT_TRUE(DecodeConfigBlob(status.latest_config, &latest));
  EXPECT_EQ(latest.revision, 2);
  EXPECT_TRUE(latest.IsLearner(1));
  const int rev2_index = latest.index;
  const int log_rev2 = node->LogSize();

  // 3) Promoting the unreachable learner fails the capability gate BEFORE the catch-up
  //    gate and appends nothing: error is capability, revision/index/log are unchanged.
  MembershipChangeRequest promote;
  promote.op = kMembershipOpPromote;
  promote.node_ids = {1};
  promote.node_id = 1;
  MembershipChangeReply promote_reply = node->HandleMembershipChange(promote);
  EXPECT_FALSE(promote_reply.success);
  EXPECT_NE(promote_reply.error.find("membership_capability_unavailable"), std::string::npos) << promote_reply.error;
  EXPECT_NE(promote_reply.error.find("learner 1"), std::string::npos) << promote_reply.error;
  status = node->HandleMembershipStatus();
  MembershipConfig after_promote;
  ASSERT_TRUE(DecodeConfigBlob(status.latest_config, &after_promote));
  EXPECT_EQ(after_promote.revision, 2);
  EXPECT_EQ(after_promote.index, rev2_index);
  EXPECT_FALSE(after_promote.joint);
  EXPECT_EQ(node->LogSize(), log_rev2);

  // 4) A running static-mode ReplicaServer answers MembershipStatus but reports
  //    membership disabled: it cannot be promoted as a voter either (real socket RPC).
  ReplicaServer static_peer{2, static_peer_port};
  ASSERT_TRUE(static_peer.Start());
  MembershipChangeRequest add_static;
  add_static.op = kMembershipOpAddLearner;
  add_static.node_id = 2;
  add_static.host = "127.0.0.1";
  add_static.port = static_peer_port;
  const MembershipChangeReply add_static_reply = node->HandleMembershipChange(add_static);
  ASSERT_TRUE(add_static_reply.success) << add_static_reply.error;
  status = node->HandleMembershipStatus();
  ASSERT_TRUE(DecodeConfigBlob(status.latest_config, &after_promote));
  const int rev3_index = after_promote.index;
  const int log_rev3 = node->LogSize();
  MembershipChangeRequest promote_static;
  promote_static.op = kMembershipOpPromote;
  promote_static.node_ids = {2};
  promote_static.node_id = 2;
  const MembershipChangeReply static_reply = node->HandleMembershipChange(promote_static);
  EXPECT_FALSE(static_reply.success);
  EXPECT_NE(static_reply.error.find("membership_capability_unavailable"), std::string::npos) << static_reply.error;
  EXPECT_NE(static_reply.error.find("learner 2"), std::string::npos) << static_reply.error;
  status = node->HandleMembershipStatus();
  MembershipConfig unchanged;
  ASSERT_TRUE(DecodeConfigBlob(status.latest_config, &unchanged));
  EXPECT_EQ(unchanged.revision, 3);
  EXPECT_EQ(unchanged.index, rev3_index);
  EXPECT_FALSE(unchanged.joint);
  EXPECT_EQ(node->LogSize(), log_rev3);
  static_peer.Shutdown();
}

}  // namespace bustub::replication
