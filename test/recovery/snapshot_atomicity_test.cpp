//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_atomicity_test.cpp
//
// Identification: test/recovery/snapshot_atomicity_test.cpp
//
// 方向一 C4（docs/整合/33 W4 / docs/整合/34 §4 S 类）：快照"生成 → 发布 → 回收"全链路原子性。
//
// 覆盖：
//   1. 发布顺序（C4 冻结）：tmp → state.bin(write+fsync) → MANIFEST(write+fsync) →
//      fsync(tmp) → rename → fsync(父目录) → 清理旧代；`take-*`/`incoming-*`/`snap-*.tmp`
//      永远不是正式代。
//   2. 保存失败**不** CompactTo/CompactWal（失败保留旧代与 WAL，重启仍有唯一真相）。
//   3. S-1…S-5 真崩（fork + `_exit(9)`）：
//        S-1 序列化后未发布   → 旧代 + WAL 重放仍正确；
//        S-2 tmp 未 rename     → Scan 忽略 .tmp，CleanupBroken 清理；
//        S-3 rename 后未 GC    → 最新代已可见，下一次 Save 收敛到 keep；
//        S-4 发布后未回收 WAL  → RecoverFromWal 按快照 base 跳过 WAL 前缀；
//        S-5 回收 WAL 中途崩   → 以"快照 base + 目录真实段"恢复（或拒绝启动，不允许静默错恢复）。
//   4. 同一 index 重发布（安装重试）不得"先删旧代再 rename"：replacement 通过
//      `<final>.retired-*` 过渡，任何时刻都有一代完整快照可读。
//
// 平台：真崩用例 Windows 上 harness 不支持 → GTEST_SKIP（doc33 §5.3 平台差异）；
// 其余断言在 Windows 也可跑。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

#include "../support/crash_harness.h"
#include "../support/crash_point.h"
#include "replication/raft_messages.h"
#include "replication/raft_node.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_log.h"
#include "replication/wal_writer.h"

namespace bustub::replica::test {

namespace {

using replication::KvStateMachine;
using replication::RaftDeps;
using replication::RaftNode;
using replication::SnapshotContext;
using replication::SnapshotService;
using replication::SnapshotStore;
using replication::SnapshotStoreTestStage;
using replication::SnapshotTestStage;
using replication::StateMachineHost;
using replication::WalEntry;
using replication::WalLog;
using replication::WalLogTestStage;
using replication::WalWriter;

constexpr const char *kChildScenarioEnv = "BUSTUB_SNAPSHOT_ATOMICITY_SCENARIO";
constexpr const char *kChildWorkDirEnv = "BUSTUB_SNAPSHOT_ATOMICITY_WORK_DIR";
constexpr const char *kChildTestFilter = "SnapshotAtomicityTest.ChildCrashWorkload";
constexpr const char *kWindowsSkipNote =
    "Windows：真崩用例需要 POSIX fork/exec harness；按 doc33 §5.3 登记平台差异并以非崩溃用例覆盖语义";

auto GetEnv(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

/** 每个用例独立临时目录；真崩父子进程通过环境变量共享同一个目录。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_snapshot_atomicity" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  return dir.string();
}

auto MakeEntry(int term, lsn_t lsn, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = lsn;
  entry.payload = payload;
  return entry;
}

auto MakeAppendEntries(int term, int prev_index, int prev_term, int commit, std::vector<WalEntry> entries)
    -> replication::AppendEntriesRequest {
  replication::AppendEntriesRequest request;
  request.term = term;
  request.leader_id = 0;
  request.prev_log_index = prev_index;
  request.prev_log_term = prev_term;
  request.leader_commit = commit;
  request.entries = std::move(entries);
  return request;
}

// ── 探针：把 S 类 stage 映射成 crash 点（未映射的 stage 只是记录点，不崩）──────────
auto SnapshotStageToCrashPoint(SnapshotTestStage stage) -> std::optional<CrashPointId> {
  switch (stage) {
    case SnapshotTestStage::kTakeAfterSerialize:
      return CrashPointId::kS1;
    case SnapshotTestStage::kTakePublished:
      return CrashPointId::kS4;
    default:
      return std::nullopt;  // S-2/S-3 在 SnapshotStore 的 hook 里；安装类归 install_atomicity_test
  }
}

auto StoreStageToCrashPoint(SnapshotStoreTestStage stage) -> std::optional<CrashPointId> {
  switch (stage) {
    case SnapshotStoreTestStage::kStateWritten:
    case SnapshotStoreTestStage::kManifestWritten:
      return CrashPointId::kS2;
    case SnapshotStoreTestStage::kPublished:
      return CrashPointId::kS3;
  }
  return std::nullopt;
}

auto WalStageToCrashPoint(WalLogTestStage stage) -> std::optional<CrashPointId> {
  switch (stage) {
    case WalLogTestStage::kResetSegmentsRemoved:
    case WalLogTestStage::kResetNewSegmentCreated:
      return std::nullopt;  // I-5 归 install_atomicity_test
    case WalLogTestStage::kTruncateSegmentsRemoved:
      return CrashPointId::kS5;
  }
  return std::nullopt;
}

void CrashSnapshotStage(SnapshotTestStage stage) {
  const auto point = SnapshotStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

void CrashStoreStage(SnapshotStoreTestStage stage) {
  const auto point = StoreStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

void CrashWalStage(WalLogTestStage stage) {
  const auto point = WalStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

// ── 记录型探针（非崩溃用例断言发布顺序）───────────────────────────────────────
std::vector<std::string> g_events;

void RecordSnapshotStage(SnapshotTestStage stage) {
  switch (stage) {
    case SnapshotTestStage::kTakeBeforeSerialize:
      g_events.emplace_back("take_before_serialize");
      break;
    case SnapshotTestStage::kTakeAfterSerialize:
      g_events.emplace_back("take_after_serialize");
      break;
    case SnapshotTestStage::kTakePublished:
      g_events.emplace_back("take_published");
      break;
    default:
      g_events.emplace_back("install_stage");
      break;
  }
}

void RecordStoreStage(SnapshotStoreTestStage stage) {
  switch (stage) {
    case SnapshotStoreTestStage::kStateWritten:
      g_events.emplace_back("store_state_written");
      break;
    case SnapshotStoreTestStage::kManifestWritten:
      g_events.emplace_back("store_manifest_written");
      break;
    case SnapshotStoreTestStage::kPublished:
      g_events.emplace_back("store_published");
      break;
  }
}

/**
 * 快照线 rig：真实 WalLog + WalWriter + SnapshotStore + StateMachineHost + RaftNode +
 * SnapshotService，按 ReplicaServer 生产装配的同一套回调接线（只是不跑 raft 线程/不开端口）。
 *
 * 成员声明顺序 = 析构逆序契约：kv_ 最后析构（host/node/service 都借用它）。
 */
class SnapshotRig {
 public:
  SnapshotRig() = default;
  SnapshotRig(const SnapshotRig &) = delete;
  auto operator=(const SnapshotRig &) -> SnapshotRig & = delete;

  auto Build(const std::string &base, bool reset, std::size_t segment_entries = 2) -> bool {
    base_ = base;
    wal_dir_ = (std::filesystem::path(base) / "wal").string();
    snap_dir_ = (std::filesystem::path(base) / "snap").string();
    std::error_code fs_error;
    if (reset) {
      std::filesystem::remove_all(base, fs_error);
    }
    std::filesystem::create_directories(base, fs_error);

    wal_ = std::make_unique<WalLog>(wal_dir_);
    wal_->SetSegmentLimits(1ULL << 20U, segment_entries);
    std::string error;
    if (!wal_->Open(&error)) {
      error_ = "open wal: " + error;
      return false;
    }
    store_ = std::make_unique<SnapshotStore>(snap_dir_);
    host_ = std::make_unique<StateMachineHost>(&kv_);
    writer_ = std::make_unique<WalWriter>(wal_.get());
    node_ = std::make_unique<RaftNode>();
    service_ = std::make_unique<SnapshotService>();
    service_->SetStore(store_.get());
    service_->SetHost(host_.get());

    SnapshotContext context;
    context.last_applied = [this] { return node_->LastApplied(); };
    context.term_at = [this](int index) { return node_->SnapshotTermAt(index); };
    context.base_index = [this] { return node_->SnapshotBaseIndex(); };
    context.compact_raft_log = [this](int index) {
      compact_raft_log_calls_++;
      node_->CompactRaftLog(index);
      return true;
    };
    context.compact_wal = [this](int index) {
      compact_wal_calls_++;
      return node_->CompactWal(index);
    };
    context.current_term = [this] { return node_->Term(); };
    context.node_id = [] { return 0; };
    context.peer_count = [this] { return node_->ClusterSize(); };
    context.adopt_leader = [this](int term, int leader_id) { return node_->AdoptLeader(term, leader_id); };
    context.last_log_index = [this] { return node_->LogSize(); };
    context.install_base = [this](int index, int term) { return node_->InstallBase(index, term); };
    context.apply_guard = [this](const std::function<void()> &fn) {
      std::scoped_lock lock(node_->ApplyMutex());
      fn();
    };
    context.is_fenced = [this] { return node_->InstallFenced(); };
    context_ = std::move(context);
    service_->SetContext(context_);

    RaftDeps deps;
    deps.wal_storage = wal_.get();
    deps.wal_writer = writer_.get();
    deps.state_machine_host = host_.get();
    deps.snapshot_store = store_.get();
    deps.snapshot_service = service_.get();
    node_->Deps() = deps;
    node_->SetNodeId(0);
    node_->SetElectionTimeoutMs(200);
    node_->SetHeartbeatMs(50);
    node_->SetClusterPorts(std::vector<int>{1});

    if (!node_->RecoverFromWal(&error)) {
      error_ = "recover: " + error;
      return false;
    }
    built_ = true;
    return true;
  }

  /** 真崩探针全接线（store/服务/WAL 三类探针；env 决定哪个点真崩）。 */
  void InstallCrashHooks() {
    store_->SetTestStageHook(&CrashStoreStage);
    wal_->SetTestResetHook(&CrashWalStage);
    context_.test_stage = &CrashSnapshotStage;
    service_->SetContext(context_);
  }

  /** 记录型探针（非崩溃用例断言"先发布、后回收"）。 */
  void InstallRecordingHooks() {
    store_->SetTestStageHook(&RecordStoreStage);
    context_.test_stage = &RecordSnapshotStage;
    service_->SetContext(context_);
  }

  auto Node() -> RaftNode & { return *node_; }
  auto Store() -> SnapshotStore & { return *store_; }
  auto Service() -> SnapshotService & { return *service_; }
  auto Wal() -> WalLog & { return *wal_; }
  auto Kv() -> KvStateMachine & { return kv_; }
  auto Error() const -> const std::string & { return error_; }
  auto CompactRaftLogCalls() const -> int { return compact_raft_log_calls_; }
  auto CompactWalCalls() const -> int { return compact_wal_calls_; }
  auto SnapDir() const -> const std::string & { return snap_dir_; }
  auto WalDir() const -> const std::string & { return wal_dir_; }

 private:
  std::string base_;
  std::string wal_dir_;
  std::string snap_dir_;
  std::string error_;
  KvStateMachine kv_;
  std::unique_ptr<WalLog> wal_;
  std::unique_ptr<SnapshotStore> store_;
  std::unique_ptr<StateMachineHost> host_;
  std::unique_ptr<WalWriter> writer_;
  std::unique_ptr<RaftNode> node_;
  std::unique_ptr<SnapshotService> service_;
  SnapshotContext context_;
  int compact_raft_log_calls_{0};
  int compact_wal_calls_{0};
  bool built_{false};
};

/** 子进程"工作目录"由父进程传入；子进程负责 reset + 造现场。 */
auto ChildWorkDir() -> std::string {
  const auto dir = GetEnv(kChildWorkDirEnv);
  EXPECT_FALSE(dir.empty()) << "子进程缺少环境变量 " << kChildWorkDirEnv;
  return dir;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// 子进程工作负载：只由 CrashHarness 以 --gtest_filter=... 调度；直接跑时跳过。
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, ChildCrashWorkload) {
  const auto scenario = GetEnv(kChildScenarioEnv);
  if (scenario.empty()) {
    GTEST_SKIP() << "child-only：本用例只由 CrashHarness 以 --gtest_filter=" << kChildTestFilter << " 调度";
  }
  const auto dir = GetEnv(kChildWorkDirEnv);
  ASSERT_FALSE(dir.empty()) << "子进程缺少环境变量 " << kChildWorkDirEnv;

  if (scenario == "snapshot_s1") {
    // S-1：已有一代完整快照 + WAL 完整；打第二代时在"序列化完成、发布之前"崩。
    SnapshotRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, {MakeEntry(1, 1, "a=1")})).success);
    ASSERT_EQ(rig.Service().TakeSnapshot(), 1);  // snap-1（合法 Kv 状态）
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 2, {MakeEntry(1, 2, "b=2")})).success);
    ASSERT_EQ(rig.Node().LastApplied(), 2);
    rig.InstallCrashHooks();
    (void)rig.Service().TakeSnapshot();  // up_to=2 → 序列化后被探针打断
    FAIL() << "崩溃点 S-1 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  }
  if (scenario == "snapshot_s2") {
    // S-2：tmp 目录已写 state.bin、MANIFEST/rename 未完成。
    SnapshotStore store{dir + "/snap"};
    std::string error;
    const std::vector<char> old_state{'o', 'l', 'd'};
    ASSERT_TRUE(store.Save(1, 1, old_state, &error)) << error;
    store.SetTestStageHook(&CrashStoreStage);
    const std::vector<char> new_state{'n', 'e', 'w'};
    (void)store.Save(2, 1, new_state, &error);
    FAIL() << "崩溃点 S-2 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  }
  if (scenario == "snapshot_s3") {
    // S-3：新一代 rename 已发布、CleanupOlderThan 未执行。
    SnapshotStore store{dir + "/snap"};
    std::string error;
    ASSERT_TRUE(store.Save(1, 1, std::vector<char>{'a'}, &error)) << error;
    ASSERT_TRUE(store.Save(2, 1, std::vector<char>{'b'}, &error)) << error;
    store.SetTestStageHook(&CrashStoreStage);
    (void)store.Save(3, 1, std::vector<char>{'c'}, &error);
    FAIL() << "崩溃点 S-3 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  }
  if (scenario == "snapshot_s4") {
    // S-4：快照代已发布、compact_raft_log/compact_wal 未执行。
    SnapshotRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 2,
                                                           {MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2")}))
                    .success);
    ASSERT_EQ(rig.Node().LastApplied(), 2);
    rig.InstallCrashHooks();
    ASSERT_EQ(rig.Service().TakeSnapshot(), 2);
    FAIL() << "崩溃点 S-4 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  }
  if (scenario == "snapshot_s5") {
    // S-5：WAL 回收中途（TruncateBefore 已删部分旧段、base/manifest 未更新）。
    SnapshotRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true, /*segment_entries=*/1)) << rig.Error();
    std::vector<WalEntry> entries;
    for (int index = 1; index <= 4; index++) {
      entries.push_back(MakeEntry(1, index, "k" + std::to_string(index) + "=v" + std::to_string(index)));
    }
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 4, entries)).success);
    ASSERT_EQ(rig.Node().LastApplied(), 4);
    rig.InstallCrashHooks();
    ASSERT_EQ(rig.Service().TakeSnapshot(), 4);
    FAIL() << "崩溃点 S-5 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  }
  FAIL() << "未知子进程场景：" << scenario;
}

// ─────────────────────────────────────────────────────────────────────────────
// 发布顺序：state.bin → MANIFEST → fsync(tmp) → rename → fsync(dir) → 清理旧代
// 且"回收日志/WAL"只发生在快照代**已发布**之后。
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, PublishOrderIsStateManifestThenRename) {
  SnapshotRig rig;
  const auto dir = TempDir("publish_order");
  ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 2,
                                                         {MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2")}))
                  .success);
  ASSERT_EQ(rig.Node().LastApplied(), 2);

  g_events.clear();
  rig.InstallRecordingHooks();
  ASSERT_EQ(rig.Service().TakeSnapshot(), 2);
  EXPECT_EQ(rig.Store().LatestIndex(), 2);
  EXPECT_EQ(rig.Wal().BaseIndex(), 2) << "发布成功后 compact_wal 必须推进 WAL base";

  const std::vector<std::string> expected{"take_before_serialize", "take_after_serialize",
                                          "store_state_written",   "store_manifest_written",
                                          "store_published",       "take_published"};
  EXPECT_EQ(g_events, expected) << "发布顺序 / 回收时机被破坏（保存成功之前不允许回收）";
  EXPECT_EQ(rig.CompactRaftLogCalls(), 1);
  EXPECT_EQ(rig.CompactWalCalls(), 1);
}

// ─────────────────────────────────────────────────────────────────────────────
// 保存失败：不 CompactTo/CompactWal，旧代与 WAL 都保持原样；重试可恢复
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, SaveFailureDoesNotCompactOrLoseLatestGeneration) {
  SnapshotRig rig;
  const auto dir = TempDir("save_failure");
  ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
  std::string error;
  // 先落一代旧快照（合法 Kv 状态：只有 entry1 的状态）。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, {MakeEntry(1, 1, "a=1")})).success);
  ASSERT_EQ(rig.Service().TakeSnapshot(), 1);
  ASSERT_EQ(rig.Store().LatestIndex(), 1);
  ASSERT_EQ(rig.Wal().BaseIndex(), 1);

  // 再提交一条；保存失败（注入）→ 不得回收。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 2, {MakeEntry(1, 2, "b=2")})).success);
  ASSERT_EQ(rig.Node().LastApplied(), 2);
  // 记录"第一次成功快照"的基线：失败不得再推进/再回收。
  const int base_before = rig.Node().SnapshotBaseIndex();
  const int raft_compactions_before = rig.CompactRaftLogCalls();
  const int wal_compactions_before = rig.CompactWalCalls();
  rig.Store().SetFaultInjection(1);
  EXPECT_EQ(rig.Service().TakeSnapshot(), -1) << "保存失败必须返回 -1";
  EXPECT_EQ(rig.Store().LatestIndex(), 1) << "失败不得产生新代";
  EXPECT_EQ(rig.Wal().BaseIndex(), 1) << "保存失败不得 CompactWal";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), base_before) << "保存失败不得推进 Raft 日志 base";
  EXPECT_EQ(rig.CompactRaftLogCalls(), raft_compactions_before) << "保存失败不得 CompactTo";
  EXPECT_EQ(rig.CompactWalCalls(), wal_compactions_before) << "保存失败不得 CompactWal";

  // 失败重试：成功后旧代被清理、WAL 回收，状态自洽。
  ASSERT_EQ(rig.Service().TakeSnapshot(), 2);
  EXPECT_EQ(rig.Store().LatestIndex(), 2);
  EXPECT_EQ(rig.Wal().BaseIndex(), 2);
  EXPECT_EQ(rig.CompactRaftLogCalls(), raft_compactions_before + 1);
  EXPECT_EQ(rig.CompactWalCalls(), wal_compactions_before + 1);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_EQ(rig.Kv().Get("b"), "2");
}

// ─────────────────────────────────────────────────────────────────────────────
// SaveFromFile 失败：不得留下正式代/半截 tmp，旧代仍可读
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, SaveFromFileFailureLeavesOldGenerationOnly) {
  const auto dir = TempDir("save_from_file_failure");
  SnapshotStore store{dir};
  std::string error;
  ASSERT_TRUE(store.Save(1, 1, std::vector<char>{'o', 'l', 'd'}, &error)) << error;

  const auto state_path = (std::filesystem::path(dir) / "incoming.bin").string();
  {
    std::FILE *file = std::fopen(state_path.c_str(), "wb");
    ASSERT_NE(file, nullptr);
    const char payload[] = {'n', 'e', 'w'};
    ASSERT_EQ(std::fwrite(payload, 1, sizeof(payload), file), sizeof(payload));
    std::fclose(file);
  }
  store.SetFaultInjection(1);
  EXPECT_FALSE(store.SaveFromFile(2, 1, state_path, &error));
  EXPECT_EQ(store.LatestIndex(), 1);
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dir) / "snap-2")) << "失败不得发布正式代";
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(dir) / "snap-2.tmp")) << "失败必须清理半截 tmp";
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 1);
  EXPECT_EQ(loaded, (std::vector<char>{'o', 'l', 'd'}));
}

// ─────────────────────────────────────────────────────────────────────────────
// 同一 index 重发布（安装重试）：不得先删旧代；任何时刻都有一代完整快照
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, ReplaceSameIndexGenerationKeepsOneValidGeneration) {
  const auto dir = TempDir("replace_same_index");
  SnapshotStore store{dir};
  std::string error;
  ASSERT_TRUE(store.Save(5, 1, std::vector<char>{'a'}, &error)) << error;
  ASSERT_TRUE(store.Save(5, 2, std::vector<char>{'b'}, &error)) << error;
  EXPECT_EQ(store.LatestIndex(), 5);
  EXPECT_EQ(store.GenerationCount(), 1U) << "同一 index 重发布后只应剩一代";
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 5);
  EXPECT_EQ(term, 2);
  EXPECT_EQ(loaded, (std::vector<char>{'b'}));
  // retired 过渡目录不得残留。
  std::size_t retired = 0;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().filename().string().find(".retired") != std::string::npos) {
      retired++;
    }
  }
  EXPECT_EQ(retired, 0U) << "发布成功后必须删除 retired 过渡目录";
}

// ─────────────────────────────────────────────────────────────────────────────
// 半截形态矩阵：take-*.bin / incoming-*.part / snap-N.tmp / 缺 MANIFEST / retired
// 一律不是正式代；CleanupBroken 统一回收。
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, HalfWrittenFormsAreIgnoredAndCleaned) {
  const auto dir = TempDir("half_forms");
  std::filesystem::create_directories(dir);
  SnapshotStore store{dir};
  std::string error;
  ASSERT_TRUE(store.Save(4, 1, std::vector<char>{'v', '4'}, &error)) << error;

  const auto tmp_dir = std::filesystem::path(dir) / "snap-5.tmp";
  const auto missing_manifest = std::filesystem::path(dir) / "snap-6";
  const auto retired = std::filesystem::path(dir) / "snap-5.retired-1";
  const auto take_file = std::filesystem::path(dir) / "take-7.bin";
  const auto incoming_file = std::filesystem::path(dir) / "incoming-8.part";
  std::filesystem::create_directories(tmp_dir);
  std::filesystem::create_directories(missing_manifest);
  std::filesystem::create_directories(retired);
  {
    std::ofstream out(tmp_dir / "state.bin", std::ios::binary);
    out << "half";
    std::ofstream state_out(missing_manifest / "state.bin", std::ios::binary);
    state_out << "half";
    std::ofstream retired_out(retired / "state.bin", std::ios::binary);
    retired_out << "half";
    std::ofstream take_out(take_file, std::ios::binary);
    take_out << "half";
    std::ofstream incoming_out(incoming_file, std::ios::binary);
    incoming_out << "half";
  }

  EXPECT_EQ(store.LatestIndex(), 4) << "半截形态不得被当成正式代";
  EXPECT_EQ(store.GenerationCount(), 1U);
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 4);
  EXPECT_EQ(loaded, (std::vector<char>{'v', '4'}));

  EXPECT_EQ(store.CleanupBroken(), 5U) << "CleanupBroken 必须清掉 tmp/缺 MANIFEST/retired/take/incoming";
  EXPECT_FALSE(std::filesystem::exists(tmp_dir));
  EXPECT_FALSE(std::filesystem::exists(missing_manifest));
  EXPECT_FALSE(std::filesystem::exists(retired));
  EXPECT_FALSE(std::filesystem::exists(take_file));
  EXPECT_FALSE(std::filesystem::exists(incoming_file));
  EXPECT_EQ(store.LatestIndex(), 4);
}

// ─────────────────────────────────────────────────────────────────────────────
// S-1 真崩：序列化完成、发布之前崩 → 残留 take-* 不是快照；旧代 + WAL 重放正确
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, CrashDuringSnapshotSerializeKeepsOldGenerationUsable) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("crash_s1");
  CrashChildSpec spec;
  spec.point = CrashPointId::kS1;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "snapshot_s1"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "snapshot-s1";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  // 重启：快照仍是 snap-1、WAL 完整（1..2）；恢复后状态 = 快照 + 尾部（未提交的 2 等待 leader 追认）。
  SnapshotRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/false)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 1) << "S-1：未发布的新代不得出现";
  EXPECT_EQ(rig.Node().LogSize(), 2) << "WAL 里的尾部必须完整保留";
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_FALSE(rig.Kv().Has("b")) << "尾部（第 2 条）未提交，重启后不能提前 apply";
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 2, 1, 2, {})).success);
  EXPECT_EQ(rig.Kv().Get("b"), "2") << "leader 追认提交点后尾部可重放";
}

// ─────────────────────────────────────────────────────────────────────────────
// S-2 真崩：tmp 已写 state.bin、MANIFEST/rename 未完成 → Scan 忽略 .tmp，旧代可用
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, CrashDuringSnapshotPublishIgnoresHalfGeneration) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("crash_s2");
  CrashChildSpec spec;
  spec.point = CrashPointId::kS2;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "snapshot_s2"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "snapshot-s2";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  SnapshotStore store{snap_dir};
  EXPECT_EQ(store.LatestIndex(), 1) << "S-2：半截 .tmp 不是正式代";
  EXPECT_EQ(store.GenerationCount(), 1U);
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  std::string error;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 1);
  EXPECT_EQ(loaded, (std::vector<char>{'o', 'l', 'd'}));
  EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(snap_dir) / "snap-2.tmp"))
      << "崩溃现场应留下半截 tmp（用于清理验证）";
  EXPECT_GE(store.CleanupBroken(), 1U);
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(snap_dir) / "snap-2.tmp"));
  ASSERT_TRUE(store.Save(2, 1, std::vector<char>{'n', 'e', 'w'}, &error)) << error;
  EXPECT_EQ(store.LatestIndex(), 2) << "清理后可继续发布新一代";
}

// ─────────────────────────────────────────────────────────────────────────────
// S-3 真崩：rename 已发布、旧代未清理 → 新代可用；下次 Save 收敛到 keep 代
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, CrashAfterPublishBeforeGcUsesNewGeneration) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("crash_s3");
  CrashChildSpec spec;
  spec.point = CrashPointId::kS3;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "snapshot_s3"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "snapshot-s3";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  SnapshotStore store{snap_dir};
  EXPECT_EQ(store.LatestIndex(), 3) << "S-3：rename 已发布的新代必须是最新代";
  EXPECT_EQ(store.GenerationCount(), 3U) << "崩溃现场允许超过 keep 代（尚未 GC）";
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  std::string error;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 3);
  EXPECT_EQ(loaded, (std::vector<char>{'c'}));
  // 下一次 Save 收敛：只保留最近两代（3/4）。
  ASSERT_TRUE(store.Save(4, 1, std::vector<char>{'d'}, &error)) << error;
  EXPECT_EQ(store.LatestIndex(), 4);
  EXPECT_EQ(store.GenerationCount(), 2U) << "S-3：旧代由下一次 Save 的 CleanupOlderThan 收敛";
}

// ─────────────────────────────────────────────────────────────────────────────
// S-4 真崩：快照已发布、WAL 未回收 → 重启跳过 WAL 前缀，状态 = 快照 + 尾部
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, CrashBetweenSnapshotPublishAndWalCompaction) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("crash_s4");
  CrashChildSpec spec;
  spec.point = CrashPointId::kS4;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "snapshot_s4"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "snapshot-s4";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  SnapshotRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/false)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 2) << "S-4：publish 已落盘";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 2) << "恢复 base = 快照下标";
  EXPECT_EQ(rig.Node().LogSize(), 2);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_EQ(rig.Kv().Get("b"), "2");
  EXPECT_EQ(rig.Wal().RecordCount(), 2U) << "S-4：WAL 前缀未回收（重启后被 base 跳过）";
  EXPECT_EQ(rig.Wal().BaseIndex(), 2);

  // 继续提交：新条目从 base+1 开始；再重启验证下标连续。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 2, 1, 3, {MakeEntry(1, 3, "c=3")})).success);
  EXPECT_EQ(rig.Kv().Get("c"), "3");
  SnapshotRig restarted;
  ASSERT_TRUE(restarted.Build(dir, /*reset=*/false)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 3) << "S-4：快照 base 2 + WAL 尾部 3 必须连续";
  restarted.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {}));
  EXPECT_EQ(restarted.Kv().Get("c"), "3");
}

// ─────────────────────────────────────────────────────────────────────────────
// S-5 真崩：WAL 回收中途（部分旧段已删、base/manifest 未更新）
// → 恢复必须自洽（快照 base + 目录真实段）或拒绝启动；不允许静默错恢复。
// ─────────────────────────────────────────────────────────────────────────────
TEST(SnapshotAtomicityTest, CrashMidWalTruncationEitherRecoversOrRefuses) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("crash_s5");
  CrashChildSpec spec;
  spec.point = CrashPointId::kS5;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "snapshot_s5"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "snapshot-s5";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  // 优先自洽恢复；若实现选择 fail-fast，则必须给出明确错误（doc34：拒绝启动优于静默错恢复）。
  SnapshotRig rig;
  const bool recovered = rig.Build(dir, /*reset=*/false);
  if (!recovered) {
    EXPECT_FALSE(rig.Error().empty()) << "拒绝启动必须带原因";
    GTEST_SKIP() << "S-5：本实现选择 fail-fast（允许）：" << rig.Error();
  }
  EXPECT_EQ(rig.Store().LatestIndex(), 4) << "S-5：publish 已落盘（快照 4）";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 4);
  EXPECT_EQ(rig.Kv().Get("k1"), "v1");
  EXPECT_EQ(rig.Kv().Get("k4"), "v4");
  EXPECT_EQ(rig.Wal().RecordCount(), 1U) << "只剩活动段里的 1 条物理记录（其余旧段已删）";
  EXPECT_EQ(rig.Wal().BaseIndex(), 4);

  // 关键：恢复后新追加的条目不能被"隐式下标"错位（下一次重启仍连续）。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 4, 1, 5, {MakeEntry(1, 5, "k5=v5")})).success);
  SnapshotRig restarted;
  ASSERT_TRUE(restarted.Build(dir, /*reset=*/false)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 5) << "S-5：恢复后追加的下标必须连续（无错位）";
  restarted.Node().AppendEntries(MakeAppendEntries(1, 5, 1, 5, {}));
  EXPECT_EQ(restarted.Kv().Get("k5"), "v5");
}

}  // namespace bustub::replica::test
