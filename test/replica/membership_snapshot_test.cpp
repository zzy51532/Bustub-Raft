//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_snapshot_test.cpp
//
// M1 snapshot tests: config-carrying snapshot envelope, chunked install with
// retransmit/resume, CONFIG semantic install, rejection of raw streams in
// membership mode, legacy static snapshot path unchanged, CONFIG recovery.
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/crc32.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/membership.h"
#include "replication/membership_messages.h"
#include "replication/raft_messages.h"
#include "replication/raft_node.h"
#include "replication/snapshot_envelope.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_storage.h"

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_membership_snapshot_test" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  return dir.string();
}

auto ToVec(const std::string &text) -> std::vector<char> { return std::vector<char>(text.begin(), text.end()); }

auto MemberConfig() -> std::string {
  MembershipConfig config;
  config.revision = 1;
  config.members.push_back(MembershipMember{0, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 32000}});
  config.members.push_back(MembershipMember{1, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 32001}});
  config.members.push_back(MembershipMember{2, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 32002}});
  MembershipConfig next = config;
  next.revision = 2;
  next.index = 5;
  next.term = 2;
  next.parent_revision = 1;
  next.parent_index = 0;
  next.members.push_back(MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 32100}});
  return EncodeMembershipConfig(NormalizeMembershipConfig(next));
}

class EmptyWalStorage final : public WalStorage {
 public:
  auto Append(const WalEntry &, std::string *) -> bool override { return true; }
  auto AppendBatch(const std::vector<WalEntry> &, std::string *) -> bool override { return true; }
  auto Recover(std::vector<WalEntry> *entries, std::string *) -> bool override {
    entries->clear();
    return true;
  }
  auto RewindTo(std::size_t, std::string *) -> bool override { return true; }
  auto Reset(std::string *) -> bool override { return true; }
  auto SizeBytes() const -> std::uint64_t override { return 0; }
  auto RecordCount() const -> std::size_t override { return 0; }
  auto FsyncCount() const -> std::uint64_t override { return 0; }
};

/** receiver 的 SnapshotService 上下文（捕获本地状态，生命周期由调用方保证）。 */
struct Receiver {
  std::string dir;
  KvStateMachine kv;
  StateMachineHost host{&kv};
  SnapshotStore store;
  SnapshotService service;
  int current_term{3};
  int last_log_index{0};
  int adopt_calls{0};
  int legacy_install_calls{0};
  bool installed{false};
  int installed_index{0};
  std::string installed_config;
  SnapshotContext context;

  explicit Receiver(const std::string &name) : dir(TempDir(name)), store(dir) {
    context.current_term = [this] { return current_term; };
    context.node_id = [] { return 1; };
    context.peer_count = [] { return 2; };
    context.last_log_index = [this] { return last_log_index; };
    context.adopt_leader = [this](int term, int leader) {
      adopt_calls++;
      (void)leader;
      if (term < current_term) {
        return false;
      }
      current_term = term;
      return true;
    };
    context.install_base_with_config = [this](int index, int, const std::string &config) {
      installed = true;
      installed_index = index;
      installed_config = config;
      last_log_index = index;
      return true;
    };
    context.install_base = [this](int, int) {
      legacy_install_calls++;
      return false;
    };
    context.membership_enabled = [] { return true; };
    service.SetStore(&store);
    service.SetHost(&host);
    service.SetContext(context);
  }
};

}  // namespace

TEST(MembershipSnapshotTest, ChunkedEnvelopeInstallWithRetransmitAndConfig) {
  const std::string config_bytes = MemberConfig();
  const std::string big(200000, 'z');
  KvStateMachine sender_kv;
  sender_kv.Apply(WalEntry{2, 0, 1, "snap=yes"});
  sender_kv.Apply(WalEntry{2, 0, 2, "blob=" + big});
  StateMachineHost sender_host(&sender_kv);
  const auto sender_dir = TempDir("sender");
  SnapshotStore sender_store(sender_dir);
  SnapshotService sender;
  InMemoryRaftTransport transport;
  Receiver receiver("receiver");
  int dropped = 0;
  transport.snapshot_handler = [&](int, const SnapshotChunkRequest &request, SnapshotChunkReply *reply) {
    if (request.offset == 65536 && dropped == 0) {
      dropped++;
      reply->term = 3;
      reply->success = false;
      reply->installed = false;
      reply->next_offset = request.offset;  // leader 从同一 offset 重传
      return true;
    }
    *reply = receiver.service.InstallChunk(request);
    return true;
  };
  SnapshotContext context;
  context.last_applied = [] { return 30; };
  context.term_at = [](int) { return 2; };
  context.base_index = [] { return 0; };
  context.compact_raft_log = [](int) { return true; };
  context.compact_wal = [](int) { return true; };
  context.current_term = [] { return 3; };
  context.node_id = [] { return 0; };
  context.peer_count = [] { return 2; };
  context.membership_enabled = [] { return true; };
  context.applied_config = [&config_bytes] { return ToVec(config_bytes); };
  sender.SetStore(&sender_store);
  sender.SetHost(&sender_host);
  sender.SetTransport(&transport);
  sender.SetContext(context);
  ASSERT_EQ(sender.TakeSnapshot(), 30);
  const auto manifest = (std::filesystem::path(sender_dir) / "snap-30" / "MANIFEST").string();
  ASSERT_TRUE(std::filesystem::exists(manifest));
  ASSERT_TRUE(sender.SendToPeer(1));
  EXPECT_EQ(dropped, 1);
  EXPECT_EQ(receiver.adopt_calls, 1);
  EXPECT_TRUE(receiver.installed);
  EXPECT_EQ(receiver.installed_index, 30);
  EXPECT_EQ(receiver.installed_config, config_bytes);
  EXPECT_EQ(receiver.kv.Get("snap"), "yes");
  EXPECT_EQ(receiver.kv.Get("blob"), big);
  int index = 0;
  int term = 0;
  std::vector<char> state;
  std::vector<char> config;
  bool has_config = false;
  std::string error;
  ASSERT_TRUE(receiver.store.LoadWithConfig(&index, &term, &state, &config, &has_config, &error)) << error;
  EXPECT_EQ(index, 30);
  EXPECT_EQ(term, 2);
  EXPECT_TRUE(has_config);
  EXPECT_EQ(std::string(config.begin(), config.end()), config_bytes);
}

TEST(MembershipSnapshotTest, MembershipReceiverRejectsRawStreamAndStaticPathStillWorks) {
  const std::string state(1000, 'q');
  // 成员模式 receiver：不带 envelope 的旧式流必须被拒绝，且 store/状态机不变。
  Receiver receiver("raw_rejected");
  SnapshotChunkRequest request;
  request.term = 3;
  request.leader_id = 0;
  request.last_index = 40;
  request.last_term = 2;
  request.total_bytes = state.size();
  request.offset = 0;
  request.data.assign(state.begin(), state.end());
  request.chunk_crc = Crc32(request.data.data(), request.data.size());
  const auto rejected = receiver.service.InstallChunk(request);
  EXPECT_FALSE(rejected.success);
  EXPECT_FALSE(receiver.installed);
  EXPECT_EQ(receiver.last_log_index, 0);
  EXPECT_EQ(receiver.store.LatestIndex(), 0);

  // 静态路径（membership_enabled=false）：sender 仍只发 raw state.bin，旧 receiver 照常安装。
  KvStateMachine static_kv;
  static_kv.Apply(WalEntry{2, 0, 1, "plain=ok"});
  StateMachineHost static_host(&static_kv);
  const auto sender_dir = TempDir("static_sender");
  SnapshotStore static_store(sender_dir);
  SnapshotService static_sender;
  InMemoryRaftTransport transport;
  KvStateMachine receiver_kv;
  StateMachineHost receiver_host(&receiver_kv);
  const auto receiver_dir = TempDir("static_receiver");
  SnapshotStore receiver_store(receiver_dir);
  SnapshotService receiver_service;
  int installed_index = 0;
  SnapshotContext receiver_context;
  receiver_context.current_term = [] { return 1; };
  receiver_context.node_id = [] { return 1; };
  receiver_context.peer_count = [] { return 2; };
  receiver_context.last_log_index = [&installed_index] { return installed_index; };
  receiver_context.adopt_leader = [](int, int) { return true; };
  receiver_context.install_base = [&](int index, int) {
    installed_index = index;
    return true;
  };
  receiver_context.membership_enabled = [] { return false; };
  receiver_service.SetStore(&receiver_store);
  receiver_service.SetHost(&receiver_host);
  receiver_service.SetContext(receiver_context);
  transport.snapshot_handler = [&](int, const SnapshotChunkRequest &chunk, SnapshotChunkReply *reply) {
    *reply = receiver_service.InstallChunk(chunk);
    return true;
  };
  SnapshotContext sender_context;
  sender_context.last_applied = [] { return 12; };
  sender_context.term_at = [](int) { return 1; };
  sender_context.base_index = [] { return 0; };
  sender_context.current_term = [] { return 1; };
  sender_context.node_id = [] { return 0; };
  sender_context.peer_count = [] { return 2; };
  sender_context.membership_enabled = [] { return false; };
  static_sender.SetStore(&static_store);
  static_sender.SetHost(&static_host);
  static_sender.SetTransport(&transport);
  static_sender.SetContext(sender_context);
  ASSERT_EQ(static_sender.TakeSnapshot(), 12);
  ASSERT_TRUE(static_sender.SendToPeer(1));
  EXPECT_EQ(installed_index, 12);
  EXPECT_EQ(receiver_kv.Get("plain"), "ok");
  int index = 0;
  int term = 0;
  std::vector<char> state_out;
  std::vector<char> config_out;
  bool has_config = true;
  std::string error;
  ASSERT_TRUE(receiver_store.LoadWithConfig(&index, &term, &state_out, &config_out, &has_config, &error)) << error;
  EXPECT_FALSE(has_config);
  EXPECT_EQ(index, 12);
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(receiver_dir) / "snap-12" / "CONFIG"));
}

TEST(MembershipSnapshotTest, ConfigRecoveredFromSnapshotAfterRestart) {
  const auto dir = TempDir("recover");
  SnapshotStore store(dir);
  const std::string config_bytes = MemberConfig();
  KvStateMachine source_kv;
  source_kv.Apply(WalEntry{4, 0, 7, "persist=via_snapshot"});
  std::vector<char> state;
  ASSERT_TRUE(source_kv.Serialize(&state));
  std::string error;
  ASSERT_TRUE(store.SaveWithConfig(50, 4, state, ToVec(config_bytes), &error)) << error;

  RaftNode node;
  node.SetNodeId(1);
  RaftNode::MembershipBootstrap bootstrap;
  for (int id = 0; id < 3; id++) {
    bootstrap.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 32000 + id}});
  }
  node.EnableMembership(bootstrap, nullptr);
  EmptyWalStorage wal;
  KvStateMachine restored_kv;
  StateMachineHost host(&restored_kv);
  node.Deps().wal_storage = &wal;
  node.Deps().state_machine_host = &host;
  node.Deps().snapshot_store = &store;
  SnapshotService service;
  service.SetStore(&store);
  node.Deps().snapshot_service = &service;
  ASSERT_TRUE(node.RecoverFromWal(&error)) << error;
  EXPECT_EQ(restored_kv.Get("persist"), "via_snapshot");
  const auto status = node.HandleMembershipStatus();
  MembershipConfig latest;
  MembershipConfig committed;
  MembershipConfig applied;
  ASSERT_TRUE(
      DecodeMembershipConfig(std::string(status.latest_config.begin(), status.latest_config.end()), &latest, &error))
      << error;
  ASSERT_TRUE(DecodeMembershipConfig(std::string(status.committed_config.begin(), status.committed_config.end()),
                                     &committed, &error))
      << error;
  ASSERT_TRUE(
      DecodeMembershipConfig(std::string(status.applied_config.begin(), status.applied_config.end()), &applied, &error))
      << error;
  EXPECT_EQ(latest.revision, 2);
  EXPECT_EQ(committed.revision, 2);
  EXPECT_EQ(applied.revision, 2);
  EXPECT_TRUE(applied.IsLearner(100));
  EXPECT_EQ(status.snapshot_index, 50);
}

namespace {

/** WalStorage double that returns a fixed tail after the snapshot base (index 50). */
class TailWalStorage final : public WalStorage {
 public:
  explicit TailWalStorage(std::vector<WalEntry> tail) : tail_(std::move(tail)) {}
  auto Append(const WalEntry &, std::string *) -> bool override { return true; }
  auto AppendBatch(const std::vector<WalEntry> &, std::string *) -> bool override { return true; }
  auto Recover(std::vector<WalEntry> *entries, std::string *) -> bool override {
    *entries = tail_;
    return true;
  }
  auto RewindTo(std::size_t, std::string *) -> bool override { return true; }
  auto Reset(std::string *) -> bool override { return true; }
  auto SizeBytes() const -> std::uint64_t override { return 0; }
  auto RecordCount() const -> std::size_t override { return tail_.size(); }
  auto FsyncCount() const -> std::uint64_t override { return 0; }

 private:
  std::vector<WalEntry> tail_;
};

auto SnapshotStableConfig() -> MembershipConfig {
  MembershipConfig config;
  config.revision = 1;
  config.index = 0;
  config.term = 0;
  for (int id = 0; id < 3; id++) {
    config.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 32000 + id}});
  }
  for (const int id : {100, 101}) {
    config.members.push_back(MembershipMember{id, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 32100 + id}});
  }
  return NormalizeMembershipConfig(config);
}

auto DecodeStatusConfigForTest(const std::vector<char> &blob) -> MembershipConfig {
  MembershipConfig config;
  std::string error;
  const std::string bytes(blob.begin(), blob.end());
  (void)DecodeMembershipConfig(bytes, &config, &error);
  return config;
}

}  // namespace

TEST(MembershipSnapshotTest, JointConfigSnapshotRecoveryRecognizesPendingCNew) {
  const auto dir = TempDir("joint_recover_pending_cnew");
  SnapshotStore store(dir);
  const auto stable = SnapshotStableConfig();
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100}, 5, 3, &joint, &error)) << error;
  ASSERT_TRUE(joint.joint);
  ASSERT_EQ(joint.next_voters, (std::vector<int>{0, 1, 2, 100}));
  ASSERT_EQ(joint.next_learners, (std::vector<int>{101}));
  // C_new is the next log entry after the snapshot base (50) and references joint(rev2/index5).
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 51, 4, &c_new, &error)) << error;
  const std::string joint_bytes = EncodeMembershipConfig(joint);
  const std::string c_new_bytes = EncodeMembershipConfig(c_new);

  // Save a snapshot carrying the JOINT config (revision 2, index 5) at base 50.
  KvStateMachine source_kv;
  source_kv.Apply(WalEntry{4, 0, 7, "persist=joint_snapshot"});
  std::vector<char> state;
  ASSERT_TRUE(source_kv.Serialize(&state));
  ASSERT_TRUE(store.SaveWithConfig(50, 4, state, ToVec(joint_bytes), &error)) << error;
  {
    int index = 0;
    int term = 0;
    std::vector<char> loaded_state;
    std::vector<char> loaded_config;
    bool has_config = false;
    ASSERT_TRUE(store.LoadWithConfig(&index, &term, &loaded_state, &loaded_config, &has_config, &error)) << error;
    EXPECT_EQ(index, 50);
    EXPECT_TRUE(has_config);
    EXPECT_EQ(std::string(loaded_config.begin(), loaded_config.end()), joint_bytes);
    MembershipConfig decoded;
    ASSERT_TRUE(DecodeMembershipConfig(std::string(loaded_config.begin(), loaded_config.end()), &decoded, &error))
        << error;
    EXPECT_TRUE(decoded.joint);
    EXPECT_EQ(decoded.revision, 2);
    EXPECT_EQ(decoded.next_voters, joint.next_voters);
    EXPECT_EQ(decoded.next_learners, joint.next_learners);
  }

  // WAL tail has the uncommitted C_new entry at index 51 (term 4).
  WalEntry tail_entry;
  tail_entry.index = 51;
  tail_entry.term = 4;
  tail_entry.lsn = 51;
  tail_entry.payload = EncodeMembershipEntry(c_new);
  TailWalStorage wal({tail_entry});
  RaftNode node;
  node.SetNodeId(1);
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = stable.members;
  node.EnableMembership(bootstrap, nullptr);
  KvStateMachine restored_kv;
  StateMachineHost host(&restored_kv);
  node.Deps().wal_storage = &wal;
  node.Deps().state_machine_host = &host;
  node.Deps().snapshot_store = &store;
  ASSERT_TRUE(node.RecoverFromWal(&error)) << error;
  EXPECT_EQ(restored_kv.Get("persist"), "joint_snapshot");
  const auto status = node.HandleMembershipStatus();
  const auto latest = DecodeStatusConfigForTest(status.latest_config);
  const auto committed = DecodeStatusConfigForTest(status.committed_config);
  const auto applied = DecodeStatusConfigForTest(status.applied_config);
  EXPECT_FALSE(latest.joint);
  EXPECT_EQ(latest.revision, 3);
  EXPECT_EQ(latest.VoterIds(), (std::vector<int>{0, 1, 2, 100}));
  EXPECT_EQ(latest.LearnerIds(), (std::vector<int>{101}));
  EXPECT_TRUE(committed.joint);
  EXPECT_EQ(committed.revision, 2);
  EXPECT_EQ(committed.next_voters, joint.next_voters);
  EXPECT_TRUE(applied.joint);
  EXPECT_EQ(applied.revision, 2);
  EXPECT_TRUE(status.has_pending_config);
  (void)c_new_bytes;
}

TEST(MembershipSnapshotTest, JointSnapshotRecoveryFencesMismatchedCNew) {
  const auto dir = TempDir("joint_recover_mismatch");
  SnapshotStore store(dir);
  const auto stable = SnapshotStableConfig();
  MembershipConfig joint;
  MembershipConfig full_joint;
  MembershipConfig wrong_c_new;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100}, 5, 3, &joint, &error)) << error;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 5, 3, &full_joint, &error)) << error;
  // Same revision/parent fields as the correct C_new, but completes a different
  // joint new core -> must be rejected as a parent/core mismatch (FENCE).
  ASSERT_TRUE(MakeNewConfigFromJoint(full_joint, 51, 4, &wrong_c_new, &error)) << error;
  KvStateMachine source_kv;
  source_kv.Apply(WalEntry{4, 0, 7, "persist=joint_snapshot"});
  std::vector<char> state;
  ASSERT_TRUE(source_kv.Serialize(&state));
  ASSERT_TRUE(store.SaveWithConfig(50, 4, state, ToVec(EncodeMembershipConfig(joint)), &error)) << error;
  WalEntry tail_entry;
  tail_entry.index = 51;
  tail_entry.term = 4;
  tail_entry.lsn = 51;
  tail_entry.payload = EncodeMembershipEntry(wrong_c_new);
  TailWalStorage wal({tail_entry});
  RaftNode node;
  node.SetNodeId(1);
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = stable.members;
  node.EnableMembership(bootstrap, nullptr);
  KvStateMachine restored_kv;
  StateMachineHost host(&restored_kv);
  node.Deps().wal_storage = &wal;
  node.Deps().state_machine_host = &host;
  node.Deps().snapshot_store = &store;
  EXPECT_FALSE(node.RecoverFromWal(&error));
  EXPECT_NE(error.find("membership_fence"), std::string::npos) << error;
  const auto diag = node.RecoveryDiag();
  EXPECT_FALSE(diag.succeeded);
  EXPECT_FALSE(diag.failure_reason.empty());
}

}  // namespace bustub::replication
