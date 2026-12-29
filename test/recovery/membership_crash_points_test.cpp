//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_crash_points_test.cpp
//
// Identification: test/recovery/membership_crash_points_test.cpp
//
// M5：membership 配置变更 / joint→C_new / 自移除 / CONFIG 快照安装的 6 个真崩点
// （M-1…M-6）。每个点用 CrashHarness fork+exec 同一测试二进制、在探针处 `_exit(9)`
// （跳过析构/close/flush，等价 kill -9），父进程用同一工作目录恢复并按恢复语义断言。
//
// | 点  | 探针（生产默认 nullptr，零行为变化）                  | 崩溃后磁盘状态 / 恢复期望                    |
// |-----|-------------------------------------------------------|----------------------------------------------|
// | M-1 | before_config_wal_append（log 已 Append、WAL 未 fsync）| 配置条目不在 WAL：旧 simple 配置，可重试成功 |
// | M-2 | follower_after_config_fsync（joint 条目已落盘未回包） | latest 可为 joint，committed 仍为旧 simple   |
// | M-3 | leader_joint_committed_before_c_new（joint 已提交）   | 重启后自动补 C_new，最终稳定 5 voter simple  |
// | M-4 | leader_c_new_appended_before_commit（C_new 已 fsync） | latest=C_new pending；重启安全提交/覆盖    |
// | M-5 | SnapshotTestStage::kInstallConfigPublished            | 重启从快照 CONFIG+state 恢复，不半配置       |
// | M-6 | leader_c_new_committed_before_retire（自移除已提交）  | 重启保持 retired，不以旧配置服务/不竞选      |
//
// 平台：POSIX 真崩；Windows 上真崩用例 GTEST_SKIP 并登记（与 crash_points_test 一致）。
//
//===----------------------------------------------------------------------===//

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>  // NOLINT
#include <tuple>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

#include "../replica/membership_test_support.h"
#include "../support/crash_harness.h"
#include "../support/crash_point.h"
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

namespace bustub::replica::test {

namespace {

using replication::InMemoryRaftTransport;
using replication::KvStateMachine;
using replication::MembershipChangeReply;
using replication::MembershipChangeRequest;
using replication::MembershipConfig;
using replication::MembershipStatusReply;
using replication::PersistentCluster;
using replication::RaftNode;
using replication::Role;
using replication::SnapshotChunkReply;
using replication::SnapshotChunkRequest;
using replication::SnapshotContext;
using replication::SnapshotService;
using replication::SnapshotStore;
using replication::SnapshotTestStage;
using replication::StateMachineHost;
using replication::WalEntry;
using replication::WalStorage;

constexpr const char *kMChildScenarioEnv = "BUSTUB_MCRASH_SCENARIO";
constexpr const char *kMChildDirEnv = "BUSTUB_MCRASH_DIR";
constexpr const char *kMChildFilter = "MembershipCrashPointsTest.ChildCrashWorkload";
constexpr const char *kMWindowsSkipNote =
    "Windows：真崩用例需要 POSIX fork/exec harness（M-1…M-6 为 POSIX 真崩，Windows 登记 SKIP）";

auto GetEnv(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

void ReportMiss(const std::string &scenario) {
  FAIL() << "崩溃点未命中：scenario=" << scenario << " BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv);
  std::abort();
}

// 探针：test 侧回调 → crash_point::Hit（只有 env 选中的点才真崩）。
void HookConfigBeforeWalAppend(int /*index*/) { MaybeCrash(CrashPointId::kM1); }
void HookFollowerConfigFsync(int /*last_index*/) { MaybeCrash(CrashPointId::kM2); }
void HookJointCommittedBeforeCNew(int /*joint_index*/) { MaybeCrash(CrashPointId::kM3); }
void HookCNewAppendedBeforeCommit(int /*index*/) { MaybeCrash(CrashPointId::kM4); }
void HookLeaderCNewCommittedBeforeRetire(int /*index*/) { MaybeCrash(CrashPointId::kM6); }
void HookInstallConfigPublished(SnapshotTestStage stage) {
  if (stage == SnapshotTestStage::kInstallConfigPublished) {
    MaybeCrash(CrashPointId::kM5);
  }
}

// 名称沿用旧编号（M9）；此函数只安装配置变更阶段的探针：M-1…M-4、M-6。
// M-5 通过 SnapshotService 的 SnapshotTestStage::kInstallConfigPublished，由下方
// SnapshotReceiver 单独接入。
void InstallAllM9Hooks(RaftNode *node) {
  auto &hooks = node->Deps().test_hooks;
  hooks.before_config_wal_append = &HookConfigBeforeWalAppend;
  hooks.follower_after_config_fsync = &HookFollowerConfigFsync;
  hooks.leader_joint_committed_before_c_new = &HookJointCommittedBeforeCNew;
  hooks.leader_c_new_appended_before_commit = &HookCNewAppendedBeforeCommit;
  hooks.leader_c_new_committed_before_retire = &HookLeaderCNewCommittedBeforeRetire;
}

auto FindLeader(PersistentCluster *cluster, const std::vector<int> &ids, int timeout_ms) -> int {
  int leader = -1;
  WaitUntil(
      [&] {
        for (const int id : ids) {
          RaftNode *node = cluster->Node(id);
          if (node != nullptr && node->GetRole() == Role::LEADER && node->CurrentTermCommitted()) {
            leader = id;
            return true;
          }
        }
        return false;
      },
      timeout_ms);
  return leader;
}

auto BuildCluster(PersistentCluster *cluster, const std::vector<int> &ids,
                  const std::vector<replication::MembershipMember> &members) -> bool {
  for (const int id : ids) {
    if (!cluster->AddNode(id, members)) {
      return false;
    }
  }
  return true;
}

auto PromoteRequest() -> MembershipChangeRequest {
  MembershipChangeRequest request;
  request.op = replication::kMembershipOpPromote;
  request.node_ids = {100, 101};
  return request;
}

auto RemoveRequest(std::vector<int> ids) -> MembershipChangeRequest {
  MembershipChangeRequest request;
  request.op = replication::kMembershipOpRemove;
  request.node_ids = std::move(ids);
  return request;
}

auto LearnersCaughtUp(PersistentCluster *cluster, int leader_id, const std::vector<int> &learners) -> bool {
  RaftNode *leader = cluster->Node(leader_id);
  if (leader == nullptr || leader->GetRole() != Role::LEADER) {
    return false;
  }
  const MembershipStatusReply status = leader->HandleMembershipStatus();
  const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
  if (latest.Empty() || latest.joint) {
    return false;
  }
  for (const int learner : learners) {
    const auto *member = latest.Find(learner);
    if (member == nullptr || member->role != replication::MemberRole::kLearner) {
      return false;
    }
    bool found = false;
    for (const auto &peer : status.peers) {
      if (peer.id == learner) {
        found = peer.lag_entries == 0 && peer.match_index > 0;
      }
    }
    if (!found) {
      return false;
    }
  }
  return true;
}

/** 等所有给定节点达到同一个稳定 simple 配置（latest == committed == applied，无 pending）。 */
auto WaitSimpleConfig(PersistentCluster *cluster, const std::vector<int> &ids, const std::vector<int> &voters,
                      const std::vector<int> &learners, int timeout_ms, MembershipConfig *out = nullptr) -> bool {
  MembershipConfig reference;
  const bool ok = WaitUntil(
      [&] {
        for (const int id : ids) {
          RaftNode *node = cluster->Node(id);
          if (node == nullptr) {
            return false;
          }
          const MembershipStatusReply status = node->HandleMembershipStatus();
          const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
          const MembershipConfig committed = replication::DecodeConfigBlob(status.committed_config);
          const MembershipConfig applied = replication::DecodeConfigBlob(status.applied_config);
          if (latest.Empty() || latest.joint || committed.Empty() || applied.Empty() || committed.joint ||
              applied.joint || latest.revision != committed.revision || latest.revision != applied.revision ||
              latest.index != committed.index || latest.index != applied.index || status.has_pending_config ||
              latest.VoterIds() != voters || latest.LearnerIds() != learners) {
            return false;
          }
          if (reference.Empty()) {
            reference = latest;
          } else if (latest.revision != reference.revision || latest.index != reference.index) {
            return false;
          }
        }
        return true;
      },
      timeout_ms);
  if (ok && out != nullptr) {
    *out = reference;
  }
  return ok;
}

// ─────────────────────────────────────────────────────────────────────────────
// 子进程工作负载：只由 CrashHarness 以 --gtest_filter 调度；直接跑时跳过。
// ─────────────────────────────────────────────────────────────────────────────

void RunM1Child() {
  PersistentCluster cluster("m5_m1_child");
  const auto members = replication::BootstrapFor({0, 1, 2}, 31000).members;
  ASSERT_TRUE(BuildCluster(&cluster, {0, 1, 2}, members));
  cluster.StartAll();
  const int leader_id = FindLeader(&cluster, {0, 1, 2}, 5000);
  ASSERT_GE(leader_id, 0) << "M-1 child: no leader";
  InstallAllM9Hooks(cluster.Node(leader_id));
  MembershipChangeRequest add;
  add.op = replication::kMembershipOpAddLearner;
  add.node_id = 50;
  add.host = "127.0.0.1";
  add.port = 31050;
  (void)cluster.Node(leader_id)->HandleMembershipChange(add);
  ReportMiss("m1");
}

void RunM2Child() {
  PersistentCluster cluster("m5_m2_child");
  const auto members = replication::FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  ASSERT_TRUE(BuildCluster(&cluster, ids, members));
  cluster.StartAll();
  const int leader_id = FindLeader(&cluster, ids, 5000);
  ASSERT_GE(leader_id, 0) << "M-2 child: no leader";
  ASSERT_TRUE(WaitUntil([&] { return LearnersCaughtUp(&cluster, leader_id, {100, 101}); }, 5000))
      << "M-2 child: learners not caught up";
  InstallAllM9Hooks(cluster.Node(leader_id));
  for (const int id : {0, 1, 2, 100, 101}) {
    if (id != leader_id) {
      InstallAllM9Hooks(cluster.Node(id));
    }
  }
  (void)cluster.Node(leader_id)->HandleMembershipChange(PromoteRequest());
  ReportMiss("m2");
}

void RunPromoteCrashChild(const char *name, bool wait_for_c_new) {
  PersistentCluster cluster(name);
  const auto members = replication::FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  ASSERT_TRUE(BuildCluster(&cluster, ids, members));
  cluster.StartAll();
  const int leader_id = FindLeader(&cluster, ids, 5000);
  ASSERT_GE(leader_id, 0) << "promote child: no leader";
  ASSERT_TRUE(WaitUntil([&] { return LearnersCaughtUp(&cluster, leader_id, {100, 101}); }, 5000))
      << "promote child: learners not caught up";
  for (const int id : ids) {
    InstallAllM9Hooks(cluster.Node(id));
  }
  (void)cluster.Node(leader_id)->HandleMembershipChange(PromoteRequest());
  if (wait_for_c_new) {
    // M-3/M-4 探针在 RaftLoop 的 MaybeAppendCNew 中触发；调用线程先返回则等它命中。
    WaitUntil([] { return false; }, 8000);
  }
  ReportMiss("promote");
}

void RunM6Child() {
  PersistentCluster cluster("m5_m6_child");
  const auto members = replication::BootstrapFor({0, 1, 2}, 31000).members;
  ASSERT_TRUE(BuildCluster(&cluster, {0, 1, 2}, members));
  cluster.StartAll();
  const int leader_id = FindLeader(&cluster, {0, 1, 2}, 5000);
  ASSERT_GE(leader_id, 0) << "M-6 child: no leader";
  InstallAllM9Hooks(cluster.Node(leader_id));
  const auto reply = cluster.Node(leader_id)->HandleMembershipChange(RemoveRequest({leader_id}));
  ASSERT_TRUE(reply.success) << "M-6 child: remove failed: " << reply.error;
  // joint 已提交后 C_new 由 RaftLoop 自动追加/提交；M-6 探针在 C_new 提交后退位前触发。
  WaitUntil([] { return false; }, 8000);
  ReportMiss("m6");
}

/** M-5 接收端：CONFIG 快照发布后、install_base 前触发真崩。 */
class SnapshotReceiver {
 public:
  explicit SnapshotReceiver(const std::string &dir) : dir_(dir), store_(dir) {
    context_.current_term = [this] { return current_term_; };
    context_.node_id = [] { return 100; };
    context_.peer_count = [] { return 1; };
    context_.last_log_index = [this] { return last_log_index_; };
    context_.adopt_leader = [this](int term, int /*leader*/) {
      if (term < current_term_) {
        return false;
      }
      current_term_ = term;
      return true;
    };
    context_.install_base_with_config = [this](int index, int, const std::string & /*config*/) {
      install_base_calls_++;
      last_log_index_ = index;
      return true;
    };
    context_.install_base = [](int, int) { return false; };
    context_.membership_enabled = [] { return true; };
    context_.test_stage = &HookInstallConfigPublished;
    service_.SetStore(&store_);
    service_.SetHost(&host_);
    service_.SetContext(context_);
  }

  KvStateMachine kv;
  StateMachineHost host_{&kv};
  SnapshotStore store_;
  SnapshotService service_;
  int current_term_{2};
  int last_log_index_{0};
  int install_base_calls_{0};
  std::string dir_;
  SnapshotContext context_;
};

auto SnapshotConfig() -> std::vector<char> {
  MembershipConfig config;
  config.revision = 3;
  config.index = 10;
  config.term = 2;
  config.parent_revision = 1;
  config.parent_index = 0;
  config.members.push_back(replication::MembershipMember{0, replication::MemberRole::kVoter,
                                                         replication::ReplicaEndpoint{"127.0.0.1", 32000}});
  config.members.push_back(replication::MembershipMember{1, replication::MemberRole::kVoter,
                                                         replication::ReplicaEndpoint{"127.0.0.1", 32001}});
  config.members.push_back(replication::MembershipMember{2, replication::MemberRole::kVoter,
                                                         replication::ReplicaEndpoint{"127.0.0.1", 32002}});
  config.members.push_back(replication::MembershipMember{100, replication::MemberRole::kVoter,
                                                         replication::ReplicaEndpoint{"127.0.0.1", 32100}});
  config = replication::NormalizeMembershipConfig(std::move(config));
  const std::string encoded = replication::EncodeMembershipConfig(config);
  return std::vector<char>(encoded.begin(), encoded.end());
}

void RunM5Child() {
  const auto dir = GetEnv(kMChildDirEnv);
  ASSERT_FALSE(dir.empty()) << "M-5 child: missing " << kMChildDirEnv;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  auto receiver = std::make_unique<SnapshotReceiver>(dir);
  const auto config_bytes = SnapshotConfig();
  const auto sender_dir = (std::filesystem::path(dir) / "sender").string();
  KvStateMachine sender_kv;
  sender_kv.Apply(WalEntry{2, 0, 1, "snap=yes"});
  StateMachineHost sender_host(&sender_kv);
  SnapshotStore sender_store(sender_dir);
  SnapshotService sender;
  InMemoryRaftTransport transport;
  transport.snapshot_handler = [&receiver](int /*peer*/, const SnapshotChunkRequest &request,
                                           SnapshotChunkReply *reply) {
    *reply = receiver->service_.InstallChunk(request);
    return true;
  };
  SnapshotContext context;
  context.last_applied = [] { return 12; };
  context.term_at = [](int) { return 2; };
  context.base_index = [] { return 0; };
  context.compact_raft_log = [](int) { return true; };
  context.compact_wal = [](int) { return true; };
  context.current_term = [] { return 2; };
  context.node_id = [] { return 0; };
  context.peer_count = [] { return 2; };
  context.membership_enabled = [] { return true; };
  context.applied_config = [&config_bytes] { return config_bytes; };
  sender.SetStore(&sender_store);
  sender.SetHost(&sender_host);
  sender.SetTransport(&transport);
  sender.SetContext(context);
  ASSERT_EQ(sender.TakeSnapshot(), 12);
  ASSERT_TRUE(sender.SendToPeer(1));
  ReportMiss("m5");
}

TEST(MembershipCrashPointsTest, ChildCrashWorkload) {
  const auto scenario = GetEnv(kMChildScenarioEnv);
  if (scenario.empty()) {
    GTEST_SKIP() << "child-only：仅由 CrashHarness 以 --gtest_filter=" << kMChildFilter << " 调度";
  }
  if (scenario == "m1") {
    RunM1Child();
  } else if (scenario == "m2") {
    RunM2Child();
  } else if (scenario == "m3") {
    RunPromoteCrashChild("m5_m3_child", true);
  } else if (scenario == "m4") {
    RunPromoteCrashChild("m5_m4_child", true);
  } else if (scenario == "m5") {
    RunM5Child();
  } else if (scenario == "m6") {
    RunM6Child();
  } else {
    FAIL() << "未知子进程场景：" << scenario;
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// 父进程：真崩校验 + 重启恢复断言
// ─────────────────────────────────────────────────────────────────────────────

auto RunCrashChild(CrashHarness *harness, CrashPointId point, const std::string &scenario, const std::string &tag,
                   const std::string &dir, CrashChildResult *result) -> bool {
  CrashChildSpec spec;
  spec.point = point;
  spec.action = CrashAction::kExit;
  spec.tag = tag;
  spec.args = {std::string("--gtest_filter=") + kMChildFilter};
  spec.env = {{kMChildScenarioEnv, scenario}, {kMChildDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  const bool crashed = harness->RunAndValidate(spec, result);
  EXPECT_TRUE(crashed) << "子进程必须真崩在 " << CrashPointName(point) << "\n" << result->Describe();
  EXPECT_TRUE(result->Crashed(CrashAction::kExit)) << result->Describe();
  EXPECT_EQ(result->exit_code, kCrashExitCode) << "M 类真崩 = _exit(9)";
  EXPECT_NE(result->stderr_tail.find(std::string("[crash-point] hit ") + CrashPointName(point)), std::string::npos)
      << "父用例必须证明真崩在指定点：\n"
      << result->Describe();
  return crashed;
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

TEST(MembershipCrashPointsTest, M1_ConfigBeforeWalAppendKeepsOldSimpleConfig) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kMWindowsSkipNote;
  }
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kM1, "m1", "M-1", "", &result));
  PersistentCluster cluster("m5_m1_child", /*reset=*/false);
  const auto members = replication::BootstrapFor({0, 1, 2}, 31000).members;
  ASSERT_TRUE(BuildCluster(&cluster, {0, 1, 2}, members));
  for (const int id : {0, 1, 2}) {
    const MembershipStatusReply status = cluster.Status(id);
    const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
    const MembershipConfig committed = replication::DecodeConfigBlob(status.committed_config);
    EXPECT_EQ(latest.revision, 1) << "M-1：未 fsync 的 add-learner 不得留在 latest";
    EXPECT_FALSE(latest.IsMember(50));
    EXPECT_EQ(committed.revision, 1);
    EXPECT_FALSE(status.has_pending_config);
  }
  cluster.StartAll();
  const int leader_id = FindLeader(&cluster, {0, 1, 2}, 8000);
  ASSERT_GE(leader_id, 0) << "M-1：恢复后无法选出 leader";
  MembershipChangeRequest add;
  add.op = replication::kMembershipOpAddLearner;
  add.node_id = 50;
  add.host = "127.0.0.1";
  add.port = 31050;
  const MembershipChangeReply reply = cluster.Node(leader_id)->HandleMembershipChange(add);
  EXPECT_TRUE(reply.success) << "M-1：旧配置上重试 add-learner 必须成功: " << reply.error;
  EXPECT_EQ(reply.revision, 2);
  MembershipConfig final_config;
  EXPECT_TRUE(WaitSimpleConfig(&cluster, {0, 1, 2}, {0, 1, 2}, {50}, 5000, &final_config));
  EXPECT_EQ(final_config.revision, 2);
}

TEST(MembershipCrashPointsTest, M2_FollowerJointFsyncBeforeReplyNotCommitted) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kMWindowsSkipNote;
  }
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kM2, "m2", "M-2", "", &result));
  PersistentCluster cluster("m5_m2_child", /*reset=*/false);
  const auto members = replication::FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  ASSERT_TRUE(BuildCluster(&cluster, ids, members));
  int joint_latest = 0;
  for (const int id : ids) {
    const MembershipStatusReply status = cluster.Status(id);
    const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
    const MembershipConfig committed = replication::DecodeConfigBlob(status.committed_config);
    ASSERT_FALSE(latest.Empty()) << "node " << id;
    EXPECT_FALSE(committed.joint) << "M-2：joint 条目未提交，committed 不得为 joint";
    EXPECT_EQ(committed.revision, 1);
    if (latest.joint) {
      joint_latest++;
      EXPECT_TRUE(status.has_pending_config);
    }
  }
  EXPECT_GE(joint_latest, 1) << "M-2：至少一个节点的 WAL 已持久 joint 配置";
  cluster.StartAll();
  MembershipConfig final_config;
  ASSERT_TRUE(WaitSimpleConfig(&cluster, ids, {0, 1, 2, 100, 101}, {}, 12000, &final_config))
      << "M-2：重启后应自动完成 joint→C_new 并稳定在 5 voter simple 配置";
  EXPECT_GE(final_config.revision, 3);
  EXPECT_FALSE(final_config.joint);
}

TEST(MembershipCrashPointsTest, M3_LeaderAfterJointCommittedBeforeCNewCompletes) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kMWindowsSkipNote;
  }
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kM3, "m3", "M-3", "", &result));
  PersistentCluster cluster("m5_m3_child", /*reset=*/false);
  const auto members = replication::FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  ASSERT_TRUE(BuildCluster(&cluster, ids, members));
  int joint_latest = 0;
  for (const int id : ids) {
    const MembershipStatusReply status = cluster.Status(id);
    const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
    ASSERT_FALSE(latest.Empty());
    if (latest.joint) {
      joint_latest++;
    }
  }
  EXPECT_GE(joint_latest, 1) << "M-3：崩溃时 joint 已提交（latest 应为 joint），C_new 尚未追加";
  cluster.StartAll();
  MembershipConfig final_config;
  ASSERT_TRUE(WaitSimpleConfig(&cluster, ids, {0, 1, 2, 100, 101}, {}, 12000, &final_config))
      << "M-3：新 leader 必须自动补 C_new 并稳定在 5 voter simple 配置";
  EXPECT_GE(final_config.revision, 3);
  EXPECT_FALSE(final_config.joint);
}

TEST(MembershipCrashPointsTest, M4_LeaderAfterCNewAppendedBeforeCommitSafelyCompletes) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kMWindowsSkipNote;
  }
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kM4, "m4", "M-4", "", &result));
  PersistentCluster cluster("m5_m4_child", /*reset=*/false);
  const auto members = replication::FiveMemberBootstrap(31000);
  const std::vector<int> ids{0, 1, 2, 100, 101};
  ASSERT_TRUE(BuildCluster(&cluster, ids, members));
  int c_new_latest = 0;
  for (const int id : ids) {
    const MembershipStatusReply status = cluster.Status(id);
    const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
    ASSERT_FALSE(latest.Empty());
    EXPECT_TRUE(latest.revision == 1 || latest.revision == 2 || (latest.revision == 3 && !latest.joint))
        << "M-4：磁盘配置只能是旧 simple / joint / C_new，rev=" << latest.revision;
    if (latest.VoterIds() == std::vector<int>{0, 1, 2, 100, 101} && !latest.joint) {
      c_new_latest++;
      EXPECT_TRUE(status.has_pending_config) << "M-4：恢复时 C_new 尚未提交，必须 pending";
    }
  }
  EXPECT_GE(c_new_latest, 1) << "M-4：至少 leader 的 WAL 已持久 C_new";
  cluster.StartAll();
  MembershipConfig final_config;
  ASSERT_TRUE(WaitSimpleConfig(&cluster, ids, {0, 1, 2, 100, 101}, {}, 12000, &final_config))
      << "M-4：重启后 C_new 应被安全提交/覆盖并稳定";
  EXPECT_GE(final_config.revision, 3);
}

TEST(MembershipCrashPointsTest, M5_ConfigSnapshotPublishedBeforeInstallBaseRecovers) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kMWindowsSkipNote;
  }
  const auto dir = std::filesystem::temp_directory_path() / "bustub_membership_crash_points" / "m5";
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kM5, "m5", "M-5", dir.string(), &result));
  SnapshotStore store(dir.string());
  ASSERT_GT(store.LatestIndex(), 0) << "M-5：CONFIG 快照代必须已发布";
  RaftNode node;
  node.SetNodeId(100);
  RaftNode::MembershipBootstrap bootstrap;  // 快照 CONFIG 是唯一配置真相
  node.EnableMembership(bootstrap, nullptr);
  KvStateMachine restored;
  StateMachineHost host(&restored);
  EmptyWalStorage wal;
  SnapshotService service;
  service.SetStore(&store);
  node.Deps().wal_storage = &wal;
  node.Deps().state_machine_host = &host;
  node.Deps().snapshot_store = &store;
  node.Deps().snapshot_service = &service;
  std::string recover_error;
  ASSERT_TRUE(node.RecoverFromWal(&recover_error)) << "M-5：从已发布 CONFIG 快照恢复失败: " << recover_error;
  EXPECT_EQ(restored.Get("snap"), "yes") << "M-5：快照状态必须一起恢复";
  const MembershipStatusReply status = node.HandleMembershipStatus();
  const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
  const MembershipConfig committed = replication::DecodeConfigBlob(status.committed_config);
  const MembershipConfig applied = replication::DecodeConfigBlob(status.applied_config);
  EXPECT_EQ(latest.revision, 3);
  EXPECT_EQ(committed.revision, 3);
  EXPECT_EQ(applied.revision, 3);
  EXPECT_EQ(latest.index, 10);
  EXPECT_EQ(latest.VoterIds(), (std::vector<int>{0, 1, 2, 100}));
  EXPECT_FALSE(latest.joint);
  EXPECT_FALSE(status.has_pending_config) << "M-5：不得留下半配置";
  EXPECT_EQ(status.last_applied, 12);
  EXPECT_FALSE(node.IsRetired()) << "M-5：learner 100 是配置成员，不得被误判 retired";
}

TEST(MembershipCrashPointsTest, M6_LeaderSelfRemoveAfterCNewCommitStaysRetired) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kMWindowsSkipNote;
  }
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kM6, "m6", "M-6", "", &result));
  PersistentCluster cluster("m5_m6_child", /*reset=*/false);
  const auto members = replication::BootstrapFor({0, 1, 2}, 31000).members;
  ASSERT_TRUE(BuildCluster(&cluster, {0, 1, 2}, members));
  int removed_id = -1;
  for (const int id : {0, 1, 2}) {
    const MembershipStatusReply status = cluster.Status(id);
    const MembershipConfig latest = replication::DecodeConfigBlob(status.latest_config);
    ASSERT_FALSE(latest.Empty());
    if (!latest.IsMember(id) && latest.VoterIds().size() == 2) {
      removed_id = id;
      EXPECT_TRUE(replication::StatusIsRetired(status)) << "M-6：恢复后自移除 leader 必须 retired";
      EXPECT_NE(status.role, static_cast<int>(Role::LEADER));
      break;
    }
  }
  ASSERT_GE(removed_id, 0) << "M-6：没有节点在重启前呈现已提交的 C_new（不含自己）";
  std::vector<int> retained;
  for (const int id : {0, 1, 2}) {
    if (id != removed_id) {
      retained.push_back(id);
    }
  }
  cluster.StartAll();
  MembershipConfig final_config;
  ASSERT_TRUE(WaitSimpleConfig(&cluster, retained, retained, {}, 12000, &final_config))
      << "M-6：保留节点应在新配置上选出 leader 并将 C_new 推进到 committed/applied";
  RaftNode *removed = cluster.Node(removed_id);
  ASSERT_NE(removed, nullptr);
  EXPECT_TRUE(WaitUntil([&] { return removed->IsRetired(); }, 3000)) << "M-6：退位节点必须保持 retired";
  EXPECT_FALSE(removed->IsMember());
  EXPECT_NE(removed->GetRole(), Role::LEADER);
  const MembershipStatusReply removed_status = removed->HandleMembershipStatus();
  EXPECT_TRUE(replication::StatusIsRetired(removed_status));
  EXPECT_FALSE(removed->Propose("retired=1", 1).success) << "M-6：retired 节点不得以旧配置服务写";
  int leader_id = -1;
  for (const int id : retained) {
    if (cluster.Node(id) != nullptr && cluster.Node(id)->GetRole() == Role::LEADER) {
      leader_id = id;
    }
  }
  ASSERT_GE(leader_id, 0) << "M-6：保留节点未选出 leader";
  EXPECT_TRUE(cluster.Node(leader_id)->Propose("after=retire", 1).success);
  EXPECT_TRUE(WaitUntil([&] { return cluster.KvGet(leader_id, "after") == "retire"; }, 5000));
}

struct MembershipPointStatus {
  CrashPointId point;
  const char *test_name;
};

constexpr MembershipPointStatus kMembershipPointStatus[] = {
    {CrashPointId::kM1, "M1_ConfigBeforeWalAppendKeepsOldSimpleConfig"},
    {CrashPointId::kM2, "M2_FollowerJointFsyncBeforeReplyNotCommitted"},
    {CrashPointId::kM3, "M3_LeaderAfterJointCommittedBeforeCNewCompletes"},
    {CrashPointId::kM4, "M4_LeaderAfterCNewAppendedBeforeCommitSafelyCompletes"},
    {CrashPointId::kM5, "M5_ConfigSnapshotPublishedBeforeInstallBaseRecovers"},
    {CrashPointId::kM6, "M6_LeaderSelfRemoveAfterCNewCommitStaysRetired"},
};

TEST(MembershipCrashPointsTest, MMatrixCoversAllMembershipPoints) {
  ASSERT_EQ(sizeof(kMembershipPointStatus) / sizeof(kMembershipPointStatus[0]), 6U);
  const auto &points = AllMembershipCrashPoints();
  ASSERT_EQ(points.size(), 6U);
  for (const auto point : points) {
    const std::string name = CrashPointName(point);
    EXPECT_EQ(name.rfind("M-", 0), 0U) << name;
    EXPECT_EQ(CrashPointCategory(point), 'M') << name;
    const auto parsed = ParseCrashPoint(name);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, point);
  }
  std::vector<bool> seen(static_cast<std::size_t>(CrashPointId::kCount), false);
  for (const auto &status : kMembershipPointStatus) {
    const auto index = static_cast<std::size_t>(status.point);
    ASSERT_LT(index, seen.size());
    EXPECT_FALSE(seen[index]) << "重复登记 " << CrashPointName(status.point);
    seen[index] = true;
    EXPECT_NE(status.test_name, nullptr);
    EXPECT_GT(std::strlen(status.test_name), 0U);
  }
  EXPECT_FALSE(ParseCrashPoint("M-0").has_value());
  EXPECT_FALSE(ParseCrashPoint("M-7").has_value());
  EXPECT_EQ(AllCrashPoints().size(), 28U) << "旧 28 点口径不变（M 类单独登记）";
}

}  // namespace

}  // namespace bustub::replica::test
