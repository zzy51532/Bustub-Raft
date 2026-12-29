//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_recovery_test.cpp
//
// WAL / snapshot 崩溃重启测试：持久化 promote + leader 故障切换、
// 恢复时自动补全缺少 C_new 的已提交 joint、pending C_new
// 恢复、安全覆盖未提交的 joint，以及 WAL 追加失败回滚。
//===----------------------------------------------------------------------===//

#include "membership_test_support.h"

#include <filesystem>
#include <string>
#include <vector>

#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/wal_log.h"

namespace bustub::replication {

namespace {

auto RecoveryTempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_membership_recovery_test" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  return dir.string();
}

auto RecoveryToVec(const std::string &text) -> std::vector<char> { return std::vector<char>(text.begin(), text.end()); }

auto RecoveryStableConfig() -> MembershipConfig {
  MembershipConfig config;
  config.revision = 1;
  for (int id = 0; id < 3; id++) {
    config.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 32000 + id}});
  }
  config.members.push_back(MembershipMember{100, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", 32100}});
  return NormalizeMembershipConfig(config);
}

auto RecoveryFiveVoters() -> MembershipConfig {
  MembershipConfig config;
  config.revision = 1;
  for (int id = 0; id < 5; id++) {
    config.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 31000 + id}});
  }
  return NormalizeMembershipConfig(config);
}

auto PersistentAllStable(PersistentCluster &cluster, const std::vector<int> &ids, int revision,
                         const std::vector<int> &voters, const std::vector<int> &learners) -> bool {
  for (const int id : ids) {
    if (!StatusIsStableSimpleWithMembers(cluster.Status(id), revision, voters, learners)) {
      return false;
    }
  }
  return true;
}

auto PersistentFindLeader(PersistentCluster &cluster, const std::vector<int> &ids) -> int {
  for (const int id : ids) {
    RaftNode *node = cluster.Node(id);
    if (node != nullptr && node->GetRole() == Role::LEADER) {
      return id;
    }
  }
  return -1;
}

class RecoveryEmptyWalStorage final : public WalStorage {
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

auto RecoveryVoterBootstrap(const std::vector<int> &ids, int base_port, int override_id, int override_port)
    -> RaftNode::MembershipBootstrap {
  RaftNode::MembershipBootstrap bootstrap;
  for (const int id : ids) {
    MembershipMember member;
    member.id = id;
    member.role = MemberRole::kVoter;
    member.endpoint.host = "127.0.0.1";
    member.endpoint.port = id == override_id ? override_port : base_port + id;
    bootstrap.members.push_back(std::move(member));
  }
  return bootstrap;
}

auto RecoveryWithBootstrap(SnapshotStore &store, int node_id, const RaftNode::MembershipBootstrap &bootstrap,
                           std::string *err, MembershipStatusReply *status) -> bool {
  RaftNode node;
  node.SetNodeId(node_id);
  node.EnableMembership(bootstrap, nullptr);
  KvStateMachine restored;
  StateMachineHost host(&restored);
  RecoveryEmptyWalStorage wal;
  SnapshotService service;
  service.SetStore(&store);
  node.Deps().wal_storage = &wal;
  node.Deps().state_machine_host = &host;
  node.Deps().snapshot_store = &store;
  node.Deps().snapshot_service = &service;
  if (!node.RecoverFromWal(err)) {
    return false;
  }
  if (status != nullptr) {
    *status = node.HandleMembershipStatus();
  }
  return true;
}

/** 竞态测试辅助：所有节点稳定在同一 revision 且核心成员符合预期。 */
auto PersistentRaceStableAt(PersistentCluster &cluster, const std::vector<int> &ids, const std::vector<int> &voters,
                            const std::vector<int> &learners, int *revision_out) -> bool {
  const MembershipConfig committed = DecodeConfigBlob(cluster.Status(ids.front()).committed_config);
  if (committed.Empty() || committed.joint || committed.VoterIds() != voters || committed.LearnerIds() != learners) {
    return false;
  }
  *revision_out = committed.revision;
  for (const int id : ids) {
    if (!StatusIsStableSimpleWithMembers(cluster.Status(id), *revision_out, voters, learners)) {
      return false;
    }
  }
  return true;
}

/** 崩溃所有节点、仅从磁盘重启，并验证恢复与最后一次 proposal。 */
auto PersistentRaceRestartAndVerify(PersistentCluster &cluster, const std::vector<int> &ids,
                                    const std::vector<int> &voters, const std::vector<int> &learners,
                                    int final_revision) -> bool {
  for (const int id : ids) {
    cluster.Crash(id);
  }
  for (const int id : ids) {
    if (!cluster.RestartNodeWithBootstrap(id, {}, true)) {
      std::fprintf(stderr, "node %d failed WAL/config recovery\n", id);
      return false;
    }
  }
  int leader_id = -1;
  const bool stable = WaitUntil(
      [&] {
        leader_id = PersistentFindLeader(cluster, ids);
        if (leader_id < 0 || !cluster.Node(leader_id)->CurrentTermCommitted()) {
          return false;
        }
        return PersistentAllStable(cluster, ids, final_revision, voters, learners);
      },
      15000);
  if (!stable) {
    return false;
  }
  const bool proposed = WaitUntil(
      [&] {
        RaftNode *current = cluster.Node(leader_id);
        return current != nullptr && current->Propose("after=config_race", 9).success;
      },
      8000);
  return proposed && WaitUntil([&] { return cluster.KvGet(leader_id, "after") == "config_race"; }, 5000);
}

/** config 追加竞态测试的后台 Propose 负载（限速以免 learner 跟不上）。 */
void PersistentRaceProposerLoop(PersistentCluster &cluster, int leader_id, int thread_id, std::atomic<bool> *stop,
                                std::atomic<int> *proposals) {
  int seq = 0;
  while (!stop->load()) {
    RaftNode *current = cluster.Node(leader_id);
    if (current != nullptr &&
        current->Propose("load" + std::to_string(thread_id) + "=" + std::to_string(seq), 0).success) {
      (*proposals)++;
    }
    seq++;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

}  // namespace

TEST(MembershipRaftTest, PersistentPromoteCrashRestartKeepsDataAndConfig) {
  PersistentCluster cluster("persistent_promote_crash");
  const auto members = FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  for (const int id : ids) {
    ASSERT_TRUE(cluster.AddNode(id, members));
  }
  cluster.StartAll();
  const auto find_leader = [&](const std::vector<int> &candidates, bool require_committed, RaftNode **out,
                               int *out_id) -> bool {
    for (const int id : candidates) {
      RaftNode *node = cluster.Node(id);
      if (node != nullptr && node->GetRole() == Role::LEADER && (!require_committed || node->CurrentTermCommitted())) {
        *out = node;
        *out_id = id;
        return true;
      }
    }
    return false;
  };
  RaftNode *leader = nullptr;
  int leader_id = -1;
  ASSERT_TRUE(WaitUntil([&] { return find_leader(ids, false, &leader, &leader_id); }, 10000));
  ASSERT_TRUE(WaitUntil(
      [&] { return find_leader(ids, false, &leader, &leader_id) && leader->Propose("seed=1", 1).success; }, 10000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto status = leader->HandleMembershipStatus();
        int caught = 0;
        for (const auto &peer : status.peers) {
          if ((peer.id == 100 || peer.id == 101) && peer.lag_entries == 0) {
            caught++;
          }
        }
        return caught == 2;
      },
      10000));

  MembershipChangeRequest promote;
  promote.op = kMembershipOpPromote;
  promote.node_ids = {100, 101};
  MembershipChangeReply change;
  for (int attempt = 0; attempt < 6; attempt++) {
    if (!find_leader(ids, false, &leader, &leader_id)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    change = leader->HandleMembershipChange(promote);
    if (change.success) {
      break;
    }
    if (!change.not_leader) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  ASSERT_TRUE(change.success) << change.error;
  ASSERT_TRUE(WaitUntil(
      [&] {
        for (const int id : ids) {
          if (!StatusIsStableSimple(cluster.Status(id), 3, {0, 1, 2, 100, 101})) {
            return false;
          }
        }
        return true;
      },
      12000));
  EXPECT_EQ(cluster.KvGet(leader_id, "seed"), "1");

  // 崩溃执行 promote 的 leader。其余四个已 promote 的
  // voter 必须选出新 leader 并继续处理写请求。
  cluster.Crash(leader_id);
  std::vector<int> survivors;
  for (const int id : ids) {
    if (id != leader_id) {
      survivors.push_back(id);
    }
  }
  RaftNode *new_leader = nullptr;
  int new_leader_id = -1;
  ASSERT_TRUE(WaitUntil([&] { return find_leader(survivors, true, &new_leader, &new_leader_id); }, 10000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Node(new_leader_id);
        return current != nullptr && current->GetRole() == Role::LEADER && current->Propose("after=crash", 2).success;
      },
      8000));
  EXPECT_EQ(cluster.KvGet(new_leader_id, "seed"), "1");
  EXPECT_EQ(cluster.KvGet(new_leader_id, "after"), "crash");

  // 从崩溃 leader 的 WAL/HardState 重启：它必须恢复 joint +
  // C_new 配置链、追上进度，并读到其宕机期间写入的数据。
  ASSERT_TRUE(cluster.RestartNode(leader_id, true));
  ASSERT_TRUE(WaitUntil(
      [&] {
        return StatusIsStableSimple(cluster.Status(leader_id), 3, {0, 1, 2, 100, 101}) &&
               cluster.KvGet(leader_id, "seed") == "1" && cluster.KvGet(leader_id, "after") == "crash";
      },
      12000));
  // 恢复后的节点跟随新 leader（无脑裂）并保持可读可写。
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Node(new_leader_id);
        return current != nullptr && current->GetRole() == Role::LEADER && current->Propose("after=restart", 3).success;
      },
      8000));
  ASSERT_TRUE(WaitUntil([&] { return cluster.KvGet(leader_id, "after") == "restart"; }, 8000));
  EXPECT_TRUE(StatusIsStableSimple(cluster.Status(leader_id), 3, {0, 1, 2, 100, 101}));
}

TEST(MembershipRaftTest, PersistentRecoveryAutoCompletesCommittedJointWithoutCNew) {
  PersistentCluster cluster("persistent_recover_joint_no_cnew");
  const auto members = FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  const auto stable = StableSimpleConfig(31000);
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 2, 1, &joint, &error)) << error;
  for (const int id : ids) {
    ASSERT_TRUE(cluster.AddNode(id, members));
  }
  // 每个节点的 WAL 都有 [normal@1, joint@2] 且 leader_commit=2（joint 已提交）
  // 但没有 C_new。重启会清空易失的 commit index：恢复必须
  // 从 WAL 尾部识别出 latest=joint，且新 leader 必须自动补全。
  for (const int id : ids) {
    ASSERT_TRUE(cluster.ScriptAppend(id, 0, 1, {"seed=1", EncodeMembershipEntry(joint)}, 2));
    cluster.Crash(id);
  }
  for (const int id : ids) {
    ASSERT_TRUE(cluster.RestartNode(id, true));
  }
  RaftNode *leader = nullptr;
  int leader_id = -1;
  const auto find_leader = [&]() -> bool {
    for (const int id : ids) {
      RaftNode *node = cluster.Node(id);
      if (node != nullptr && node->GetRole() == Role::LEADER) {
        leader = node;
        leader_id = id;
        return true;
      }
    }
    return false;
  };
  ASSERT_TRUE(WaitUntil([&] { return find_leader(); }, 10000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        for (const int id : ids) {
          if (!StatusIsStableSimple(cluster.Status(id), 3, {0, 1, 2, 100, 101})) {
            return false;
          }
        }
        return true;
      },
      12000));
  // [seed@1, joint@2, no-op@3, C_new@4]，另外可能因选举重试
  // 产生额外 no-op；稳定后的 revision 3 证明 C_new 只被追加了一次。
  EXPECT_GE(cluster.Status(leader_id).log_last_index, 4);
  ASSERT_TRUE(WaitUntil([&] { return cluster.KvGet(leader_id, "seed") == "1"; }, 5000));
  EXPECT_TRUE(cluster.Node(leader_id)->Propose("after=joint", 2).success);
}

TEST(MembershipRaftTest, PersistentRecoveryCommitsPendingCNewWithoutDuplicating) {
  PersistentCluster cluster("persistent_recover_pending_cnew");
  const auto members = FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  const auto stable = StableSimpleConfig(31000);
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 2, 1, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 3, 1, &c_new, &error)) << error;
  for (const int id : ids) {
    ASSERT_TRUE(cluster.AddNode(id, members));
  }
  // WAL = [seed@1, joint@2, C_new@3]，leader_commit=2（joint 已提交，C_new 未提交）。
  for (const int id : ids) {
    ASSERT_TRUE(
        cluster.ScriptAppend(id, 0, 1, {"seed=1", EncodeMembershipEntry(joint), EncodeMembershipEntry(c_new)}, 2));
    cluster.Crash(id);
  }
  for (const int id : ids) {
    ASSERT_TRUE(cluster.RestartNode(id, true));
  }
  int leader_id = -1;
  const auto find_leader = [&]() -> bool {
    for (const int id : ids) {
      RaftNode *node = cluster.Node(id);
      if (node != nullptr && node->GetRole() == Role::LEADER) {
        leader_id = id;
        return true;
      }
    }
    return false;
  };
  ASSERT_TRUE(WaitUntil([&] { return find_leader(); }, 10000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        for (const int id : ids) {
          if (!StatusIsStableSimple(cluster.Status(id), 3, {0, 1, 2, 100, 101})) {
            return false;
          }
        }
        return true;
      },
      12000));
  // 恢复必须识别出 pending 的 C_new（latest=C_new，committed=bootstrap），
  // 并通过新 leader 的 no-op 提交它：[seed@1, joint@2, C_new@3, no-op@4+]。
  // 并发选举重试带来的额外 no-op 无害；revision 3 是稳定的。
  EXPECT_GE(cluster.Status(leader_id).log_last_index, 4);
  ASSERT_TRUE(WaitUntil([&] { return cluster.KvGet(leader_id, "seed") == "1"; }, 5000));
  // 所有节点收敛期间，并发选举可能已经替换了 leader；
  // 因此在当前任一个 leader 上重试（与其他恢复测试一致），
  // 而不是固定使用收敛前的 leader_id。
  ASSERT_TRUE(WaitUntil(
      [&] {
        for (const int id : ids) {
          RaftNode *node = cluster.Node(id);
          if (node != nullptr && node->GetRole() == Role::LEADER && node->Propose("after=cnew", 2).success) {
            return true;
          }
        }
        return false;
      },
      5000));
}

TEST(MembershipRaftTest, PersistentRecoveryOverwritesUncommittedJointFromHigherTermLeader) {
  PersistentCluster cluster("persistent_overwrite_joint");
  const auto members = FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  const auto stable = StableSimpleConfig(31000);
  MembershipConfig joint;
  std::string error;
  ASSERT_TRUE(MakeJointConfig(stable, {100, 101}, 2, 5, &joint, &error)) << error;
  for (const int id : ids) {
    ASSERT_TRUE(cluster.AddNode(id, members, 5));
  }
  // 节点 1,2,100,101 只有已提交的 normal 条目；节点 0（旧
  // leader）的 WAL 中额外有一条 index 2 的未提交 joint。
  for (const int id : {1, 2, 100, 101}) {
    ASSERT_TRUE(cluster.ScriptAppend(id, 0, 5, {"seed=1"}, 1));
  }
  ASSERT_TRUE(cluster.ScriptAppend(0, 0, 5, {"seed=1", EncodeMembershipEntry(joint)}, 1));
  for (const int id : ids) {
    cluster.Crash(id);
  }
  // 在其他节点中选出一个不含 joint 条目的 leader（更高 term 6）。
  for (const int id : {1, 2, 100, 101}) {
    ASSERT_TRUE(cluster.RestartNode(id, true));
  }
  int leader_id = -1;
  ASSERT_TRUE(WaitUntil(
      [&] {
        for (const int id : {1, 2, 100, 101}) {
          RaftNode *node = cluster.Node(id);
          if (node != nullptr && node->GetRole() == Role::LEADER && node->CurrentTermCommitted()) {
            leader_id = id;
            return true;
          }
        }
        return false;
      },
      10000));
  EXPECT_TRUE(StatusIsStableSimple(cluster.Status(leader_id), 1, {0, 1, 2}));
  // 恢复旧 leader：不含 joint 条目的更高 term leader
  // 在 index 2 产生冲突并截断未提交的 joint，节点 0 回退
  // 到稳定的 simple config，同时保留已提交数据。
  ASSERT_TRUE(cluster.RestartNode(0, true));
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto status = cluster.Status(0);
        return StatusIsStableSimple(status, 1, {0, 1, 2}) && cluster.KvGet(0, "seed") == "1";
      },
      12000));
  const auto node0_latest = DecodeStatusConfig(cluster.Status(0).latest_config);
  EXPECT_FALSE(node0_latest.joint);
  EXPECT_EQ(node0_latest.VoterIds(), (std::vector<int>{0, 1, 2}));
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Node(leader_id);
        return current != nullptr && current->GetRole() == Role::LEADER && current->Propose("ok=1", 2).success;
      },
      8000));
  ASSERT_TRUE(WaitUntil([&] { return cluster.KvGet(0, "ok") == "1"; }, 8000));
}

TEST(MembershipRaftTest, ConfigEntryWalAppendFailureRollsBackMemoryConfig) {
  RaftNode node;
  node.SetNodeId(0);
  node.SetElectionTimeoutMs(60);
  node.SetHeartbeatMs(15);
  InMemoryRaftTransport transport;
  node.SetTransportLocked(&transport);
  FlakyWalStorage storage;
  std::string error;
  WalWriter writer(&storage);
  ASSERT_TRUE(writer.Start(&error)) << error;
  node.Deps().wal_storage = &storage;
  node.Deps().wal_writer = &writer;
  RaftNode::MembershipBootstrap bootstrap = BootstrapFor({0}, 31500);
  node.EnableMembership(bootstrap, nullptr);
  node.StartRaft();
  ASSERT_TRUE(WaitUntil([&] { return node.GetRole() == Role::LEADER; }, 3000));
  ASSERT_TRUE(WaitUntil([&] { return node.Propose("base=1", 1).success; }, 3000));

  const auto before = node.HandleMembershipStatus();
  const auto before_latest = DecodeStatusConfig(before.latest_config);
  ASSERT_EQ(before_latest.revision, 1);
  ASSERT_FALSE(before_latest.joint);

  // configuration 条目的 WAL 追加 / fsync 失败：追加 add-learner
  // config 并令 WAL 追加失败，验证内存中的 config / 日志被回滚。
  storage.SetFailAppend(true);
  MembershipChangeRequest add;
  add.op = kMembershipOpAddLearner;
  add.node_id = 100;
  add.host = "127.0.0.1";
  add.port = 31500 + 100;
  const auto failed = node.HandleMembershipChange(add);
  EXPECT_FALSE(failed.success);
  EXPECT_EQ(failed.error, "membership_log_append_failed");
  {
    const auto after = node.HandleMembershipStatus();
    const auto latest = DecodeStatusConfig(after.latest_config);
    const auto committed = DecodeStatusConfig(after.committed_config);
    const auto applied = DecodeStatusConfig(after.applied_config);
    EXPECT_EQ(latest.revision, 1);
    EXPECT_FALSE(latest.joint);
    EXPECT_FALSE(latest.IsMember(100));
    EXPECT_EQ(committed.revision, 1);
    EXPECT_EQ(applied.revision, 1);
    EXPECT_FALSE(after.has_pending_config);
    EXPECT_EQ(after.log_last_index, before.log_last_index);  // config 条目被截断
    EXPECT_EQ(after.role, static_cast<int>(Role::LEADER));
    EXPECT_EQ(after.term, before.term);
  }
  // WAL 持续失败时，已回滚的条目不会在任何 config 下提交，
  // 普通 propose 也会失败（没有持久化就没有 ACK）。
  EXPECT_FALSE(node.Propose("during=fail", 2).success);
  EXPECT_EQ(DecodeStatusConfig(node.HandleMembershipStatus().latest_config).revision, 1);

  // 恢复 WAL：重试 add-learner 成功，并在恢复后的稳定
  // simple config 下提交；旧的那次失败 revision 永不出现。
  storage.SetFailAppend(false);
  const auto retried = node.HandleMembershipChange(add);
  ASSERT_TRUE(retried.success) << retried.error;
  EXPECT_EQ(retried.revision, 2);
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto latest = DecodeStatusConfig(node.HandleMembershipStatus().latest_config);
        return latest.revision == 2 && latest.IsLearner(100);
      },
      3000));
  EXPECT_TRUE(WaitUntil([&] { return node.Propose("after=retry", 3).success; }, 3000));
  node.StopRaft();
  writer.Stop();
}

TEST(MembershipRaftTest, SnapshotWithoutConfigFencesInMembershipMode) {
  const auto dir = RecoveryTempDir("v2_without_config");
  SnapshotStore store(dir);
  KvStateMachine source;
  source.Apply(WalEntry{1, 1, 0, "persist=1"});
  std::vector<char> state;
  ASSERT_TRUE(source.Serialize(&state));
  std::string error;
  ASSERT_TRUE(store.Save(50, 4, state, &error)) << error;  // 旧版 v2 snapshot：不含 CONFIG

  RaftNode node;
  node.SetNodeId(0);
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = RecoveryStableConfig().members;
  node.EnableMembership(bootstrap, nullptr);
  KvStateMachine restored;
  StateMachineHost host(&restored);
  RecoveryEmptyWalStorage wal;
  SnapshotService service;
  service.SetStore(&store);
  node.Deps().wal_storage = &wal;
  node.Deps().state_machine_host = &host;
  node.Deps().snapshot_store = &store;
  node.Deps().snapshot_service = &service;
  EXPECT_FALSE(node.RecoverFromWal(&error));
  EXPECT_NE(error.find("snapshot_config_fence"), std::string::npos) << error;
  EXPECT_FALSE(node.RecoveryDiag().succeeded);
  EXPECT_FALSE(node.RecoveryDiag().failure_reason.empty());
}

TEST(MembershipRaftTest, RetiredSnapshotConfigRecoveryStaysRetired) {
  const auto dir = RecoveryTempDir("retired_snapshot");
  SnapshotStore store(dir);
  const auto stable = RecoveryStableConfig();
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {0}, {100}, 5, 3, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 6, 4, &c_new, &error)) << error;
  KvStateMachine source;
  source.Apply(WalEntry{1, 1, 0, "persist=retired"});
  std::vector<char> state;
  ASSERT_TRUE(source.Serialize(&state));
  ASSERT_TRUE(store.SaveWithConfig(50, 4, state, RecoveryToVec(EncodeMembershipConfig(c_new)), &error)) << error;

  RaftNode node;
  node.SetNodeId(0);  // 被 c_new 移除：voters {1,2,100}
  node.SetElectionTimeoutMs(60);
  node.SetHeartbeatMs(15);
  RaftNode::MembershipBootstrap bootstrap;  // 未显式指定 --peers：snapshot 中的 CONFIG 是权威来源
  node.EnableMembership(bootstrap, nullptr);
  KvStateMachine restored;
  StateMachineHost host(&restored);
  RecoveryEmptyWalStorage wal;
  SnapshotService service;
  service.SetStore(&store);
  node.Deps().wal_storage = &wal;
  node.Deps().state_machine_host = &host;
  node.Deps().snapshot_store = &store;
  node.Deps().snapshot_service = &service;
  ASSERT_TRUE(node.RecoverFromWal(&error)) << error;
  EXPECT_EQ(restored.Get("persist"), "retired");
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
  node.StartRaft();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(node.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(node.Term(), 0);
  RequestVoteRequest vote;
  vote.term = 8;
  vote.candidate_id = 1;
  vote.last_log_index = 50;
  vote.last_log_term = 4;
  EXPECT_FALSE(node.Vote(vote).granted);
  EXPECT_EQ(node.Term(), 0);
  AppendEntriesRequest append;
  append.term = 9;
  append.leader_id = 1;
  append.prev_log_index = 50;
  append.prev_log_term = 4;
  append.leader_commit = 50;
  EXPECT_FALSE(node.AppendEntries(append).success);
  EXPECT_EQ(node.Term(), 0);
  node.StopRaft();
  EXPECT_TRUE(node.IsRetired());
}

TEST(MembershipRaftTest, BootstrapConflictWithSnapshotConfigFences) {
  const auto dir = RecoveryTempDir("bootstrap_conflict_snapshot");
  SnapshotStore store(dir);
  const auto stable = RecoveryStableConfig();  // voters {0,1,2}，learner 100
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {0}, {100}, 5, 3, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 6, 4, &c_new, &error)) << error;
  KvStateMachine source;
  source.Apply(WalEntry{1, 1, 0, "persist=1"});
  std::vector<char> state;
  ASSERT_TRUE(source.Serialize(&state));
  ASSERT_TRUE(store.SaveWithConfig(50, 4, state, RecoveryToVec(EncodeMembershipConfig(c_new)), &error)) << error;
  // 原始 --peers 包含 voter 0，而恢复出的 CONFIG 已将其移除 -> FENCE。
  std::string first_error;
  ASSERT_FALSE(RecoveryWithBootstrap(store, 1, RecoveryVoterBootstrap({0, 1, 2}, 32000, -1, 0), &first_error, nullptr));
  EXPECT_NE(first_error.find("bootstrap_conflict"), std::string::npos) << first_error;
  // id 相同但保留的 voter 1 endpoint 不同 -> FENCE。
  std::string second_error;
  ASSERT_FALSE(
      RecoveryWithBootstrap(store, 1, RecoveryVoterBootstrap({1, 2}, 32000, 1, 32999), &second_error, nullptr));
  EXPECT_NE(second_error.find("bootstrap_conflict"), std::string::npos) << second_error;
  // 与恢复出的 voters 一致且为其子集的 bootstrap 会被接受。
  MembershipStatusReply status;
  std::string ok_error;
  ASSERT_TRUE(RecoveryWithBootstrap(store, 1, RecoveryVoterBootstrap({1, 2}, 32000, -1, 0), &ok_error, &status))
      << ok_error;
  EXPECT_FALSE(StatusIsRetired(status));
  EXPECT_EQ(DecodeConfigBlob(status.applied_config).revision, 3);
}

TEST(MembershipRaftTest, PersistentRecoveryLeaderSelfRemoveCNewPendingRetires) {
  PersistentCluster cluster("persistent_self_remove_cnew_pending");
  const auto stable = RecoveryStableConfig();  // voters {0,1,2}，learner 100
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeReplaceJointConfig(stable, {0}, {100}, 2, 1, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 3, 1, &c_new, &error)) << error;
  const std::vector<int> ids{0, 1, 2, 100};
  for (const int id : ids) {
    ASSERT_TRUE(cluster.AddNode(id, stable.members));
  }
  // 每个 WAL 都有 [seed@1, joint@2, C_new@3] 且 leader_commit=2：joint
  // 已提交，C_new 未提交，旧 leader 0 被 C_new 移除。
  for (const int id : ids) {
    ASSERT_TRUE(
        cluster.ScriptAppend(id, 0, 1, {"seed=1", EncodeMembershipEntry(joint), EncodeMembershipEntry(c_new)}, 2));
    cluster.Crash(id);
  }
  for (const int id : ids) {
    ASSERT_TRUE(cluster.RestartNode(id, true));
  }
  const std::vector<int> new_voters{1, 2, 100};
  const std::vector<int> no_learners;
  ASSERT_TRUE(WaitUntil([&] { return PersistentAllStable(cluster, new_voters, 3, new_voters, no_learners); }, 12000));
  int leader_id = -1;
  ASSERT_TRUE(WaitUntil(
      [&] {
        leader_id = PersistentFindLeader(cluster, new_voters);
        return leader_id >= 0 && cluster.Node(leader_id)->CurrentTermCommitted();
      },
      8000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Node(leader_id);
        return current != nullptr && current->Propose("after=cnew_pending", 2).success;
      },
      8000));
  ASSERT_TRUE(WaitUntil([&] { return cluster.KvGet(leader_id, "seed") == "1"; }, 5000));
  // 旧 leader 0 恢复出 latest=rev3（不含自身）并保持 retired，尽管
  // 易失的 committed/applied 基准仍指向 bootstrap config。
  EXPECT_TRUE(StatusIsRetired(cluster.Status(0)));
  EXPECT_TRUE(cluster.Node(0)->IsRetired());
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  EXPECT_EQ(cluster.Node(0)->GetRole(), Role::FOLLOWER);
  // 不带任何显式 bootstrap（等价于空 --peers）重启：WAL
  // config 链从空重放，仍然得到 latest=C_new 并保持 retired。
  cluster.Crash(0);
  ASSERT_TRUE(cluster.RestartNodeWithBootstrap(0, {}, true));
  EXPECT_TRUE(StatusIsRetired(cluster.Status(0)));
  EXPECT_TRUE(cluster.Node(0)->IsRetired());
  EXPECT_EQ(DecodeConfigBlob(cluster.Status(0).latest_config).revision, 3);
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  EXPECT_EQ(cluster.Node(0)->GetRole(), Role::FOLLOWER);
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Node(leader_id);
        return current != nullptr && current->Propose("after=retired_restart", 3).success;
      },
      8000));
}

TEST(MembershipRaftTest, PersistentRemoveJointRecoveryCompletesAndRetiredFollowerStaysOut) {
  PersistentCluster cluster("persistent_remove_joint");
  const auto stable = RecoveryFiveVoters();  // voters {0,1,2,3,4}
  MembershipConfig joint;
  MembershipConfig c_new;
  std::string error;
  ASSERT_TRUE(MakeRemoveConfig(stable, {3, 4}, 2, 1, &joint, &error)) << error;
  ASSERT_TRUE(MakeNewConfigFromJoint(joint, 3, 1, &c_new, &error)) << error;
  const std::vector<int> ids{0, 1, 2, 3, 4};
  for (const int id : ids) {
    ASSERT_TRUE(cluster.AddNode(id, stable.members));
  }
  // 节点 0..3 有 [seed, joint]（joint 已提交，C_new 未追加）；被移除的
  // follower 4 有 [seed, joint, C_new] 且 C_new 已提交，因此它观察到
  // 自身被移除，并在恢复时进入 retired。
  for (const int id : {0, 1, 2, 3}) {
    ASSERT_TRUE(cluster.ScriptAppend(id, 0, 1, {"seed=1", EncodeMembershipEntry(joint)}, 2));
  }
  ASSERT_TRUE(cluster.ScriptAppend(4, 0, 1, {"seed=1", EncodeMembershipEntry(joint), EncodeMembershipEntry(c_new)}, 3));
  for (const int id : ids) {
    cluster.Crash(id);
  }
  for (const int id : ids) {
    ASSERT_TRUE(cluster.RestartNode(id, true));
  }
  const std::vector<int> new_voters{0, 1, 2};
  const std::vector<int> no_learners;
  ASSERT_TRUE(WaitUntil([&] { return PersistentAllStable(cluster, new_voters, 3, new_voters, no_learners); }, 12000));
  int leader_id = -1;
  ASSERT_TRUE(WaitUntil(
      [&] {
        leader_id = PersistentFindLeader(cluster, new_voters);
        return leader_id >= 0 && cluster.Node(leader_id)->CurrentTermCommitted();
      },
      8000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        RaftNode *current = cluster.Node(leader_id);
        return current != nullptr && current->Propose("after=remove_recovery", 2).success;
      },
      8000));
  ASSERT_TRUE(WaitUntil([&] { return cluster.KvGet(leader_id, "seed") == "1"; }, 5000));
  EXPECT_TRUE(StatusIsRetired(cluster.Status(4)));
  EXPECT_TRUE(cluster.Node(4)->IsRetired());
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  EXPECT_EQ(cluster.Node(4)->GetRole(), Role::FOLLOWER);
  EXPECT_NE(cluster.Node(3)->GetRole(), Role::LEADER);
  EXPECT_EQ(cluster.Node(leader_id)->GetRole(), Role::LEADER);
  EXPECT_EQ(PersistentFindLeader(cluster, new_voters), leader_id);
  // 不带 bootstrap 重启节点 4 仍保持 retired。
  cluster.Crash(4);
  ASSERT_TRUE(cluster.RestartNodeWithBootstrap(4, {}, true));
  EXPECT_TRUE(StatusIsRetired(cluster.Status(4)));
  EXPECT_EQ(DecodeConfigBlob(cluster.Status(4).latest_config).revision, 3);
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  EXPECT_EQ(cluster.Node(4)->GetRole(), Role::FOLLOWER);
  // 冲突的 --peers bootstrap（缺少原始 voters 3/4）无法重放
  // 已记录的 joint 链 -> 恢复 FENCE（restart 返回 false）。
  cluster.Crash(leader_id);
  std::vector<MembershipMember> conflict_members;
  for (int id = 0; id < 3; id++) {
    conflict_members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", 31000 + id}});
  }
  EXPECT_FALSE(cluster.RestartNodeWithBootstrap(leader_id, conflict_members, true));
  EXPECT_EQ(cluster.Node(leader_id), nullptr);
}

// 回归测试 "config index/term does not match its log entry"
// 恢复竞态：membership candidate 过去在一次 latch 持有中构建，
// 随后释放 latch_ 并在追加时重新获取。并发的 Propose
// 可能在此期间抢占 candidate 的 index，留下一个内嵌 index/term
// 与日志位置不再匹配的 config payload。修复方案是在
// 同一次 latch 持有中构建 candidate、编码并追加（通过 log_append_latch_
// 与 Propose 定序）。本测试从多个线程持续轰炸 Propose，
// 同时添加 / 移除 learner 并 promote 100（joint + 自动 C_new），
// 然后从磁盘重启每个节点：恢复重放每个 config entry，
// 且必须在所有节点上成功，最终形成稳定的 4-voter 配置。
TEST(MembershipRaftTest, ConfigAppendUnderConcurrentProposeKeepsEntryPositions) {
  PersistentCluster cluster("persistent_config_append_race");
  const auto members = FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100};
  for (const int id : ids) {
    ASSERT_TRUE(cluster.AddNode(id, members));
  }
  cluster.StartAll();
  int leader_id = -1;
  ASSERT_TRUE(WaitUntil(
      [&] {
        leader_id = PersistentFindLeader(cluster, {0, 1, 2});
        return leader_id >= 0 && cluster.Node(leader_id)->CurrentTermCommitted();
      },
      10000));
  RaftNode *leader = cluster.Node(leader_id);
  ASSERT_NE(leader, nullptr);

  std::atomic<bool> stop{false};
  std::atomic<int> proposals{0};
  std::vector<std::thread> proposers;
  for (int thread_id = 0; thread_id < 2; thread_id++) {
    proposers.emplace_back(
        [&, thread_id] { PersistentRaceProposerLoop(cluster, leader_id, thread_id, &stop, &proposals); });
  }

  // 重复的 simple config 追加（add / remove learner 103）与 Propose 竞争。
  bool cycles_ok = true;
  std::string cycle_error;
  for (int cycle = 0; cycle < 5; cycle++) {
    MembershipChangeRequest add;
    add.op = kMembershipOpAddLearner;
    add.node_id = 103;
    add.host = "127.0.0.1";
    add.port = 31103;
    const MembershipChangeReply add_reply = leader->HandleMembershipChange(add);
    if (!add_reply.success) {
      cycles_ok = false;
      cycle_error = "add: " + add_reply.error;
      break;
    }
    MembershipChangeRequest remove;
    remove.op = kMembershipOpRemove;
    remove.node_ids = {103};
    remove.node_id = 103;
    const MembershipChangeReply remove_reply = leader->HandleMembershipChange(remove);
    if (!remove_reply.success) {
      cycles_ok = false;
      cycle_error = "remove: " + remove_reply.error;
      break;
    }
  }

  // 在负载下 promote 100：joint 追加 + 自动 C_new 追加都有竞态；
  // Propose 持续移动 LastIndex 时出现 not_caught_up 是预期内的，因此重试。
  MembershipChangeRequest promote;
  promote.op = kMembershipOpPromote;
  promote.node_ids = {100};
  promote.node_id = 100;
  MembershipChangeReply promote_reply;
  const bool promoted = WaitUntil(
      [&] {
        if (!cycles_ok) {
          return false;
        }
        RaftNode *current = cluster.Node(leader_id);
        if (current == nullptr) {
          return false;
        }
        promote_reply = current->HandleMembershipChange(promote);
        return promote_reply.success;
      },
      15000);
  stop.store(true);
  for (auto &thread : proposers) {
    thread.join();
  }
  ASSERT_TRUE(cycles_ok) << cycle_error;
  ASSERT_TRUE(promoted) << promote_reply.error;
  EXPECT_GT(proposals.load(), 0);

  const std::vector<int> voters{0, 1, 2, 100};
  const std::vector<int> learners{101};
  int final_revision = -1;
  ASSERT_TRUE(
      WaitUntil([&] { return PersistentRaceStableAt(cluster, ids, voters, learners, &final_revision); }, 15000));
  EXPECT_GE(final_revision, 13);

  // 崩溃所有节点并仅从磁盘重启：恢复必须重放整条
  // config 链（包括 joint + C_new），并接受每个条目的 index/term。
  ASSERT_TRUE(PersistentRaceRestartAndVerify(cluster, ids, voters, learners, final_revision));
}

TEST(MembershipRaftTest, FollowerConflictRewindAfterSnapshotBaseAdvances) {
  const auto dir = RecoveryTempDir("rewind_after_snapshot");
  const auto snap_dir = dir + "/snap";
  const auto wal_dir = dir + "/wal";
  SnapshotStore store(snap_dir);
  const MembershipConfig base_cfg = RecoveryStableConfig();
  KvStateMachine snap_kv;
  snap_kv.Apply(WalEntry{1, 0, 1, "s=1"});
  std::vector<char> snap_state;
  ASSERT_TRUE(snap_kv.Serialize(&snap_state));
  std::string error;
  ASSERT_TRUE(store.SaveWithConfig(10, 1, snap_state, RecoveryToVec(EncodeMembershipConfig(base_cfg)), &error))
      << error;
  {
    WalLog wal(wal_dir);
    ASSERT_TRUE(wal.Open(&error)) << error;
    wal.SetBaseIndex(10);
    ASSERT_TRUE(wal.Reset(&error)) << error;
    std::vector<WalEntry> entries;
    for (int i = 11; i <= 15; i++) {
      entries.push_back(WalEntry{1, 0, i, "v=" + std::to_string(i)});
    }
    ASSERT_TRUE(wal.AppendBatch(entries, &error)) << error;
  }
  WalLog wal(wal_dir);
  ASSERT_TRUE(wal.Open(&error)) << error;
  WalWriter writer(&wal);
  RaftNode node;
  node.SetNodeId(1);
  node.SetElectionTimeoutMs(100);
  node.Deps().wal_storage = &wal;
  node.Deps().wal_writer = &writer;
  node.Deps().snapshot_store = &store;
  SnapshotService service;
  service.SetStore(&store);
  node.Deps().snapshot_service = &service;
  KvStateMachine kv;
  StateMachineHost host(&kv);
  node.Deps().state_machine_host = &host;
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.members = base_cfg.members;
  bootstrap.explicit_bootstrap = true;
  node.EnableMembership(bootstrap, nullptr);
  ASSERT_TRUE(node.RecoverFromWal(&error)) << error;
  ASSERT_EQ(node.HandleMembershipStatus().log_last_index, 15);

  // 新 leader（term 2）在 index 13 冲突并截断 13..15。RewindTo
  // 接收的是 records-after-base（保留 11,12 共 2 条记录），不是绝对 index 12。
  AppendEntriesRequest request;
  request.term = 2;
  request.leader_id = 0;
  request.prev_log_index = 12;
  request.prev_log_term = 1;
  request.leader_commit = 12;
  request.entries = {WalEntry{2, 0, 13, "new=13"}};
  const AppendEntriesReply reply = node.AppendEntries(request);
  EXPECT_TRUE(reply.success) << "conflict rewind after snapshot base>0 must persist (persist_errors="
                             << node.PersistErrors() << ")";
  EXPECT_EQ(reply.match_index, 13);
  EXPECT_EQ(node.PersistErrors(), 0);
  EXPECT_EQ(node.HandleMembershipStatus().log_last_index, 13);
  writer.Stop();

  // 从磁盘恢复：snapshot base 10 + WAL 尾部 [11, 12, 13(term 2)]。
  WalLog wal_again(wal_dir);
  ASSERT_TRUE(wal_again.Open(&error)) << error;
  WalWriter writer_again(&wal_again);
  RaftNode recovered;
  recovered.SetNodeId(1);
  recovered.Deps().wal_storage = &wal_again;
  recovered.Deps().wal_writer = &writer_again;
  recovered.Deps().snapshot_store = &store;
  SnapshotService service_again;
  service_again.SetStore(&store);
  recovered.Deps().snapshot_service = &service_again;
  KvStateMachine kv_again;
  StateMachineHost host_again(&kv_again);
  recovered.Deps().state_machine_host = &host_again;
  recovered.EnableMembership(bootstrap, nullptr);
  ASSERT_TRUE(recovered.RecoverFromWal(&error)) << error;
  const MembershipStatusReply status = recovered.HandleMembershipStatus();
  EXPECT_EQ(status.log_last_index, 13);
  EXPECT_EQ(status.commit_index, 10);
  writer_again.Stop();
}

}  // namespace bustub::replication
