//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// install_atomicity_test.cpp
//
// Identification: test/recovery/install_atomicity_test.cpp
//
// 方向一 C4（docs/整合/33 W4 / docs/整合/34 §5 I 类）：InstallSnapshot 失败语义与原子性。
//
// 覆盖：
//   1. 成功路径顺序契约：restore → publish → install_base；只有 install_base 成功之后
//      才回 `reply.success=true` 并推进 base/WAL/snapshot_index；重装幂等。
//   2. **安装失败 fence（不可继续服务）**：restore 已经成功（内存状态机已是新快照状态）
//      之后 WAL reset 失败 = 半安装 → Propose/Query/AppendEntries/InstallSnapshot 全部拒绝，
//      直到进程重启（重启由 RecoverFromWal 以磁盘为真相恢复）。publish 失败则回滚状态机、
//      不 fence（磁盘/内存都没推进）。
//   3. I-1…I-7 真崩（fork + `_exit(9)`）：
//        I-1 staging 写入中途、I-2 staging 完整未 restore、I-3 restore 后未 publish、
//        I-4 publish 后未 install_base（**最危险窗口**）、I-5 install_base 内 WAL reset 中途、
//        I-6 install_base 后 reply 前、I-7 v1 全量 log 已 reset、WAL reset 未执行。
//      每个点的父进程断言对应 doc34 §5 的"期望恢复状态"。
//
// 平台：真崩用例 Windows 上 harness 不支持 → GTEST_SKIP（doc33 §5.3）；软失败/fence 用例跨平台。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

#include "../support/crash_harness.h"
#include "../support/crash_point.h"
#include "replication/client_messages.h"
#include "replication/crc32.h"
#include "replication/fault_injection.h"
#include "replication/raft_messages.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

namespace bustub::replica::test {

namespace {

using replication::Crc32;
using replication::FaultPlan;
using replication::FaultyWalStorage;
using replication::KvStateMachine;
using replication::RaftDeps;
using replication::RaftNode;
using replication::SnapshotChunkReply;
using replication::SnapshotChunkRequest;
using replication::SnapshotContext;
using replication::SnapshotFile;
using replication::SnapshotRequest;
using replication::SnapshotService;
using replication::SnapshotStore;
using replication::SnapshotTestStage;
using replication::StateMachineHost;
using replication::WalEntry;
using replication::WalLog;
using replication::WalLogTestStage;
using replication::WalStorage;
using replication::WalWriter;

constexpr const char *kChildScenarioEnv = "BUSTUB_INSTALL_ATOMICITY_SCENARIO";
constexpr const char *kChildWorkDirEnv = "BUSTUB_INSTALL_ATOMICITY_WORK_DIR";
constexpr const char *kChildTestFilter = "InstallAtomicityTest.ChildCrashWorkload";
constexpr const char *kWindowsSkipNote =
    "Windows：真崩用例需要 POSIX fork/exec harness；按 doc33 §5.3 登记平台差异，软失败/fence 语义仍覆盖";
constexpr std::size_t kChunkBytes = 8;  // 小块传输，保证多块且能落在"中途"窗口

auto GetEnv(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_install_atomicity" / name;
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
  request.leader_id = 5;
  request.prev_log_index = prev_index;
  request.prev_log_term = prev_term;
  request.leader_commit = commit;
  request.entries = std::move(entries);
  return request;
}

/** 快照 payload：a=1,b=2,c=3 的 Kv 状态（对应 last_index=3）。 */
auto MakeSnapshotState() -> std::vector<char> {
  KvStateMachine leader;
  leader.Apply(MakeEntry(1, 1, "a=1"));
  leader.Apply(MakeEntry(1, 2, "b=2"));
  leader.Apply(MakeEntry(1, 3, "c=3"));
  std::vector<char> state;
  EXPECT_TRUE(leader.Serialize(&state));
  return state;
}

auto MakeChunk(const std::vector<char> &state, std::uint64_t offset, std::size_t size, int last_index, int last_term)
    -> SnapshotChunkRequest {
  SnapshotChunkRequest request;
  request.term = 1;
  request.leader_id = 5;
  request.last_index = last_index;
  request.last_term = last_term;
  request.total_bytes = state.size();
  request.offset = offset;
  request.data.assign(state.begin() + static_cast<std::ptrdiff_t>(offset),
                      state.begin() + static_cast<std::ptrdiff_t>(offset + size));
  request.chunk_crc = Crc32(request.data.data(), request.data.size());
  return request;
}

// ── 探针：安装 stage → crash 点（与 doc34 §5 对应）──────────────────────────────
auto InstallStageToCrashPoint(SnapshotTestStage stage) -> std::optional<CrashPointId> {
  switch (stage) {
    case SnapshotTestStage::kInstallStageStart:
      return CrashPointId::kI1;
    case SnapshotTestStage::kInstallChunkWritten:
      return CrashPointId::kI1;
    case SnapshotTestStage::kInstallBeforeRestore:
      return CrashPointId::kI2;
    case SnapshotTestStage::kInstallAfterRestore:
      return CrashPointId::kI3;
    case SnapshotTestStage::kInstallAfterPublish:
      return CrashPointId::kI4;
    case SnapshotTestStage::kInstallAfterInstallBase:
      return CrashPointId::kI6;
    default:
      return std::nullopt;  // S-1/S-4 在 snapshot_atomicity_test
  }
}

auto InstallWalStageToCrashPoint(WalLogTestStage stage) -> std::optional<CrashPointId> {
  switch (stage) {
    case WalLogTestStage::kResetSegmentsRemoved:
    case WalLogTestStage::kResetNewSegmentCreated:
      return CrashPointId::kI5;
    case WalLogTestStage::kTruncateSegmentsRemoved:
      return std::nullopt;  // S-5 在 snapshot_atomicity_test
  }
  return std::nullopt;
}

void CrashInstallStage(SnapshotTestStage stage) {
  const auto point = InstallStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

void CrashInstallWalStage(WalLogTestStage stage) {
  const auto point = InstallWalStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

/** v1 全量安装的 stage 1/2/3 都对应 I-7（内存 log 已 reset、落盘/WAL reset 未完成）。 */
void CrashV1InstallStage(int stage) {
  (void)stage;
  MaybeCrash(CrashPointId::kI7);
}

/**
 * 安装线 rig：真实 WalLog(+可选故障装饰器) / SnapshotStore / StateMachineHost / RaftNode /
 * SnapshotService，按 ReplicaServer 生产装配同一套回调接线；不跑 raft 线程、不开端口。
 *
 * 成员声明顺序 = 析构逆序契约：kv_ 最后析构；faulty_ 先于 writer_ 声明，保证 writer 先停。
 */
class InstallRig {
 public:
  InstallRig() = default;
  InstallRig(const InstallRig &) = delete;
  auto operator=(const InstallRig &) -> InstallRig & = delete;

  auto Build(const std::string &base, bool reset, std::size_t segment_entries = 2,
             SnapshotFile *snapshot_file = nullptr) -> bool {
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
      node_->CompactRaftLog(index);
      return true;
    };
    context.compact_wal = [this](int index) { return node_->CompactWal(index); };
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
    deps.snapshot_file = snapshot_file;
    node_->Deps() = deps;
    node_->SetNodeId(0);
    node_->SetElectionTimeoutMs(200);
    node_->SetHeartbeatMs(50);
    node_->SetClusterPorts(std::vector<int>{1});

    if (!node_->RecoverFromWal(&error)) {
      error_ = "recover: " + error;
      return false;
    }
    return true;
  }

  /** 让 `WalWriter` 底下的 WalStorage 在第 1 次 Reset 时注入失败（I-5 失败语义）。 */
  auto EnableResetFailure() -> bool {
    if (writer_ != nullptr) {
      writer_->Stop();
      writer_.reset();
    }
    FaultPlan plan;
    plan.fail_reset_at = 1;
    faulty_ = std::make_unique<FaultyWalStorage>(wal_.get(), plan);
    node_->Deps().wal_storage = faulty_.get();
    writer_ = std::make_unique<WalWriter>(faulty_.get());
    node_->Deps().wal_writer = writer_.get();
    std::string error;
    if (!writer_->Start(&error)) {
      error_ = "restart writer: " + error;
      return false;
    }
    return true;
  }

  /** 安装类探针（service stage + WAL reset 中途；env 决定哪个点真崩）。 */
  void InstallCrashHooks() {
    context_.test_stage = &CrashInstallStage;
    service_->SetContext(context_);
    wal_->SetTestResetHook(&CrashInstallWalStage);
  }

  /** v1 全量安装探针（RaftTestHooks::on_install_stage）。 */
  void InstallV1CrashHook() { node_->Deps().test_hooks.on_install_stage = &CrashV1InstallStage; }

  auto Node() -> RaftNode & { return *node_; }
  auto Store() -> SnapshotStore & { return *store_; }
  auto Service() -> SnapshotService & { return *service_; }
  auto Storage() -> WalStorage & {
    if (faulty_ != nullptr) {
      return *faulty_;
    }
    return *wal_;
  }
  auto Kv() -> KvStateMachine & { return kv_; }
  auto Error() const -> const std::string & { return error_; }
  auto SnapDir() const -> const std::string & { return snap_dir_; }

 private:
  std::string base_;
  std::string wal_dir_;
  std::string snap_dir_;
  std::string error_;
  KvStateMachine kv_;
  std::unique_ptr<WalLog> wal_;
  std::unique_ptr<SnapshotStore> store_;
  std::unique_ptr<StateMachineHost> host_;
  std::unique_ptr<FaultyWalStorage> faulty_;
  std::unique_ptr<WalWriter> writer_;
  std::unique_ptr<RaftNode> node_;
  std::unique_ptr<SnapshotService> service_;
  SnapshotContext context_;
};

/** follower 预置：本地只有 1 条已提交日志（a=1），快照点 3 比它新。 */
auto SeedFollowerLog(InstallRig *rig) -> bool {
  return rig->Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, {MakeEntry(1, 1, "a=1")})).success &&
         rig->Node().LastApplied() == 1;
}

/** 把整份快照按 `kChunkBytes` 一块块发给 SnapshotService（直接调内部服务，不经 socket）。
 *
 * `require_success=true`：任何一块失败都返回 false（正常/崩溃前路径）；
 * `require_success=false`：允许最后一块失败（fence/publish-failure 用例需要收失败 reply）。
 */
auto SendAllChunks(InstallRig *rig, const std::vector<char> &state, int last_index, int last_term, std::size_t stop_after,
                   SnapshotChunkReply *last_reply, bool require_success = true) -> bool {
  std::uint64_t offset = 0;
  std::size_t chunk = 0;
  while (offset < state.size() && chunk < stop_after) {
    const auto size = std::min<std::uint64_t>(kChunkBytes, state.size() - offset);
    const auto reply = rig->Service().InstallChunk(MakeChunk(state, offset, size, last_index, last_term));
    *last_reply = reply;
    if (!reply.success) {
      return !require_success;
    }
    offset += size;
    chunk++;
  }
  return true;
}

auto ChildWorkDir() -> std::string {
  const auto dir = GetEnv(kChildWorkDirEnv);
  EXPECT_FALSE(dir.empty()) << "子进程缺少环境变量 " << kChildWorkDirEnv;
  return dir;
}

/** 跑完 install 场景后仍未崩 → 用例 FAIL（不允许"没崩却算通过"）。 */
void ReportMiss(const std::string &scenario) {
  FAIL() << "崩溃点未命中：scenario=" << scenario << " BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv);
  std::abort();
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// 子进程工作负载：只由 CrashHarness 以 --gtest_filter=... 调度；直接跑时跳过。
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, ChildCrashWorkload) {
  const auto scenario = GetEnv(kChildScenarioEnv);
  if (scenario.empty()) {
    GTEST_SKIP() << "child-only：本用例只由 CrashHarness 以 --gtest_filter=" << kChildTestFilter << " 调度";
  }
  const auto dir = GetEnv(kChildWorkDirEnv);
  ASSERT_FALSE(dir.empty()) << "子进程缺少环境变量 " << kChildWorkDirEnv;

  if (scenario == "install_i7") {
    // I-7（v1 全量）：内存 log 已 ResetToBase、SnapshotFile/WAL 都还没落盘。
    const auto v1_path = (std::filesystem::path(dir) / "v1.snapshot").string();
    SnapshotFile snapshot_file{v1_path};
    InstallRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true, /*segment_entries=*/2, &snapshot_file)) << rig.Error();
    ASSERT_TRUE(SeedFollowerLog(&rig));
    rig.InstallV1CrashHook();
    SnapshotRequest request;
    request.last_index = 2;
    request.last_term = 1;
    request.entries = {MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2")};
    (void)rig.Node().InstallSnapshot(request);
    ReportMiss(scenario);
  }

  InstallRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
  ASSERT_TRUE(SeedFollowerLog(&rig));
  const auto state = MakeSnapshotState();
  const int last_index = 3;
  const int last_term = 1;

  if (scenario == "install_i1") {
    // I-1：第一块正常写入后装上探针，第二块写完即崩（staging 半截）。
    SnapshotChunkReply reply;
    ASSERT_TRUE(SendAllChunks(&rig, state, last_index, last_term, /*stop_after=*/1, &reply));
    rig.InstallCrashHooks();
    (void)rig.Service().InstallChunk(MakeChunk(state, kChunkBytes, std::min<std::size_t>(kChunkBytes, state.size() - kChunkBytes),
                                               last_index, last_term));
    ReportMiss(scenario);
  }

  rig.InstallCrashHooks();
  SnapshotChunkReply reply;
  (void)SendAllChunks(&rig, state, last_index, last_term, /*stop_after=*/SIZE_MAX, &reply);
  ReportMiss(scenario);
}

// ─────────────────────────────────────────────────────────────────────────────
// 成功路径：restore → publish → install_base 全部成功后才 reply.success；重装幂等
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, InstallSuccessPublishesThenAdvancesBase) {
  InstallRig rig;
  const auto dir = TempDir("install_success");
  ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
  ASSERT_TRUE(SeedFollowerLog(&rig));
  ASSERT_EQ(rig.Node().LogSize(), 1);
  EXPECT_EQ(rig.Store().LatestIndex(), 0);

  const auto state = MakeSnapshotState();
  SnapshotChunkReply reply;
  ASSERT_TRUE(SendAllChunks(&rig, state, /*last_index=*/3, /*last_term=*/1, /*stop_after=*/SIZE_MAX, &reply));
  ASSERT_TRUE(reply.installed) << "最后一块应返回 installed";
  EXPECT_EQ(rig.Store().LatestIndex(), 3) << "install_base 之前 publish 已落一代";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 3) << "install_base 成功后才推进 base";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Node().LastApplied(), 3);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_EQ(rig.Kv().Get("b"), "2");
  EXPECT_EQ(rig.Kv().Get("c"), "3");
  EXPECT_EQ(rig.Storage().BaseIndex(), 3) << "install_base 必须 reset WAL 到快照 base";
  EXPECT_FALSE(rig.Node().InstallFenced()) << "成功安装不得 fence";
  EXPECT_EQ(rig.Service().Index(), 3);

  // 重装幂等：本地日志已不落后 → 直接成功，不重复写代。
  SnapshotChunkReply again;
  ASSERT_TRUE(SendAllChunks(&rig, state, 3, 1, SIZE_MAX, &again));
  EXPECT_TRUE(again.success);
  EXPECT_TRUE(again.installed);
  EXPECT_EQ(rig.Store().GenerationCount(), 1U);
  EXPECT_EQ(rig.Store().LatestIndex(), 3);
}

// ─────────────────────────────────────────────────────────────────────────────
// I-5 失败语义：restore 后 WAL reset 失败 → 必须 fence（不可继续服务）；重启恢复
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, InstallBaseFailureFencesNodeUntilRestart) {
  const auto dir = TempDir("install_fence");
  // 真实重启语义：模拟"进程退出 → 重新拉起"时必须先让旧 rig 析构，释放它持有的 WAL 句柄。
  // Windows 上 fopen 打开的旧段在句柄未关闭时 DeleteFile 会 sharing violation；不释放就
  // 再建一个 rig 等于"两个进程同时打开同一 WAL 目录"，不是本用例要覆盖的产品场景
  // （P0-1：真正删不掉旧段时的正确行为是 Reset 返回失败 → 恢复 FENCE，见
  // WalLogTest.ResetRemoveFailure*；不允许静默忽略删除失败留下 wal hole）。
  {
    InstallRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(SeedFollowerLog(&rig));
    ASSERT_TRUE(rig.EnableResetFailure());

    const auto state = MakeSnapshotState();
    SnapshotChunkReply reply;
    ASSERT_TRUE(SendAllChunks(&rig, state, 3, 1, SIZE_MAX, &reply, /*require_success=*/false))
        << "install_base 失败发生在最后一块（fence 用例允许失败 reply）";
    EXPECT_FALSE(reply.success) << "install_base 失败不得回 ACK success";
    EXPECT_FALSE(reply.installed);
    EXPECT_EQ(rig.Store().LatestIndex(), 3) << "publish 已完成（失败发生在 install_base）";
    EXPECT_GE(rig.Node().PersistErrors(), 1) << "install_base 失败必须计 persist_errors";

    // fence：不可继续服务（写/读/入站日志/后续安装全部拒绝），直到重启。
    ASSERT_TRUE(rig.Node().InstallFenced()) << "restore 后 WAL reset 失败必须进入 fence";
    EXPECT_FALSE(rig.Node().InstallFenceReason().empty());
    const auto propose = rig.Node().Propose("x=1", 77);
    EXPECT_FALSE(propose.success) << "fence 后不得接受客户端写";
    replication::QueryRequest query;
    query.term = rig.Node().Term();
    query.key = "a";
    const auto query_reply = rig.Node().Query(query);
    EXPECT_FALSE(query_reply.success) << "fence 后不得接受客户端读";
    EXPECT_EQ(query_reply.read_index, -1) << "fence 读失败不得泄漏读点";
    EXPECT_FALSE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {})).success)
        << "fence 后不得接受入站 AppendEntries";
    SnapshotRequest v1;
    v1.last_index = 4;
    v1.last_term = 1;
    v1.entries = {MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2"), MakeEntry(1, 3, "c=3"), MakeEntry(1, 4, "d=4")};
    EXPECT_FALSE(rig.Node().InstallSnapshot(v1).success) << "fence 后不得继续安装";
    // fence 期间快照生成/分块安装也必须拒绝（防止把半安装状态固化进正式代）。
    EXPECT_EQ(rig.Service().TakeSnapshot(), -1) << "fence 后不得生成快照";
    const auto chunk = MakeChunk(MakeSnapshotState(), 0, kChunkBytes, 3, 1);
    const auto chunk_reply = rig.Service().InstallChunk(chunk);
    EXPECT_FALSE(chunk_reply.success) << "fence 后不得继续分块安装";
  }  // 旧进程退出：writer/node/wal 的句柄全部关闭

  // 重启：磁盘为真相。快照 3 已 publish，WAL 未 reset → RecoverFromWal 自洽恢复。
  {
    InstallRig restarted;
    ASSERT_TRUE(restarted.Build(dir, /*reset=*/false)) << restarted.Error();
    EXPECT_FALSE(restarted.Node().InstallFenced()) << "重启后 fence 必须清除";
    EXPECT_EQ(restarted.Store().LatestIndex(), 3);
    EXPECT_EQ(restarted.Node().SnapshotBaseIndex(), 3);
    EXPECT_EQ(restarted.Kv().Get("a"), "1");
    EXPECT_EQ(restarted.Kv().Get("b"), "2");
    EXPECT_EQ(restarted.Kv().Get("c"), "3");

    // 恢复后可继续服务：追加新条目。
    ASSERT_TRUE(restarted.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 4, {MakeEntry(1, 4, "d=4")})).success);
    EXPECT_EQ(restarted.Kv().Get("d"), "4");
  }  // 第二次退出

  // 第二次重启：验证下标连续（同样先释放上一进程的句柄）。
  InstallRig again;
  ASSERT_TRUE(again.Build(dir, /*reset=*/false)) << again.Error();
  EXPECT_EQ(again.Node().LogSize(), 4);
}

// ─────────────────────────────────────────────────────────────────────────────
// publish 失败：回滚状态机、不推进 base、不 fence；重试可成功
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, InstallPublishFailureRollsBackWithoutFence) {
  InstallRig rig;
  const auto dir = TempDir("install_publish_fail");
  ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
  ASSERT_TRUE(SeedFollowerLog(&rig));

  const auto state = MakeSnapshotState();
  rig.Store().SetFaultInjection(1);  // 下一次 SaveFromFile 失败（publish 之前 restore 已成功）
  SnapshotChunkReply reply;
  ASSERT_TRUE(SendAllChunks(&rig, state, 3, 1, SIZE_MAX, &reply, /*require_success=*/false))
      << "publish 失败发生在最后一块（允许失败 reply）";
  EXPECT_FALSE(reply.success) << "publish 失败不得回 ACK success";
  EXPECT_EQ(rig.Store().LatestIndex(), 0) << "publish 失败不得留下正式代";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 0) << "publish 失败不得推进 base";
  EXPECT_FALSE(rig.Node().InstallFenced()) << "publish 失败（restore 已回滚）不需要 fence，可重试";
  EXPECT_EQ(rig.Kv().Get("a"), "1") << "restore 已回滚到安装前状态机";
  EXPECT_FALSE(rig.Kv().Has("c"));

  // 重试：注入已用尽 → 成功。
  SnapshotChunkReply retried;
  ASSERT_TRUE(SendAllChunks(&rig, state, 3, 1, SIZE_MAX, &retried));
  EXPECT_TRUE(retried.installed);
  EXPECT_EQ(rig.Store().LatestIndex(), 3);
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 3);
  EXPECT_FALSE(rig.Node().InstallFenced());
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩父进程：I-1 / I-2 —— staging 半截不被当成快照；本地日志/WAL 不变
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, CrashDuringStagingLeavesLocalLogIntact) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  for (const auto &[point, scenario, tag] :
       std::vector<std::tuple<CrashPointId, std::string, std::string>>{{CrashPointId::kI1, "install_i1", "install-s1"},
                                                                      {CrashPointId::kI2, "install_i2", "install-s2"}}) {
    const auto dir = TempDir(tag);
    CrashChildSpec spec;
    spec.point = point;
    spec.action = CrashAction::kExit;
    spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
    spec.env = {{kChildScenarioEnv, scenario}, {kChildWorkDirEnv, dir}};
    spec.timeout = std::chrono::seconds(60);
    spec.tag = tag;
    CrashChildResult result;
    ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

    InstallRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/false)) << rig.Error();
    EXPECT_EQ(rig.Store().LatestIndex(), 0) << scenario << "：staging 未完整，不得产生正式代";
    EXPECT_EQ(rig.Node().LogSize(), 1) << scenario << "：本地日志不变";
    EXPECT_EQ(rig.Storage().RecordCount(), 1U) << scenario << "：本地 WAL 不变";
    EXPECT_FALSE(rig.Node().InstallFenced());
    // staging 残留（incoming-*.part）不是正式代，但可由 CleanupBroken 回收。
    EXPECT_GE(rig.Store().CleanupBroken(), 1U) << scenario << "：staging 残留应被 CleanupBroken 清理";
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩父进程：I-3 —— restore 成功、publish 未执行 → 重启丢弃内存状态，从旧 WAL 恢复
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, CrashAfterRestoreBeforePublishDiscardsInMemoryState) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("install_i3");
  CrashChildSpec spec;
  spec.point = CrashPointId::kI3;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "install_i3"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "install-i3";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  InstallRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/false)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 0) << "I-3：未 publish 不得出现正式代";
  EXPECT_EQ(rig.Node().LogSize(), 1) << "I-3：本地日志未丢";
  EXPECT_EQ(rig.Storage().RecordCount(), 1U);
  EXPECT_FALSE(rig.Node().InstallFenced());
  EXPECT_FALSE(rig.Kv().Has("c")) << "I-3：重启后内存状态（新快照状态）被丢弃，回到旧状态";
  // leader 追认本地日志后状态正确。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 1, {})).success);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩父进程：I-4 —— publish 成功、install_base 未执行（最危险窗口）
// → 重启按快照 base 自洽恢复，本地 WAL 前缀被跳过
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, CrashAfterPublishBeforeInstallBaseRecoversConsistently) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("install_i4");
  CrashChildSpec spec;
  spec.point = CrashPointId::kI4;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "install_i4"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "install-i4";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  InstallRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/false)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 3) << "I-4：publish 已落盘";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 3) << "I-4：RecoverFromWal 必须采用 store 的 base";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_EQ(rig.Kv().Get("b"), "2");
  EXPECT_EQ(rig.Kv().Get("c"), "3") << "I-4：状态机 = 已发布快照";
  EXPECT_FALSE(rig.Node().InstallFenced()) << "重启后必须可继续服务";
  // WAL 物理位置必须被修复到 base 之后（否则下一次重启会把新记录当成"已被快照覆盖"）。
  EXPECT_GE(rig.Storage().NextAppendIndex(), 4);  // 由 RaftNode::RecoverFromWal 的 rebase 修复

  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 4, {MakeEntry(1, 4, "d=4")})).success);
  EXPECT_EQ(rig.Kv().Get("d"), "4");
  InstallRig restarted;
  ASSERT_TRUE(restarted.Build(dir, /*reset=*/false)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 4) << "I-4：publish 后崩溃 + 继续写入，下标必须连续";
  restarted.Node().AppendEntries(MakeAppendEntries(1, 4, 1, 4, {}));
  EXPECT_EQ(restarted.Kv().Get("d"), "4");
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩父进程：I-5 —— install_base 内 WAL reset 中途崩 → 半重置现场必须自洽恢复
// （快照 base 覆盖旧 WAL；恢复把物理位置 rebase 到 base，后续追加不错位）
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, CrashMidWalResetDuringInstallBaseRecoversConsistently) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("install_i5");
  CrashChildSpec spec;
  spec.point = CrashPointId::kI5;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "install_i5"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "install-i5";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  InstallRig rig;
  const bool recovered = rig.Build(dir, /*reset=*/false);
  if (!recovered) {
    // fail-fast 也是 doc34 I-5 允许的语义（拒绝启动优于静默错恢复），但必须带原因。
    EXPECT_FALSE(rig.Error().empty());
    GTEST_SKIP() << "I-5：本实现选择 fail-fast（允许）：" << rig.Error();
  }
  EXPECT_EQ(rig.Store().LatestIndex(), 3) << "I-5：publish 已落盘";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 3);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_EQ(rig.Kv().Get("b"), "2");
  EXPECT_EQ(rig.Kv().Get("c"), "3");
  EXPECT_GE(rig.Storage().NextAppendIndex(), 4) << "I-5：半重置 WAL 必须被 rebase 到快照 base";

  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 4, {MakeEntry(1, 4, "d=4")})).success);
  EXPECT_EQ(rig.Kv().Get("d"), "4");
  InstallRig restarted;
  ASSERT_TRUE(restarted.Build(dir, /*reset=*/false)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 4) << "I-5：恢复后追加的条目不能被隐式下标错位";
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩父进程：I-6 —— install_base 成功、reply 未发出 → 重启一致；重装幂等
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, CrashAfterInstallBaseBeforeReplyIsIdempotent) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("install_i6");
  CrashChildSpec spec;
  spec.point = CrashPointId::kI6;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "install_i6"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "install-i6";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  InstallRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/false)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 3);
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 3);
  EXPECT_EQ(rig.Kv().Get("c"), "3");
  EXPECT_FALSE(rig.Node().InstallFenced());
  // leader 重发安装：本地日志已 >= 快照点 → 幂等成功。
  const auto state = MakeSnapshotState();
  SnapshotChunkReply again;
  ASSERT_TRUE(SendAllChunks(&rig, state, 3, 1, SIZE_MAX, &again));
  EXPECT_TRUE(again.success);
  EXPECT_TRUE(again.installed);
  EXPECT_EQ(rig.Store().GenerationCount(), 1U);
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩父进程：I-7 —— v1 全量安装：内存 log 已 reset、SnapshotFile/WAL 未落盘
// → 重启回到安装前状态（磁盘为真相），不允许"内存新、磁盘旧"被当作成功
// ─────────────────────────────────────────────────────────────────────────────
TEST(InstallAtomicityTest, CrashV1InstallAfterResetBeforeWalReset) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("install_i7");
  CrashChildSpec spec;
  spec.point = CrashPointId::kI7;
  spec.action = CrashAction::kExit;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "install_i7"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  spec.tag = "install-i7";
  CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  const auto v1_path = (std::filesystem::path(dir) / "v1.snapshot").string();
  SnapshotFile snapshot_file{v1_path};
  InstallRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/false, /*segment_entries=*/2, &snapshot_file)) << rig.Error();
  EXPECT_FALSE(snapshot_file.Exists()) << "I-7：SnapshotFile 未落盘";
  EXPECT_EQ(rig.Node().LogSize(), 1) << "I-7：旧 WAL 日志未丢（内存 reset 已随崩溃丢弃）";
  EXPECT_EQ(rig.Storage().RecordCount(), 1U);
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 0);
  EXPECT_FALSE(rig.Node().InstallFenced());
  // leader 追认后旧状态可恢复（a=1）。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 1, {})).success);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
}

}  // namespace bustub::replica::test
