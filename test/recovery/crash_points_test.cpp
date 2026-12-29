//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crash_points_test.cpp
//
// Identification: test/recovery/crash_points_test.cpp
//
// 方向一 C5（docs/整合/33 W5 / docs/整合/34 §2–§6、§10.1）：P/F/S/I/A 共 28 个崩溃点的
// **统一真崩矩阵**。每个崩溃点一个 TEST：`fork` + `execv` 同一测试二进制、在钩子处
// `_exit(9)`（跳过全部析构/close/flush，等价 kill -9 / 掉电），父进程用同一工作目录
// "重启恢复"并按 doc34 的"期望恢复状态"逐条断言。**不存在"子进程没崩却算通过"**：
// CrashHarness::RunAndValidate 校验"确实按 kExit 退出码 9 终止"，父用例另断言 stderr
// 命中 `[crash-point] hit <POINT>`；`ChildCrashWorkload` 若跑完未崩会直接 FAIL。
//
// ── 28 点 × 测试名 × 真崩状态（本文件即 doc34 §7 覆盖表的可执行版本）───────────────
//
// | 区 | 点   | 本文件用例（真崩边界）                                              |
// |----|------|----------------------------------------------------------------------|
// | P  | P-1  | CrashProposeBeforeWalAppendLosesOnlyThatRecord（before_wal_append）  |
// | P  | P-2  | CrashProposeMidGroupCommitKeepsPriorRecords（WalWriter IO 线程）     |
// | P  | P-3  | CrashProposeAfterFsyncBeforePersistedIndexKeepsRecord（after_wal）   |
// | P  | P-4  | CrashProposeDuringReplicationDoesNotViolateLeaderCompleteness（等价） |
// | P  | P-5  | CrashLeaderAfterCommitBeforeApplyRecoversViaNewTerm（等价）          |
// | P  | P-6  | CrashAfterApplyBeforeAckIsIdempotentOnRetry（after_apply_before_reply）|
// | F  | F-1  | CrashFollowerBeforeWalAppendDoesNotAck（follower_before_wal_write）  |
// | F  | F-2  | CrashFollowerMidRewindKeepsCommittedPrefix（follower_after_rewind）  |
// | F  | F-3  | CrashFollowerAfterFsyncBeforeAckIsIdempotent（follower_after_fsync）|
// | F  | F-4  | CrashFollowerAfterAckLostDoesNotDuplicate（下一次入站的 F-1 边界）   |
// | F  | F-5  | CrashFollowerAfterLeaderCommitBeforeApplyRecovers（等价）            |
// | F  | F-6  | CrashAfterSameTermStepDownKeepsFollowerDefaults（同 term 降级后 F-1）|
// | S  | S-1  | CrashDuringSnapshotSerializeKeepsOldGenerationUsable                |
// | S  | S-2  | CrashDuringSnapshotPublishIgnoresHalfGeneration                    |
// | S  | S-3  | CrashAfterPublishBeforeGcUsesNewGeneration                          |
// | S  | S-4  | CrashBetweenSnapshotPublishAndWalCompaction                         |
// | S  | S-5  | CrashMidWalTruncationEitherRecoversOrRefuses                        |
// | I  | I-1  | CrashDuringStagingLeavesLocalLogIntact                              |
// | I  | I-2  | CrashAfterStagingCompleteBeforeRestoreKeepsLocalLog                 |
// | I  | I-3  | CrashAfterRestoreBeforePublishDiscardsInMemoryState                 |
// | I  | I-4  | CrashAfterPublishBeforeInstallBaseRecoversConsistently              |
// | I  | I-5  | CrashMidWalResetDuringInstallBaseRecoversConsistently               |
// | I  | I-6  | CrashAfterInstallBaseBeforeReplyIsIdempotent                        |
// | I  | I-7  | CrashV1InstallAfterResetBeforeWalReset                              |
// | A  | A-1  | CrashMidApplyBatchConvergesToExactlyOnce（mid_apply_batch）          |
// | A  | A-2  | CrashAfterApplyBeforeLastAppliedKeepsExactlyOnce（after_apply_before_last_applied）|
// | A  | A-3  | CrashAfterApplyBeforeAckIsIdempotentOnRetry（after_apply_before_reply）|
// | A  | A-4  | ClusterKeepsAllAckedWritesAcrossPointCrashes（ACK 后下一指令边界）    |
//
// ── 无法真崩的 3 个点（doc34 §7 允许"等价覆盖 + 说明为什么不需要真崩"）────────────
//   本轮不新增生产探针（不改 `src/**`），以下 3 点在现有指令边界上**没有探针**，
//   但它们的"崩溃后磁盘状态"与一个已真崩点**逐字节等价**（恢复只信任磁盘）：
//   - P-4（ReplicateOnce 已发部分 follower、未 commit）：commit/persisted/match 全是内存态，
//     崩溃后磁盘 = P-3 状态（该条已 fsync）。用例在 P-3 边界真崩并断言"该条在、未提交未 apply"。
//   - P-5（AdvanceCommitLocked 已推进、ApplyCommitted 未完成）：commit 不持久化，磁盘 = P-3；
//     用例在 P-3 边界真崩后重新当选，断言"新 term 重新提交后 apply"。
//   - F-5（按 leader_commit 推进 commit、apply 未完成）：commit/last_applied 不持久化，
//     磁盘 = F-3 状态；用例在 F-3 边界真崩后由 leader 重新告知 commit，断言"重放后才可见"。
//   三个用例的名字/注释/断言都显式写了这一点；若将来补 ReplicateOnce/AdvanceCommit 锁内探针，
//   只需把用例改为对应新探针即可。
//
// ── 负向用例（C7 要求的 reject / gap / term）──────────────────────────────────
//   - RejectsInvalidCrashPointAndActionConfiguration：点号/动作非法必须被拒绝（不静默当默认值）；
//   - CrashHarnessRejectsChildThatDidNotCrash：子进程"没崩"时 harness 必须判失败（禁止假绿）；
//   - RecoveryFencesOnWalSegmentGap：WAL 段链空洞 → `RecoverFromWal` 必须 FENCE（wal_fence/hole）；
//   - RecoveryFencesOnWalTermRegression：WAL 尾部 term 回退 → 必须 FENCE（term_fence）。
//
// ── 平台 ─────────────────────────────────────────────────────────────────────
//   `fork`+`_exit` 仅 POSIX；Windows 上真崩用例 GTEST_SKIP 并在报告登记（doc33 §5.3）。
//   Windows 上**非崩溃**负向用例（点号解析、gap/term FENCE）仍照常执行。
//
// ── 边界（诚实声明）─────────────────────────────────────────────────────────
//   - 生产代码零改动：本文件只消费 C2/C3/C4/C5 已交付的探针（RaftTestHooks 默认 nullptr /
//     SnapshotContext::test_stage / SnapshotStore::SetTestStageHook / WalLog::SetTestResetHook /
//     WalWriter::SetIoTestHook），不 include crash_point.h 到 `src/**`，不改 wire/disk/61 API/CMake。
//   - S/I 类场景与 C4 的 `snapshot_atomicity_test` / `install_atomicity_test` 使用同一套探针；
//     本文件是"28 点 × 一句断言"的矩阵视图（C4 文件保留更细的发布顺序/失败语义用例）。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>  // NOLINT
#include <tuple>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

#include "../support/crash_harness.h"
#include "../support/crash_point.h"
#include "replication/client_messages.h"
#include "replication/crc32.h"
#include "replication/fault_injection.h"
#include "replication/hard_state.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/raft_messages.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_file.h"
#include "replication/wal_log.h"
#include "replication/wal_writer.h"

namespace bustub::replica::test {

namespace {

using replication::AppendEntriesRequest;
using replication::Crc32;
using replication::FaultPlan;
using replication::FaultyWalStorage;
using replication::HardState;
using replication::KvStateMachine;
using replication::RaftDeps;
using replication::RaftNode;
using replication::RaftTestHooks;
using replication::SnapshotChunkReply;
using replication::SnapshotChunkRequest;
using replication::SnapshotContext;
using replication::SnapshotFile;
using replication::SnapshotRequest;
using replication::SnapshotService;
using replication::SnapshotStore;
using replication::SnapshotStoreTestStage;
using replication::SnapshotTestStage;
using replication::StateMachineHost;
using replication::WalEntry;
using replication::WalFile;
using replication::WalLog;
using replication::WalLogTestStage;
using replication::WalStorage;
using replication::WalWriter;

// ── 子进程调度约定（CrashHarness 通过 env 注入；与父用例的 spec 一一对应）──────────
constexpr const char *kChildScenarioEnv = "BUSTUB_CRASH_POINTS_SCENARIO";
constexpr const char *kChildWorkDirEnv = "BUSTUB_CRASH_POINTS_WORK_DIR";
constexpr const char *kChildTestFilter = "CrashPointsTest.ChildCrashWorkload";
constexpr const char *kWindowsSkipNote =
    "Windows：真崩用例需要 POSIX fork/exec harness；按 doc33 §5.3 登记平台差异（非崩溃负向用例仍执行）";
constexpr std::size_t kChunkBytes = 8;  // 小块传输，保证 v2 安装有多块且能落在"中途"窗口

// ── 小工具 ───────────────────────────────────────────────────────────────────

auto GetEnv(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

/** 每个用例独立临时目录（避免重复运行/并行执行互相污染）。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_crash_points" / name;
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

/** KvStateMachine 认识的 payload（key=value），父进程可用 Kv().Get 断言最终状态。 */
auto MakeKvEntries(int term, int first_index, int count) -> std::vector<WalEntry> {
  std::vector<WalEntry> entries;
  entries.reserve(static_cast<std::size_t>(count));
  for (int offset = 0; offset < count; offset++) {
    const int index = first_index + offset;
    entries.push_back(MakeEntry(term, index, "k" + std::to_string(index) + "=v" + std::to_string(index)));
  }
  return entries;
}

auto MakeAppendEntries(int term, int prev_index, int prev_term, int commit, std::vector<WalEntry> entries)
    -> AppendEntriesRequest {
  AppendEntriesRequest request;
  request.term = term;
  request.leader_id = 1;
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

auto SegmentFiles(const std::string &wal_dir) -> std::vector<std::string> {
  std::vector<std::string> files;
  std::error_code error;
  for (const auto &entry : std::filesystem::directory_iterator(wal_dir, error)) {
    const auto name = entry.path().filename().string();
    if (name.rfind("wal-", 0) == 0 && entry.path().extension() == ".log") {
      files.push_back(entry.path().string());
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return predicate();
}

// ─────────────────────────────────────────────────────────────────────────────
// 崩溃点探针：test 侧回调 → crash_point::Hit
//
// 生产代码只调用 RaftDeps::test_hooks 等函数指针（默认 nullptr）；本文件把每个探针
// 接到对应崩溃点，由 BUSTUB_CRASH_POINT 决定到底哪个点真崩（其它 Hit 立即返回）。
// 一个探针可能对应多个"语义点"（如 apply 后 reply 前既是 A-3 也是 P-6），
// 按 doc34 的编号逐个 MaybeCrash 即可（只有 env 指定的那个会终止进程）。
// ─────────────────────────────────────────────────────────────────────────────

void HookBeforeWalAppend(int /*index*/) { MaybeCrash(CrashPointId::kP1); }
void HookAfterWalAppend(int /*index*/) { MaybeCrash(CrashPointId::kP3); }
void HookFollowerBeforeWalWrite(int /*last_index*/) { MaybeCrash(CrashPointId::kF1); }
void HookFollowerAfterRewind(int /*last_index*/) { MaybeCrash(CrashPointId::kF2); }
void HookFollowerAfterWalFsync(int /*last_index*/) { MaybeCrash(CrashPointId::kF3); }
void HookWalIoBeforeWrite() { MaybeCrash(CrashPointId::kP2); }
void HookMidApplyBatch(int /*index*/, int /*applied_in_batch*/) { MaybeCrash(CrashPointId::kA1); }
void HookAfterApplyBeforeLastApplied(int /*target*/) { MaybeCrash(CrashPointId::kA2); }
void HookAfterApplyBeforeReply(int /*index*/) {
  MaybeCrash(CrashPointId::kA3);  // follower AppendEntries 路径
  MaybeCrash(CrashPointId::kP6);  // leader Propose 路径（apply 完成、reply 未发出）
}
void HookAfterApplyBeforeAck(bool /*success*/, int /*index*/) { MaybeCrash(CrashPointId::kA4); }
void HookV1InstallStage(int /*stage*/) { MaybeCrash(CrashPointId::kI7); }

/** 全探针接线（只由测试装配；生产装配方永不设置）。 */
auto AllMatrixHooks() -> RaftTestHooks {
  RaftTestHooks hooks;
  hooks.before_wal_append = &HookBeforeWalAppend;
  hooks.after_wal_append = &HookAfterWalAppend;
  hooks.follower_before_wal_write = &HookFollowerBeforeWalWrite;
  hooks.follower_after_rewind = &HookFollowerAfterRewind;
  hooks.follower_after_wal_fsync = &HookFollowerAfterWalFsync;
  hooks.on_install_stage = &HookV1InstallStage;
  hooks.mid_apply_batch = &HookMidApplyBatch;
  hooks.after_apply_before_last_applied = &HookAfterApplyBeforeLastApplied;
  hooks.after_apply_before_reply = &HookAfterApplyBeforeReply;
  hooks.after_apply_before_ack = &HookAfterApplyBeforeAck;
  return hooks;
}

// ── S/I 类探针：stage → 崩溃点（与 C4 的两个原子性测试同一套映射）──────────────
auto SnapshotStageToCrashPoint(SnapshotTestStage stage) -> std::optional<CrashPointId> {
  switch (stage) {
    case SnapshotTestStage::kTakeAfterSerialize:
      return CrashPointId::kS1;
    case SnapshotTestStage::kTakePublished:
      return CrashPointId::kS4;
    case SnapshotTestStage::kInstallStageStart:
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
      return std::nullopt;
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
      return CrashPointId::kI5;
    case WalLogTestStage::kTruncateSegmentsRemoved:
      return CrashPointId::kS5;
  }
  return std::nullopt;
}

void HookSnapshotStage(SnapshotTestStage stage) {
  const auto point = SnapshotStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

void HookStoreStage(SnapshotStoreTestStage stage) {
  const auto point = StoreStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

void HookWalStage(WalLogTestStage stage) {
  const auto point = WalStageToCrashPoint(stage);
  if (point.has_value()) {
    MaybeCrash(*point);
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// 单进程独立 RaftNode rig（真实 WalFile / HardState / WalWriter / InMemoryRaftTransport）
//
// 直接构造 RaftNode（与 ReplicaServer 内部同一套装配），不依赖端口/SQL：
//   - 单节点：StartRaft 后自己当选，Propose 走完整"持久化+多数派+commit+apply"；
//   - follower：start_raft=false 时直接调 AppendEntries，验证入站写路径。
// ─────────────────────────────────────────────────────────────────────────────

/**
 * `RaftDeps::fill_append_entries` 的测试实现（生产实现是 tcp_transport.cpp 的编解码预算版本）。
 * 单节点不需要；多节点/假 peer 用例要它把日志条目放进 AppendEntries。
 */
void FillEntriesFromLog(const replication::LogStore &log, int from_index, AppendEntriesRequest *request) {
  request->entries.clear();
  const int last = log.LastIndex();
  for (int index = from_index; index <= last; ++index) {
    request->entries.push_back(log.EntryAt(index));
  }
}

struct RigOptions {
  std::string dir;
  bool reset_dir{true};
  int cluster_size{1};
  bool start_raft{true};
  int election_timeout_ms{80};
  int heartbeat_ms{15};
};

class NodeRig {
 public:
  NodeRig() = default;
  NodeRig(const NodeRig &) = delete;
  auto operator=(const NodeRig &) -> NodeRig & = delete;
  ~NodeRig() { Shutdown(); }

  auto Build(const RigOptions &options) -> bool {
    options_ = options;
    std::error_code fs_error;
    std::filesystem::create_directories(options.dir, fs_error);
    if (options.reset_dir) {
      std::filesystem::remove_all(options.dir, fs_error);
      std::filesystem::create_directories(options.dir, fs_error);
    }

    wal_path_ = (std::filesystem::path(options.dir) / "wal.bin").string();
    hard_state_path_ = (std::filesystem::path(options.dir) / "hard_state").string();
    wal_ = std::make_unique<WalFile>(wal_path_);
    std::string error;
    if (!wal_->Open(&error)) {
      error_ = "open wal: " + error;
      return false;
    }
    hard_state_ = std::make_unique<HardState>(hard_state_path_);
    writer_ = std::make_unique<WalWriter>(wal_.get());
    host_ = std::make_unique<StateMachineHost>(&kv_);
    node_ = std::make_unique<RaftNode>();

    RaftDeps deps;
    deps.wal_storage = wal_.get();
    deps.wal_writer = writer_.get();
    deps.state_machine_host = host_.get();
    deps.hard_state = hard_state_.get();
    deps.fill_append_entries = &FillEntriesFromLog;
    node_->Deps() = deps;

    node_->SetNodeId(0);
    // 顺序要求：先设超时再 SetClusterPorts（后者按当前 election_timeout_ms_ 重置 deadline）。
    node_->SetElectionTimeoutMs(options.election_timeout_ms);
    node_->SetHeartbeatMs(options.heartbeat_ms);
    std::vector<int> ports(static_cast<std::size_t>(std::max(1, options.cluster_size)), 1);
    node_->SetClusterPorts(std::move(ports));
    {
      std::scoped_lock lock(node_->Latch());
      node_->SetTransportLocked(&transport_);
    }
    if (!node_->RecoverFromWal(&error)) {
      error_ = "recover: " + error;
      return false;
    }
    if (options.start_raft) {
      node_->StartRaft();
    }
    return true;
  }

  void StartRaft() {
    if (node_ != nullptr) {
      node_->StartRaft();
    }
  }

  void Shutdown() {
    if (node_ != nullptr) {
      node_->StopRaft();
    }
    if (writer_ != nullptr) {
      writer_->Stop();
    }
  }

  auto Node() -> RaftNode & { return *node_; }
  auto Storage() -> WalStorage & { return *wal_; }
  auto Kv() -> KvStateMachine & { return kv_; }
  void SetHooks(const RaftTestHooks &hooks) { node_->Deps().test_hooks = hooks; }
  void SetWalIoHook(WalWriter::IoTestHook hook) { writer_->SetIoTestHook(hook); }

  auto WaitLeader(int timeout_ms) -> bool {
    return node_ != nullptr && WaitUntil([this] { return node_->GetRole() == replication::Role::LEADER; }, timeout_ms);
  }
  auto WaitLeaderCommitted(int timeout_ms) -> bool {
    return node_ != nullptr && WaitUntil(
                                   [this] {
                                     return node_->GetRole() == replication::Role::LEADER &&
                                            node_->CurrentTermCommitted();
                                   },
                                   timeout_ms);
  }
  auto WaitApplied(int target, int timeout_ms) -> bool {
    return node_ != nullptr && WaitUntil([this, target] { return node_->LastApplied() >= target; }, timeout_ms);
  }

  auto Error() const -> const std::string & { return error_; }

 private:
  RigOptions options_;
  std::string wal_path_;
  std::string hard_state_path_;
  std::string error_;
  // 声明顺序 = 析构逆序契约：kv_ 最先声明、最后析构（host/node 都借用它）。
  KvStateMachine kv_;
  std::unique_ptr<WalFile> wal_;
  std::unique_ptr<HardState> hard_state_;
  std::unique_ptr<WalWriter> writer_;
  std::unique_ptr<StateMachineHost> host_;
  replication::InMemoryRaftTransport transport_;
  std::unique_ptr<RaftNode> node_;
};

// ─────────────────────────────────────────────────────────────────────────────
// 快照/安装线 rig（真实 WalLog / SnapshotStore / SnapshotFile / RaftNode / SnapshotService）
//
// 与 ReplicaServer 生产装配同一套回调接线，不跑 raft 线程、不开端口；S 类与 I 类共用。
// 成员声明顺序 = 析构逆序契约：kv_ 最先声明、最后析构。
// ─────────────────────────────────────────────────────────────────────────────

class MatrixRig {
 public:
  MatrixRig() = default;
  MatrixRig(const MatrixRig &) = delete;
  auto operator=(const MatrixRig &) -> MatrixRig & = delete;
  ~MatrixRig() {
    if (writer_ != nullptr) {
      writer_->Stop();
    }
  }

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

  /** S 类（TakeSnapshot）与 I 类（InstallChunk）探针全接线；env 决定哪个点真崩。 */
  void InstallCrashHooks() {
    context_.test_stage = &HookSnapshotStage;
    service_->SetContext(context_);
    store_->SetTestStageHook(&HookStoreStage);
    wal_->SetTestResetHook(&HookWalStage);
  }

  /** v1 全量安装探针（RaftTestHooks::on_install_stage，I-7）。 */
  void InstallV1CrashHook() { node_->Deps().test_hooks.on_install_stage = &HookV1InstallStage; }

  /** 让 `WalWriter` 底下的 WalStorage 在第 1 次 Reset 时注入失败（I-5 失败/reject 语义）。 */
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
auto SeedFollowerLog(MatrixRig *rig) -> bool {
  return rig->Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, {MakeEntry(1, 1, "a=1")})).success &&
         rig->Node().LastApplied() == 1;
}

/** 把整份快照按 `kChunkBytes` 一块块发给 SnapshotService（直接调内部服务，不经 socket）。 */
auto SendAllChunks(MatrixRig *rig, const std::vector<char> &state, int last_index, int last_term,
                   SnapshotChunkReply *last_reply, bool require_success = true) -> bool {
  std::uint64_t offset = 0;
  while (offset < state.size()) {
    const auto size = std::min<std::uint64_t>(kChunkBytes, state.size() - offset);
    const auto reply = rig->Service().InstallChunk(MakeChunk(state, offset, size, last_index, last_term));
    if (last_reply != nullptr) {
      *last_reply = reply;
    }
    if (!reply.success) {
      return !require_success;
    }
    offset += size;
  }
  return true;
}

auto ChildWorkDir() -> std::string {
  const auto dir = GetEnv(kChildWorkDirEnv);
  EXPECT_FALSE(dir.empty()) << "子进程缺少环境变量 " << kChildWorkDirEnv;
  return dir;
}

/** 跑完场景后仍未崩 → 用例 FAIL（不允许"没崩却算通过"）。 */
void ReportMiss(const std::string &scenario) {
  FAIL() << "崩溃点未命中：scenario=" << scenario << " BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv);
  std::abort();
}

// ─────────────────────────────────────────────────────────────────────────────
// 子进程工作负载：只由 CrashHarness 以 --gtest_filter=... 调度；直接跑时跳过。
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashPointsTest, ChildCrashWorkload) {
  const auto scenario = GetEnv(kChildScenarioEnv);
  if (scenario.empty()) {
    GTEST_SKIP() << "child-only：本用例只由 CrashHarness 以 --gtest_filter=" << kChildTestFilter
                 << " 调度（含 CTest/gtest_discover_tests 的常规运行）；直接跑时跳过";
  }
  const auto dir = ChildWorkDir();
  ASSERT_FALSE(dir.empty()) << "子进程缺少环境变量 " << kChildWorkDirEnv;

  // 负向用例 CrashHarnessRejectsChildThatDidNotCrash：正常跑完、不命中任何崩溃点。
  if (scenario == "no_crash") {
    return;
  }

  // ── P 类：单节点 leader 上 Propose 一条写（env 选择在 P-1/P-2/P-3/P-6 真崩）────
  if (scenario == "propose") {
    RigOptions options;
    options.dir = dir;
    options.reset_dir = true;
    options.cluster_size = 1;
    options.start_raft = true;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    ASSERT_TRUE(rig.WaitLeaderCommitted(8000)) << "子进程工作负载：单节点 leader 未就绪";
    rig.SetHooks(AllMatrixHooks());
    rig.SetWalIoHook(&HookWalIoBeforeWrite);  // P-2：IO 线程内探针
    const auto reply = rig.Node().Propose("p=1", 1);
    ReportMiss("propose");  // 未崩 = 用例失败（走不到下一行）
    (void)reply;
  }

  // ── A-4：ACK 之后（第二次 Propose 的 ACK finalize 边界 = ACK 后最近指令边界）──
  if (scenario == "propose_after_ack") {
    RigOptions options;
    options.dir = dir;
    options.reset_dir = true;
    options.cluster_size = 1;
    options.start_raft = true;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    ASSERT_TRUE(rig.WaitLeaderCommitted(8000));
    const auto first = rig.Node().Propose("ack=1", 1);
    ASSERT_TRUE(first.success) << "A-4 前置：第一条写必须已 ACK";
    rig.SetHooks(AllMatrixHooks());
    (void)rig.Node().Propose("crash=2", 2);  // 在 A-4 探针处真崩
    ReportMiss("propose_after_ack");
  }

  // ── F 类：follower 连续两轮 AppendEntries（env 选择 F-1/F-3 边界；F-4 用同一现场）──
  if (scenario == "follower_append_pair") {
    RigOptions options;
    options.dir = dir;
    options.reset_dir = true;
    options.start_raft = false;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    // 第一轮完整成功（F-4 的"ACK 已经发出"现场）。
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, MakeKvEntries(1, 1, 3))).success);
    rig.SetHooks(AllMatrixHooks());
    (void)rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 1, MakeKvEntries(1, 4, 2)));
    ReportMiss("follower_append_pair");
  }

  // ── F-2：冲突截断（RewindTo 完成、re-append 未开始）────────────────────────────
  if (scenario == "follower_conflict") {
    RigOptions options;
    options.dir = dir;
    options.reset_dir = true;
    options.start_raft = false;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, MakeKvEntries(1, 1, 3))).success);
    rig.SetHooks(AllMatrixHooks());
    // 同下标不同 term 的冲突尾部：index 2/3 被截断，WAL RewindTo(1) 后崩。
    (void)rig.Node().AppendEntries(
        MakeAppendEntries(2, 1, 1, 1, {MakeEntry(2, 2, "k2=x"), MakeEntry(2, 3, "k3=x")}));
    ReportMiss("follower_conflict");
  }

  // ── F-6：同 term AppendEntries 触发 leader 降级、随后在 F-1 边界崩 ──────────────
  if (scenario == "same_term_step_down") {
    RigOptions options;
    options.dir = dir;
    options.reset_dir = true;
    options.cluster_size = 1;
    options.start_raft = true;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    ASSERT_TRUE(rig.WaitLeaderCommitted(8000));
    ASSERT_EQ(rig.Node().GetRole(), replication::Role::LEADER);
    rig.SetHooks(AllMatrixHooks());
    // 同 term 的另一个 leader → BecomeFollowerLocked（只改内存，hard state 不变）→ 改内存日志。
    (void)rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 1, MakeKvEntries(1, 2, 2)));
    ReportMiss("same_term_step_down");
  }

  // ── A-1/A-2/A-3：follower 一次性提交 3 条（apply 批次内/回写前/reply 前）───────
  if (scenario == "follower_apply_batch") {
    RigOptions options;
    options.dir = dir;
    options.reset_dir = true;
    options.start_raft = false;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    // 第一轮只落盘不提交（commit=0），保证第二轮 ApplyBatch 一次拿到 3 条。
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 0, MakeKvEntries(1, 1, 3))).success);
    ASSERT_EQ(rig.Node().LastApplied(), 0);
    rig.SetHooks(AllMatrixHooks());
    (void)rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {}));
    ReportMiss("follower_apply_batch");
  }

  // ── F-5（等价）：第二轮 AE 带 entries + leader_commit，env 在 F-3 边界真崩 ─────
  if (scenario == "follower_commit_after") {
    RigOptions options;
    options.dir = dir;
    options.reset_dir = true;
    options.start_raft = false;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 0, MakeKvEntries(1, 1, 3))).success);
    ASSERT_EQ(rig.Node().LastApplied(), 0);
    rig.SetHooks(AllMatrixHooks());
    // 第二轮：先 fsync 新条目（F-3 边界真崩），commit 推进发生在 fsync 之后（内存态，崩溃即丢）。
    (void)rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, MakeKvEntries(1, 4, 2)));
    ReportMiss("follower_commit_after");
  }

  // ── S-1：第二代快照序列化完成、发布之前崩 ─────────────────────────────────────
  if (scenario == "snapshot_s1") {
    MatrixRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, {MakeEntry(1, 1, "a=1")})).success);
    ASSERT_EQ(rig.Service().TakeSnapshot(), 1);  // snap-1（合法 Kv 状态）
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 2, {MakeEntry(1, 2, "b=2")})).success);
    ASSERT_EQ(rig.Node().LastApplied(), 2);
    rig.InstallCrashHooks();
    (void)rig.Service().TakeSnapshot();  // up_to=2 → 序列化后被 S-1 探针打断
    ReportMiss("snapshot_s1");
  }

  // ── S-2/S-3：SnapshotStore 发布中途/发布后未 GC ───────────────────────────────
  if (scenario == "snapshot_s2") {
    SnapshotStore store{dir + "/snap"};
    std::string error;
    ASSERT_TRUE(store.Save(1, 1, std::vector<char>{'o', 'l', 'd'}, &error)) << error;
    store.SetTestStageHook(&HookStoreStage);
    (void)store.Save(2, 1, std::vector<char>{'n', 'e', 'w'}, &error);
    ReportMiss("snapshot_s2");
  }
  if (scenario == "snapshot_s3") {
    SnapshotStore store{dir + "/snap"};
    std::string error;
    ASSERT_TRUE(store.Save(1, 1, std::vector<char>{'a'}, &error)) << error;
    ASSERT_TRUE(store.Save(2, 1, std::vector<char>{'b'}, &error)) << error;
    store.SetTestStageHook(&HookStoreStage);
    (void)store.Save(3, 1, std::vector<char>{'c'}, &error);
    ReportMiss("snapshot_s3");
  }

  // ── S-4：快照已发布、compact_raft_log/compact_wal 未执行 ──────────────────────
  if (scenario == "snapshot_s4") {
    MatrixRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(rig.Node()
                    .AppendEntries(MakeAppendEntries(1, 0, 0, 2, {MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2")}))
                    .success);
    ASSERT_EQ(rig.Node().LastApplied(), 2);
    rig.InstallCrashHooks();
    (void)rig.Service().TakeSnapshot();
    ReportMiss("snapshot_s4");
  }

  // ── S-5：WAL 回收中途（TruncateBefore 已删旧段、CURRENT/base 未更新）──────────
  if (scenario == "snapshot_s5") {
    MatrixRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true, /*segment_entries=*/1)) << rig.Error();
    std::vector<WalEntry> entries;
    for (int index = 1; index <= 4; index++) {
      entries.push_back(MakeEntry(1, index, "k" + std::to_string(index) + "=v" + std::to_string(index)));
    }
    ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 4, entries)).success);
    ASSERT_EQ(rig.Node().LastApplied(), 4);
    rig.InstallCrashHooks();
    (void)rig.Service().TakeSnapshot();
    ReportMiss("snapshot_s5");
  }

  // ── I-1：chunk 写入 staging 中途崩（第一块已正常，第二块写入后即崩）───────────
  if (scenario == "install_mid_chunk") {
    MatrixRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(SeedFollowerLog(&rig));
    const auto state = MakeSnapshotState();
    SnapshotChunkReply reply;
    // 第一块正常写入（staging 非空），然后接探针，第二块写入后触发 I-1。
    const auto first_size = std::min<std::size_t>(kChunkBytes, state.size());
    ASSERT_TRUE(rig.Service().InstallChunk(MakeChunk(state, 0, first_size, 3, 1)).success);
    rig.InstallCrashHooks();
    const auto second_size = std::min<std::size_t>(kChunkBytes, state.size() - kChunkBytes);
    (void)rig.Service().InstallChunk(MakeChunk(state, kChunkBytes, second_size, 3, 1));
    ReportMiss("install_mid_chunk");
  }

  // ── I-2：staging 完整、restore 尚未调用 ─────────────────────────────────────
  if (scenario == "install_before_restore") {
    MatrixRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(SeedFollowerLog(&rig));
    rig.InstallCrashHooks();
    SnapshotChunkReply reply;
    (void)SendAllChunks(&rig, MakeSnapshotState(), 3, 1, &reply);
    ReportMiss("install_before_restore");
  }

  // ── I-3/I-4/I-5/I-6：完整分块安装，env 选择具体 stage 真崩 ────────────────────
  if (scenario == "install_crash") {
    MatrixRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(SeedFollowerLog(&rig));
    rig.InstallCrashHooks();
    SnapshotChunkReply reply;
    (void)SendAllChunks(&rig, MakeSnapshotState(), 3, 1, &reply);
    ReportMiss("install_crash");
  }

  // ── I-7：v1 全量安装：内存 log 已 ResetToBase、SnapshotFile/WAL 未落盘 ────────
  if (scenario == "install_v1") {
    const auto v1_path = (std::filesystem::path(dir) / "v1.snapshot").string();
    SnapshotFile snapshot_file{v1_path};
    MatrixRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true, /*segment_entries=*/2, &snapshot_file)) << rig.Error();
    ASSERT_TRUE(SeedFollowerLog(&rig));
    rig.InstallV1CrashHook();
    SnapshotRequest request;
    request.last_index = 2;
    request.last_term = 1;
    request.entries = {MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2")};
    (void)rig.Node().InstallSnapshot(request);
    ReportMiss("install_v1");
  }

  FAIL() << "未知子进程场景：" << scenario;
}

// ─────────────────────────────────────────────────────────────────────────────
// 父进程/子进程跑一个"真崩"用例；返回 true 当且仅当"子进程确实按 exit(9) 终止且命中日志"。
// 不使用 ASSERT_*（模板/辅助函数限制），失败信息用 EXPECT_* 打全量诊断。
// ─────────────────────────────────────────────────────────────────────────────
auto RunCrashChild(CrashHarness *harness, CrashPointId point, const std::string &scenario, const std::string &tag,
                   const std::string &dir, CrashChildResult *result) -> bool {
  CrashChildSpec spec;
  spec.point = point;
  spec.action = CrashAction::kExit;  // _exit(9) ≈ kill -9：跳过析构/close/flush
  spec.work_dir = dir;
  spec.tag = tag;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, scenario}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(60);
  const bool crashed = harness->RunAndValidate(spec, result);
  EXPECT_TRUE(crashed) << "子进程必须真崩在 " << CrashPointName(point) << "\n" << result->Describe();
  EXPECT_TRUE(result->Crashed(CrashAction::kExit)) << result->Describe();
  EXPECT_EQ(result->exit_code, kCrashExitCode) << "doc34 §1.3：崩溃 = _exit(9)，不是普通失败退出";
  EXPECT_NE(result->stderr_tail.find(std::string("[crash-point] hit ") + CrashPointName(point)), std::string::npos)
      << "父用例必须能证明「真崩在指定点」，而不是碰巧退出码 9\n"
      << result->Describe();
  return crashed;
}

/** 父进程"重启"：同一目录重新装配（reset=false, 不跑 raft 线程）。 */
auto BuildRecoveredNodeRig(const std::string &dir, NodeRig *rig) -> bool {
  RigOptions options;
  options.dir = dir;
  options.reset_dir = false;
  options.start_raft = false;
  return rig->Build(options);
}

auto BuildRecoveredMatrixRig(const std::string &dir, MatrixRig *rig, SnapshotFile *snapshot_file = nullptr) -> bool {
  return rig->Build(dir, /*reset=*/false, /*segment_entries=*/2, snapshot_file);
}

// ═════════════════════════════════════════════════════════════════════════════
// P 类：Propose / leader 写路径（6 点）
// ═════════════════════════════════════════════════════════════════════════════

// P-1：log_.Append 之后、wal_writer->Append 之前崩 → 该条不存在（未 ACK 可丢），节点可启动。
TEST(CrashPointsTest, P1_CrashProposeBeforeWalAppendLosesOnlyThatRecord) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("p1");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kP1, "propose", "P-1", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 1U) << "P-1：WAL 只有选举 no-op，崩溃中的那条不存在";
  EXPECT_EQ(rig.Node().LogSize(), 1);
  EXPECT_EQ(rig.Node().CommitIndex(), 0) << "commit 不持久化：重启从 base 重新推进";
  EXPECT_EQ(rig.Node().LastApplied(), 0) << "重启后不得提前 apply 未重新确认的尾部";
  EXPECT_FALSE(rig.Kv().Has("p")) << "P-1：未 ACK 的写可以丢";
}

// P-2：Append 已入队、IO 线程尚未 write+fsync 时崩 → 已有记录全在，当前条可丢。
TEST(CrashPointsTest, P2_CrashProposeMidGroupCommitKeepsPriorRecords) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("p2");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kP2, "propose", "P-2", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 1U) << "P-2：fsync 前崩 → 当前条丢失，已有 no-op 不能少";
  EXPECT_EQ(rig.Node().LogSize(), 1);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
  EXPECT_FALSE(rig.Kv().Has("p"));
}

// P-3：write+fsync 完成、persisted_index_ 更新前崩 → 该条必须保留（恢复下标 = base+物理顺序）。
TEST(CrashPointsTest, P3_CrashProposeAfterFsyncBeforePersistedIndexKeepsRecord) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("p3");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kP3, "propose", "P-3", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 2U) << "P-3：fsync 已成功的条目恢复后必须存在";
  EXPECT_EQ(rig.Node().LogSize(), 2);
  EXPECT_EQ(rig.Node().CommitIndex(), 0) << "P-3：commit 未持久化，重启后从 base 重新推进";
  EXPECT_EQ(rig.Node().LastApplied(), 0);
  EXPECT_FALSE(rig.Kv().Has("p")) << "P-3：尾部落盘 ≠ 已提交/已 apply";
}

// P-4（等价覆盖）：ReplicateOnce 已把该条发给部分 follower、commit 未推进。
//
// 本轮不新增 ReplicateOnce 锁内探针（不改 src/**）：P-4 崩溃时 commit/persisted/match
// 全是内存态（崩溃即丢），**磁盘状态与 P-3 逐字节相同**；恢复只信任磁盘（doc34 §0-3），
// 因此用 P-3 边界真崩 + 恢复断言即可覆盖 P-4 的"期望恢复状态"。集群级完整性由 C6
// recovery_e2e/dst 用例补（doc34 §7 P-4 标注"间接"）。
TEST(CrashPointsTest, P4_CrashProposeDuringReplicationDoesNotViolateLeaderCompleteness) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("p4_equiv");
  CrashChildResult result;
  // 无法真崩在 P-4 的锁内边界；退到最近的真实指令边界 P-3（见文件头"无法真崩原因"）。
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kP3, "propose", "P-4-equiv", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  // 等价断言：该条已在 WAL（多数派复制前的本地持久点），重启后 commit=base、未 apply；
  // 新 leader 可能保留或截断它（未 ACK 可丢），但不允许"已 ACK 丢失"或"未提交提前可见"。
  EXPECT_EQ(rig.Storage().RecordCount(), 2U);
  EXPECT_EQ(rig.Node().LogSize(), 2);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
  EXPECT_EQ(rig.Node().LastApplied(), 0);
  EXPECT_FALSE(rig.Kv().Has("p"));
}

// P-5（等价覆盖）：AdvanceCommitLocked 已推进、ApplyCommitted 未完成。
//
// commit_index_ 不持久化（doc34 §0-3/§0-4）：崩溃后磁盘状态与 P-3 相同，重启
// commit=base。本用例在 P-3 边界真崩后**重新当选**，断言"新 term 提交当前 term no-op 后
// 重新 apply 旧尾部"——即 P-5 的"通过新任期重新推进 commit"恢复路径。
TEST(CrashPointsTest, P5_CrashLeaderAfterCommitBeforeApplyRecoversViaNewTerm) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("p5_equiv");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kP3, "propose", "P-5-equiv", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  ASSERT_EQ(rig.Node().LogSize(), 2);
  EXPECT_EQ(rig.Node().CommitIndex(), 0) << "P-5：commit 不持久化，重启后从 base 重新推进";
  EXPECT_FALSE(rig.Kv().Has("p"));

  // 重新当选：新 term 的 no-op 提交后，旧尾部按序 apply（"恢复靠新任期重新推进"）。
  rig.StartRaft();
  ASSERT_TRUE(rig.WaitLeaderCommitted(8000)) << "P-5：重启后应能重新当选";
  ASSERT_TRUE(rig.WaitApplied(2, 8000)) << "P-5：重新当选后必须把恢复出的尾部重新 apply";
  EXPECT_EQ(rig.Kv().Get("p"), "1") << "P-5：数据不丢（只是重启后需要重新确认提交点）";
}

// P-6：ApplyCommitted 完成、Propose 即将 return（客户端尚未收到 ACK）→ 不丢、重试幂等。
TEST(CrashPointsTest, P6_CrashAfterApplyBeforeAckIsIdempotentOnRetry) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("p6");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kP6, "propose", "P-6", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 2U) << "P-6：apply 过（=已提交）的条目磁盘上必须完整";
  EXPECT_EQ(rig.Node().LogSize(), 2);
  // 重新当选后才重新 apply；客户端重试用同一 payload（Kv LWW 幂等 → 最终状态不变）。
  rig.StartRaft();
  ASSERT_TRUE(rig.WaitLeaderCommitted(8000));
  ASSERT_TRUE(rig.WaitApplied(2, 8000));
  EXPECT_EQ(rig.Kv().Get("p"), "1");
  const auto retry = rig.Node().Propose("p=1", 3);
  ASSERT_TRUE(retry.success) << "重试应该成功（重复提交对 LWW 状态机幂等）";
  EXPECT_EQ(rig.Kv().Get("p"), "1") << "P-6：重复提交不得产生可见副作用差异";
}

// ═════════════════════════════════════════════════════════════════════════════
// F 类：follower AppendEntries 入站路径（6 点）
// ═════════════════════════════════════════════════════════════════════════════

// F-1：内存日志已改、WAL 尚未写 → 重启后新条目不存在（等价没收到），leader 会重发。
TEST(CrashPointsTest, F1_CrashFollowerBeforeWalAppendDoesNotAck) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("f1");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kF1, "follower_append_pair", "F-1", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 3U) << "F-1：只有第一轮 ACK 过的前缀在磁盘";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Node().CommitIndex(), 0) << "F-1：commit 不持久化";
  // leader 重发第二轮：幂等对齐成功。
  const auto retry = rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 1, MakeKvEntries(1, 4, 2)));
  ASSERT_TRUE(retry.success) << "F-1：重发必须成功（follower 等价没收到）";
  EXPECT_EQ(rig.Node().LogSize(), 5);
  EXPECT_EQ(rig.Storage().RecordCount(), 5U);
}

// F-2：冲突截断（TruncateFrom + RewindTo 已完成、re-append 未完成）→ 已提交前缀不受影响。
TEST(CrashPointsTest, F2_CrashFollowerMidRewindKeepsCommittedPrefix) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("f2");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kF2, "follower_conflict", "F-2", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 1U) << "F-2：被截断到冲突点之前（RewindTo(1)）";
  EXPECT_EQ(rig.Node().LogSize(), 1);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
  // leader 重新发同一轮冲突 AE：重新对齐并持久化新 term 尾部。
  const auto retry = rig.Node().AppendEntries(
      MakeAppendEntries(2, 1, 1, 1, {MakeEntry(2, 2, "k2=x"), MakeEntry(2, 3, "k3=x")}));
  ASSERT_TRUE(retry.success) << "F-2：重新对齐必须成功";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Storage().RecordCount(), 3U);
}

// F-3：WAL AppendBatch fsync 成功、reply.success 发出前崩 → 条目在；重复 AE 幂等跳过。
TEST(CrashPointsTest, F3_CrashFollowerAfterFsyncBeforeAckIsIdempotent) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("f3");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kF3, "follower_append_pair", "F-3", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 5U) << "F-3：fsync 完成 = 不丢";
  EXPECT_EQ(rig.Node().LogSize(), 5);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
  // 重复 AppendEntries：index+term 匹配 → 幂等跳过，不产生重复记录。
  const auto retry = rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 1, MakeKvEntries(1, 4, 2)));
  ASSERT_TRUE(retry.success);
  EXPECT_EQ(rig.Node().LogSize(), 5) << "F-3：重复 AE 必须幂等（不得追加重复条目）";
  EXPECT_EQ(rig.Storage().RecordCount(), 5U);
}

// F-4：reply 已发出、leader 未收到（丢包/崩溃）→ 重启后条目在；重发幂等不重复。
//
// 真崩边界：第一轮 AE 已完整返回（ACK 已发出），在**下一轮** AE 的 F-1 指令边界真崩。
// 这证明"ACK 已发出但 leader 未收到"时 follower 的磁盘状态正确。
TEST(CrashPointsTest, F4_CrashFollowerAfterAckLostDoesNotDuplicate) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("f4");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kF1, "follower_append_pair", "F-4", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 3U) << "F-4：第一轮（ACK 已发出）必须持久";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  // leader 没收到 ACK 会重发同一轮：幂等成功、不重复。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 0, 0, 1, MakeKvEntries(1, 1, 3))).success);
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 1, MakeKvEntries(1, 4, 2))).success);
  EXPECT_EQ(rig.Node().LogSize(), 5);
  EXPECT_EQ(rig.Storage().RecordCount(), 5U) << "F-4：重发不得产生重复记录";
}

// F-5（等价覆盖）：按 leader_commit 推进 commit、ApplyCommitted 未完成。
//
// commit/last_applied 都是内存态、不持久化（doc34 §0-3/§0-4），F-5 的崩溃后磁盘状态
// 与 F-3 等价。本用例在 F-3 边界真崩（WAL 已 fsync），父进程断言"重启后 commit=0、
// 尾部未 apply"，再由 leader 重新告知 commit 后重放——即 F-5 的期望恢复动作。
TEST(CrashPointsTest, F5_CrashFollowerAfterLeaderCommitBeforeApplyRecovers) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("f5_equiv");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kF3, "follower_commit_after", "F-5-equiv", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 5U) << "F-5：commit 推进前 WAL 已 fsync（不能被丢）";
  EXPECT_EQ(rig.Node().LogSize(), 5);
  EXPECT_EQ(rig.Node().CommitIndex(), 0) << "F-5：commit 不持久化，重启后 = base";
  EXPECT_EQ(rig.Node().LastApplied(), 0) << "F-5：尾部不得提前 apply";
  EXPECT_FALSE(rig.Kv().Has("k1")) << "F-5：重启后状态机为空（只到 base）";
  // leader 下一次 AE 带 leader_commit → 重新 apply 到 5。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 5, 1, 5, {})).success);
  EXPECT_EQ(rig.Kv().Get("k1"), "v1");
  EXPECT_EQ(rig.Kv().Get("k5"), "v5") << "F-5：leader 重新告知 commit 后尾部可重放";
}

// F-6：同 term AppendEntries 触发降级后崩 → 重启默认 FOLLOWER、term/vote 来自 hard state。
TEST(CrashPointsTest, F6_CrashAfterSameTermStepDownKeepsFollowerDefaults) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("f6");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kF1, "same_term_step_down", "F-6", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Node().GetRole(), replication::Role::FOLLOWER) << "F-6：RaftState 初值 = FOLLOWER";
  EXPECT_EQ(rig.Node().Term(), 1) << "F-6：同 term 降级不落盘；重启 term 来自 hard state/WAL";
  EXPECT_EQ(rig.Storage().RecordCount(), 1U) << "F-6：降级后新条目未落盘（内存改动作废）";
  EXPECT_EQ(rig.Node().LogSize(), 1);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
}

// ═════════════════════════════════════════════════════════════════════════════
// S 类：快照生成 / 发布 / 回收（5 点）
// ═════════════════════════════════════════════════════════════════════════════

// S-1：SerializeToFile 写到一半崩 → take-*.bin 不是正式代；旧代 + WAL 重放仍正确。
TEST(CrashPointsTest, S1_CrashDuringSnapshotSerializeKeepsOldGenerationUsable) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("s1");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kS1, "snapshot_s1", "S-1", dir, &result));

  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 1) << "S-1：未发布的新代不得出现";
  EXPECT_EQ(rig.Node().LogSize(), 2) << "S-1：WAL 里的尾部必须完整保留";
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_FALSE(rig.Kv().Has("b")) << "S-1：尾部未提交，重启后不能提前 apply";
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 2, 1, 2, {})).success);
  EXPECT_EQ(rig.Kv().Get("b"), "2") << "S-1：leader 追认提交点后尾部可重放";
}

// S-2：tmp 目录已写 state.bin、MANIFEST/rename 未完成 → Scan 忽略 .tmp，旧代可用。
TEST(CrashPointsTest, S2_CrashDuringSnapshotPublishIgnoresHalfGeneration) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("s2");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kS2, "snapshot_s2", "S-2", dir, &result));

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
      << "S-2：崩溃现场应留下半截 tmp（用于清理验证）";
  EXPECT_GE(store.CleanupBroken(), 1U);
  EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(snap_dir) / "snap-2.tmp"));
  ASSERT_TRUE(store.Save(2, 1, std::vector<char>{'n', 'e', 'w'}, &error)) << error;
  EXPECT_EQ(store.LatestIndex(), 2) << "S-2：清理后可继续发布新一代";
}

// S-3：rename 发布成功、CleanupOlderThan 未执行 → 最新完整代可见，稍后 GC 收敛。
TEST(CrashPointsTest, S3_CrashAfterPublishBeforeGcUsesNewGeneration) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("s3");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kS3, "snapshot_s3", "S-3", dir, &result));

  const auto snap_dir = (std::filesystem::path(dir) / "snap").string();
  SnapshotStore store{snap_dir};
  EXPECT_EQ(store.LatestIndex(), 3) << "S-3：rename 已发布的新代必须是最新代";
  EXPECT_EQ(store.GenerationCount(), 3U) << "S-3：崩溃现场允许超过 keep 代（尚未 GC）";
  int index = 0;
  int term = 0;
  std::vector<char> loaded;
  std::string error;
  ASSERT_TRUE(store.Load(&index, &term, &loaded, &error)) << error;
  EXPECT_EQ(index, 3);
  EXPECT_EQ(loaded, (std::vector<char>{'c'}));
  ASSERT_TRUE(store.Save(4, 1, std::vector<char>{'d'}, &error)) << error;
  EXPECT_EQ(store.LatestIndex(), 4);
  EXPECT_EQ(store.GenerationCount(), 2U) << "S-3：旧代由下一次 Save 的 CleanupOlderThan 收敛";
}

// S-4：快照已发布、compact_raft_log/compact_wal 未执行 → 恢复按快照 base 跳过 WAL 前缀。
TEST(CrashPointsTest, S4_CrashBetweenSnapshotPublishAndWalCompaction) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("s4");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kS4, "snapshot_s4", "S-4", dir, &result));

  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 2) << "S-4：publish 已落盘";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 2) << "S-4：恢复 base = 快照下标";
  EXPECT_EQ(rig.Node().LogSize(), 2);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_EQ(rig.Kv().Get("b"), "2");
  EXPECT_EQ(rig.Storage().RecordCount(), 2U) << "S-4：WAL 前缀未回收（重启后被 base 跳过）";
  EXPECT_EQ(rig.Storage().BaseIndex(), 2);
  // 继续提交：新条目从 base+1 开始；再重启验证下标连续。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 2, 1, 3, {MakeEntry(1, 3, "c=3")})).success);
  EXPECT_EQ(rig.Kv().Get("c"), "3");
  MatrixRig restarted;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &restarted)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 3) << "S-4：快照 base 2 + WAL 尾部 3 必须连续";
  restarted.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {}));
  EXPECT_EQ(restarted.Kv().Get("c"), "3");
}

// S-5：WAL 回收中途崩 → 恢复必须自洽（快照 base + 目录真实段）或明确拒绝启动。
TEST(CrashPointsTest, S5_CrashMidWalTruncationEitherRecoversOrRefuses) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("s5");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kS5, "snapshot_s5", "S-5", dir, &result));

  // 优先自洽恢复；若实现选择 fail-fast，则必须给出明确错误（doc34：拒绝启动优于静默错恢复）。
  MatrixRig rig;
  const bool recovered = BuildRecoveredMatrixRig(dir, &rig);
  if (!recovered) {
    EXPECT_FALSE(rig.Error().empty()) << "S-5：拒绝启动必须带原因";
    GTEST_SKIP() << "S-5：本实现选择 fail-fast（doc34 允许）：" << rig.Error();
  }
  EXPECT_EQ(rig.Store().LatestIndex(), 4) << "S-5：publish 已落盘（快照 4）";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 4);
  EXPECT_EQ(rig.Kv().Get("k1"), "v1");
  EXPECT_EQ(rig.Kv().Get("k4"), "v4");
  EXPECT_EQ(rig.Storage().RecordCount(), 1U) << "S-5：只剩活动段里的 1 条物理记录（其余旧段已删）";
  EXPECT_EQ(rig.Storage().BaseIndex(), 4);
  // 关键：恢复后新追加的条目不能被"隐式下标"错位（下一次重启仍连续）。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 4, 1, 5, {MakeEntry(1, 5, "k5=v5")})).success);
  MatrixRig restarted;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &restarted)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 5) << "S-5：恢复后追加的下标必须连续（无错位）";
  restarted.Node().AppendEntries(MakeAppendEntries(1, 5, 1, 5, {}));
  EXPECT_EQ(restarted.Kv().Get("k5"), "v5");
}

// ═════════════════════════════════════════════════════════════════════════════
// I 类：InstallSnapshot 安装（7 点；v1 全量 + v2 分块）
// ═════════════════════════════════════════════════════════════════════════════

// I-1：chunk 写入 staging 文件中途崩 → staging 残留不是正式代；本地日志不变。
TEST(CrashPointsTest, I1_CrashDuringStagingLeavesLocalLogIntact) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("i1");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kI1, "install_mid_chunk", "I-1", dir, &result));

  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 0) << "I-1：staging 未完整，不得产生正式代";
  EXPECT_EQ(rig.Node().LogSize(), 1) << "I-1：本地日志不变";
  EXPECT_EQ(rig.Storage().RecordCount(), 1U) << "I-1：本地 WAL 不变";
  EXPECT_FALSE(rig.Node().InstallFenced());
  EXPECT_GE(rig.Store().CleanupBroken(), 1U) << "I-1：staging 残留（incoming-*.part）应被 CleanupBroken 清理";
}

// I-2：staging 完整、restore 尚未调用 → 重启同 I-1；本地日志不变。
TEST(CrashPointsTest, I2_CrashAfterStagingCompleteBeforeRestoreKeepsLocalLog) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("i2");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kI2, "install_before_restore", "I-2", dir, &result));

  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 0) << "I-2：staging 不是正式代";
  EXPECT_EQ(rig.Node().LogSize(), 1);
  EXPECT_EQ(rig.Storage().RecordCount(), 1U);
  EXPECT_FALSE(rig.Node().InstallFenced());
  EXPECT_FALSE(rig.Kv().Has("c"));
}

// I-3：restore 已成功（内存状态机已换）、publish 未执行 → 重启回旧状态。
TEST(CrashPointsTest, I3_CrashAfterRestoreBeforePublishDiscardsInMemoryState) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("i3");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kI3, "install_crash", "I-3", dir, &result));

  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 0) << "I-3：未 publish 不得出现正式代";
  EXPECT_EQ(rig.Node().LogSize(), 1) << "I-3：本地日志未丢";
  EXPECT_EQ(rig.Storage().RecordCount(), 1U);
  EXPECT_FALSE(rig.Node().InstallFenced());
  EXPECT_FALSE(rig.Kv().Has("c")) << "I-3：重启后内存状态（新快照状态）被丢弃，回到旧状态";
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 1, {})).success);
  EXPECT_EQ(rig.Kv().Get("a"), "1") << "I-3：leader 追认本地日志后状态正确";
}

// I-4（最危险窗口）：publish 成功、install_base 未执行 → 恢复按 store base 自洽。
TEST(CrashPointsTest, I4_CrashAfterPublishBeforeInstallBaseRecoversConsistently) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("i4");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kI4, "install_crash", "I-4", dir, &result));

  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 3) << "I-4：publish 已落盘";
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 3) << "I-4：RecoverFromWal 必须采用 store 的 base";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Kv().Get("a"), "1");
  EXPECT_EQ(rig.Kv().Get("b"), "2");
  EXPECT_EQ(rig.Kv().Get("c"), "3") << "I-4：状态机 = 已发布快照";
  EXPECT_FALSE(rig.Node().InstallFenced()) << "I-4：重启后必须可继续服务";
  EXPECT_GE(rig.Storage().NextAppendIndex(), 4) << "I-4：WAL 物理位置必须被修复到 base 之后";
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 4, {MakeEntry(1, 4, "d=4")})).success);
  EXPECT_EQ(rig.Kv().Get("d"), "4");
  MatrixRig restarted;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &restarted)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 4) << "I-4：publish 后崩溃 + 继续写入，下标必须连续";
  restarted.Node().AppendEntries(MakeAppendEntries(1, 4, 1, 4, {}));
  EXPECT_EQ(restarted.Kv().Get("d"), "4");
}

// I-5：install_base 内 WAL reset 中途崩 → 半重置现场必须自洽恢复（或明确 fail-fast）。
TEST(CrashPointsTest, I5_CrashMidWalResetDuringInstallBaseRecoversConsistently) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("i5");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kI5, "install_crash", "I-5", dir, &result));

  MatrixRig rig;
  const bool recovered = BuildRecoveredMatrixRig(dir, &rig);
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
  MatrixRig restarted;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &restarted)) << restarted.Error();
  EXPECT_EQ(restarted.Node().LogSize(), 4) << "I-5：恢复后追加的条目不能被隐式下标错位";
}

// I-6：install_base 成功、reply 未发出 → 重启一致；重装幂等。
TEST(CrashPointsTest, I6_CrashAfterInstallBaseBeforeReplyIsIdempotent) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("i6");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kI6, "install_crash", "I-6", dir, &result));

  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Store().LatestIndex(), 3);
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 3);
  EXPECT_EQ(rig.Kv().Get("c"), "3");
  EXPECT_FALSE(rig.Node().InstallFenced());
  // leader 重发安装：本地日志已 >= 快照点 → 幂等成功。
  SnapshotChunkReply again;
  ASSERT_TRUE(SendAllChunks(&rig, MakeSnapshotState(), 3, 1, &again));
  EXPECT_TRUE(again.success);
  EXPECT_TRUE(again.installed);
  EXPECT_EQ(rig.Store().GenerationCount(), 1U);
}

// I-7：v1 全量安装：内存 log 已 ResetToBase、SnapshotFile/WAL 未落盘 → 重启回到安装前状态。
TEST(CrashPointsTest, I7_CrashV1InstallAfterResetBeforeWalReset) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("i7");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kI7, "install_v1", "I-7", dir, &result));

  const auto v1_path = (std::filesystem::path(dir) / "v1.snapshot").string();
  SnapshotFile snapshot_file{v1_path};
  MatrixRig rig;
  ASSERT_TRUE(BuildRecoveredMatrixRig(dir, &rig, &snapshot_file)) << rig.Error();
  EXPECT_FALSE(snapshot_file.Exists()) << "I-7：SnapshotFile 未落盘";
  EXPECT_EQ(rig.Node().LogSize(), 1) << "I-7：旧 WAL 日志未丢（内存 reset 已随崩溃丢弃）";
  EXPECT_EQ(rig.Storage().RecordCount(), 1U);
  EXPECT_EQ(rig.Node().SnapshotBaseIndex(), 0);
  EXPECT_FALSE(rig.Node().InstallFenced());
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 1, 1, 1, {})).success);
  EXPECT_EQ(rig.Kv().Get("a"), "1") << "I-7：leader 追认后旧状态可恢复";
}

// ═════════════════════════════════════════════════════════════════════════════
// A 类：Apply / ACK 可见性（4 点）
// ═════════════════════════════════════════════════════════════════════════════

// A-1：ApplyBatch 执行到一半崩（部分 entry 已生效）→ 重启后重放必须收敛到"恰好一次"。
TEST(CrashPointsTest, A1_CrashMidApplyBatchConvergesToExactlyOnce) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("a1");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kA1, "follower_apply_batch", "A-1", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 3U) << "A-1：已提交日志完整";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Node().CommitIndex(), 0) << "A-1：commit 不持久化";
  EXPECT_EQ(rig.Node().LastApplied(), 0);
  EXPECT_FALSE(rig.Kv().Has("k1")) << "A-1：崩溃时部分 apply 的状态不落盘（重启后回到 base）";
  // leader 重新告知 commit → 从头重放，最终状态 = 恰好一次。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {})).success);
  EXPECT_EQ(rig.Kv().Get("k1"), "v1");
  EXPECT_EQ(rig.Kv().Get("k2"), "v2");
  EXPECT_EQ(rig.Kv().Get("k3"), "v3");
  EXPECT_EQ(rig.Kv().Size(), 3U) << "A-1：最终状态 = 恰好一次（3 个 key）";
  // 重复告知 commit：apply 幂等，不得产生新状态。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {})).success);
  EXPECT_EQ(rig.Kv().Size(), 3U) << "A-1：重复 apply 不得产生副作用差异";
}

// A-2：ApplyBatch 完成、last_applied_ 写回之前崩 → 同 A-1（去重重放）。
TEST(CrashPointsTest, A2_CrashAfterApplyBeforeLastAppliedKeepsExactlyOnce) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("a2");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kA2, "follower_apply_batch", "A-2", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 3U);
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
  EXPECT_EQ(rig.Node().LastApplied(), 0) << "A-2：last_applied 不持久化，重启后 = base";
  EXPECT_FALSE(rig.Kv().Has("k1")) << "A-2：内存已 apply 的状态崩溃即丢";
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {})).success);
  EXPECT_EQ(rig.Kv().Get("k1"), "v1");
  EXPECT_EQ(rig.Kv().Get("k3"), "v3");
  EXPECT_EQ(rig.Kv().Size(), 3U);
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {})).success);
  EXPECT_EQ(rig.Kv().Size(), 3U) << "A-2：重放收敛到恰好一次";
}

// A-3：last_applied_ 写回后、reply 返回前崩 → 重启后按 base 重放（幂等/去重）。
TEST(CrashPointsTest, A3_CrashAfterApplyBeforeAckIsIdempotentOnRetry) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("a3");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kA3, "follower_apply_batch", "A-3", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 3U) << "A-3：已提交日志完整";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
  EXPECT_EQ(rig.Node().LastApplied(), 0);
  EXPECT_FALSE(rig.Kv().Has("k1"));
  // leader 重发（带 leader_commit）：重放后可见，重复重发状态不变。
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {})).success);
  EXPECT_EQ(rig.Kv().Get("k3"), "v3");
  ASSERT_TRUE(rig.Node().AppendEntries(MakeAppendEntries(1, 3, 1, 3, {})).success);
  EXPECT_EQ(rig.Kv().Get("k3"), "v3");
  EXPECT_EQ(rig.Kv().Size(), 3U) << "A-3：重放幂等";
}

// A-4（P0 红线）：已 ACK 的写在崩溃恢复后必须可读。
//
// 本用例不是“任意时刻/全集群”的穷举：它在单个 NodeRig 上，第一条 Propose 已返回
// success（客户端拿到 ACK），然后在第二次 Propose 的 `after_apply_before_ack` 指令边界
// 真崩（= ACK 之后最近的进程内指令边界）。测试名沿用历史命名，实际只覆盖上述单一
// 节点、单一边界的真崩。
TEST(CrashPointsTest, A4_ClusterKeepsAllAckedWritesAcrossPointCrashes) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("a4");
  CrashChildResult result;
  ASSERT_TRUE(RunCrashChild(&harness, CrashPointId::kA4, "propose_after_ack", "A-4", dir, &result));

  NodeRig rig;
  ASSERT_TRUE(BuildRecoveredNodeRig(dir, &rig)) << rig.Error();
  EXPECT_EQ(rig.Storage().RecordCount(), 3U) << "A-4：no-op + 已 ACK 写 + 崩溃中写都必须已持久";
  EXPECT_EQ(rig.Node().LogSize(), 3);
  EXPECT_EQ(rig.Node().CommitIndex(), 0);
  // 重启后重新当选：已 ACK 写必须可读（P0 红线）。
  rig.StartRaft();
  ASSERT_TRUE(rig.WaitLeaderCommitted(8000));
  ASSERT_TRUE(rig.WaitApplied(3, 8000)) << "A-4：重新当选后必须把已提交前缀重新 apply";
  EXPECT_EQ(rig.Kv().Get("ack"), "1") << "A-4（P0）：已 ACK 的写在崩溃恢复后必须可读";
  EXPECT_EQ(rig.Kv().Get("crash"), "2") << "A-4：崩溃瞬间已持久+已 apply 的写也不丢";
}

// ═════════════════════════════════════════════════════════════════════════════
// 28 点覆盖登记表（doc34 §7 的可执行版本 + "无法真崩原因"）
// ═════════════════════════════════════════════════════════════════════════════

struct PointStatus {
  CrashPointId point;
  const char *test_name;
  bool real_crash;
  const char *reason;  // real_crash=true 时为空字符串
};

constexpr PointStatus kPointStatus[] = {
    // P 类
    {CrashPointId::kP1, "P1_CrashProposeBeforeWalAppendLosesOnlyThatRecord", true, ""},
    {CrashPointId::kP2, "P2_CrashProposeMidGroupCommitKeepsPriorRecords", true, ""},
    {CrashPointId::kP3, "P3_CrashProposeAfterFsyncBeforePersistedIndexKeepsRecord", true, ""},
    {CrashPointId::kP4, "P4_CrashProposeDuringReplicationDoesNotViolateLeaderCompleteness", false,
     "无 ReplicateOnce 锁内探针；崩溃后磁盘状态与 P-3 等价（commit/persisted 不持久化），"
     "用例在 P-3 边界真崩 + 恢复断言等价覆盖（集群级由 C6 补）"},
    {CrashPointId::kP5, "P5_CrashLeaderAfterCommitBeforeApplyRecoversViaNewTerm", false,
     "无 AdvanceCommit→ApplyCommitted 之间探针；commit 不持久化，磁盘状态与 P-3 等价；"
     "用例在 P-3 边界真崩后重新当选，断言新 term 重新推进并 apply"},
    {CrashPointId::kP6, "P6_CrashAfterApplyBeforeAckIsIdempotentOnRetry", true, ""},
    // F 类
    {CrashPointId::kF1, "F1_CrashFollowerBeforeWalAppendDoesNotAck", true, ""},
    {CrashPointId::kF2, "F2_CrashFollowerMidRewindKeepsCommittedPrefix", true, ""},
    {CrashPointId::kF3, "F3_CrashFollowerAfterFsyncBeforeAckIsIdempotent", true, ""},
    {CrashPointId::kF4, "F4_CrashFollowerAfterAckLostDoesNotDuplicate", true, ""},
    {CrashPointId::kF5, "F5_CrashFollowerAfterLeaderCommitBeforeApplyRecovers", false,
     "无 leader_commit 推进后、apply 前探针；commit/last_applied 不持久化，磁盘状态与 F-3 等价；"
     "用例在 F-3 边界真崩后由 leader 重新告知 commit，断言重放前不可见/重放后可见"},
    {CrashPointId::kF6, "F6_CrashAfterSameTermStepDownKeepsFollowerDefaults", true, ""},
    // S 类
    {CrashPointId::kS1, "S1_CrashDuringSnapshotSerializeKeepsOldGenerationUsable", true, ""},
    {CrashPointId::kS2, "S2_CrashDuringSnapshotPublishIgnoresHalfGeneration", true, ""},
    {CrashPointId::kS3, "S3_CrashAfterPublishBeforeGcUsesNewGeneration", true, ""},
    {CrashPointId::kS4, "S4_CrashBetweenSnapshotPublishAndWalCompaction", true, ""},
    {CrashPointId::kS5, "S5_CrashMidWalTruncationEitherRecoversOrRefuses", true, ""},
    // I 类
    {CrashPointId::kI1, "I1_CrashDuringStagingLeavesLocalLogIntact", true, ""},
    {CrashPointId::kI2, "I2_CrashAfterStagingCompleteBeforeRestoreKeepsLocalLog", true, ""},
    {CrashPointId::kI3, "I3_CrashAfterRestoreBeforePublishDiscardsInMemoryState", true, ""},
    {CrashPointId::kI4, "I4_CrashAfterPublishBeforeInstallBaseRecoversConsistently", true, ""},
    {CrashPointId::kI5, "I5_CrashMidWalResetDuringInstallBaseRecoversConsistently", true, ""},
    {CrashPointId::kI6, "I6_CrashAfterInstallBaseBeforeReplyIsIdempotent", true, ""},
    {CrashPointId::kI7, "I7_CrashV1InstallAfterResetBeforeWalReset", true, ""},
    // A 类
    {CrashPointId::kA1, "A1_CrashMidApplyBatchConvergesToExactlyOnce", true, ""},
    {CrashPointId::kA2, "A2_CrashAfterApplyBeforeLastAppliedKeepsExactlyOnce", true, ""},
    {CrashPointId::kA3, "A3_CrashAfterApplyBeforeAckIsIdempotentOnRetry", true, ""},
    {CrashPointId::kA4, "A4_ClusterKeepsAllAckedWritesAcrossPointCrashes", true, ""},
};

/** 覆盖登记表的自校验：28 点、五类数量、真崩/等价声明完整、点号解析可逆。 */
TEST(CrashPointsTest, MatrixCoversAll28PointsWithExplicitStatus) {
  constexpr std::size_t kExpected = 28;
  ASSERT_EQ(sizeof(kPointStatus) / sizeof(kPointStatus[0]), kExpected);
  ASSERT_EQ(AllCrashPoints().size(), kExpected);

  std::map<char, int> category_count;
  std::vector<bool> seen(static_cast<std::size_t>(CrashPointId::kCount), false);
  int real_crash = 0;
  for (const auto &status : kPointStatus) {
    const auto index = static_cast<std::size_t>(status.point);
    ASSERT_LT(index, static_cast<std::size_t>(CrashPointId::kCount));
    EXPECT_FALSE(seen[index]) << "覆盖登记表重复登记 " << CrashPointName(status.point);
    seen[index] = true;
    EXPECT_NE(status.test_name, nullptr);
    EXPECT_GT(std::strlen(status.test_name), 0U) << CrashPointName(status.point) << " 缺少测试名";
    if (status.real_crash) {
      real_crash++;
      EXPECT_EQ(std::strlen(status.reason), 0U) << "真崩点不应带「无法真崩原因」";
    } else {
      EXPECT_GT(std::strlen(status.reason), 0U) << "等价覆盖必须写明无法真崩的原因";
    }
    category_count[CrashPointCategory(status.point)]++;
  }
  EXPECT_EQ(real_crash, 25) << "28 点中 25 点真崩、3 点等价覆盖（P-4/P-5/F-5）";
  EXPECT_EQ(category_count['P'], 6);
  EXPECT_EQ(category_count['F'], 6);
  EXPECT_EQ(category_count['S'], 5);
  EXPECT_EQ(category_count['I'], 7);
  EXPECT_EQ(category_count['A'], 4);

  // 点号 ↔ 名字 可逆（doc34 的"测试名可解析"门禁的运行时对应物）。
  for (const auto point : AllCrashPoints()) {
    EXPECT_TRUE(seen[static_cast<std::size_t>(point)]) << "有崩溃点未登记覆盖";
    const auto parsed = ParseCrashPoint(CrashPointName(point));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, point);
  }
}

// ═════════════════════════════════════════════════════════════════════════════
// 负向用例（C7：reject / gap / term）
// ═════════════════════════════════════════════════════════════════════════════

// reject：非法点号/动作必须被拒绝（不能静默当成默认值，否则"没崩却算通过"）。
TEST(CrashPointsTest, RejectsInvalidCrashPointAndActionConfiguration) {
  EXPECT_FALSE(ParseCrashPoint("P-0").has_value());
  EXPECT_FALSE(ParseCrashPoint("P-7").has_value());
  EXPECT_FALSE(ParseCrashPoint("F-7").has_value());
  EXPECT_FALSE(ParseCrashPoint("I-8").has_value());
  EXPECT_FALSE(ParseCrashPoint("A-5").has_value());
  EXPECT_FALSE(ParseCrashPoint("X-1").has_value());
  EXPECT_FALSE(ParseCrashPoint("P1").has_value());
  EXPECT_FALSE(ParseCrashPoint(" P-1 x").has_value());
  EXPECT_FALSE(ParseCrashPoint("").has_value());
  EXPECT_FALSE(ParseCrashAction("kill").has_value());
  EXPECT_FALSE(ParseCrashAction("sigkill").has_value());
  EXPECT_FALSE(ParseCrashAction("").has_value());
  // 合法值（大小写/首尾空白容忍）仍必须解析成功。
  EXPECT_EQ(ParseCrashPoint(" p-3 "), std::optional<CrashPointId>(CrashPointId::kP3));
  EXPECT_EQ(ParseCrashAction("EXIT"), std::optional<CrashAction>(CrashAction::kExit));
  EXPECT_EQ(ParseCrashAction("Abort"), std::optional<CrashAction>(CrashAction::kAbort));
}

// reject：子进程"没崩"时 harness 必须判失败（禁止假绿；doc33 §7.3-5）。
TEST(CrashPointsTest, CrashHarnessRejectsChildThatDidNotCrash) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("no_crash_child");
  CrashChildSpec spec;
  spec.point = CrashPointId::kP1;  // 期望它崩在 P-1，但子进程工作负载不会命中任何探针
  spec.action = CrashAction::kExit;
  spec.work_dir = dir;
  spec.tag = "no-crash";
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, "no_crash"}, {kChildWorkDirEnv, dir}};
  spec.timeout = std::chrono::seconds(30);
  CrashChildResult result;
  EXPECT_FALSE(harness.RunAndValidate(spec, &result))
      << "子进程没崩（exit 0）时 harness 必须返回 false，否则就是假绿\n"
      << result.Describe();
  EXPECT_EQ(result.status, CrashChildStatus::kExited);
  EXPECT_EQ(result.exit_code, 0);
  EXPECT_EQ(result.stderr_tail.find("[crash-point] hit"), std::string::npos);
}

// gap：WAL 段链出现空洞 → 恢复必须 FENCE（拒绝启动优于静默跳过）。
TEST(CrashPointsTest, RecoveryFencesOnWalSegmentGap) {
  const auto dir = TempDir("wal_gap");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  {
    WalLog wal{wal_dir};
    wal.SetSegmentLimits(1ULL << 20U, /*segment_entries=*/2);
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    for (int index = 1; index <= 6; index++) {
      ASSERT_TRUE(wal.Append(MakeEntry(1, index, "k" + std::to_string(index) + "=v" + std::to_string(index)), &error))
          << error;
    }
  }
  const auto files = SegmentFiles(wal_dir);
  ASSERT_EQ(files.size(), 3U);
  std::error_code remove_error;
  std::filesystem::remove(files[1], remove_error);  // 删中间段（下标 3、4）
  ASSERT_FALSE(remove_error);

  MatrixRig rig;
  EXPECT_FALSE(rig.Build(dir, /*reset=*/false)) << "缺段必须 FENCE，不能静默跳过";
  EXPECT_FALSE(rig.Error().empty());
  EXPECT_NE(rig.Error().find("hole"), std::string::npos) << rig.Error();
}

// term：WAL 尾部 term 回退（3,3,2）→ 恢复必须 FENCE（不允许"一个任期两个 leader"）。
TEST(CrashPointsTest, RecoveryFencesOnWalTermRegression) {
  const auto dir = TempDir("wal_term_regression");
  const auto wal_dir = (std::filesystem::path(dir) / "wal").string();
  {
    WalLog wal{wal_dir};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    ASSERT_TRUE(wal.Append(MakeEntry(3, 1, "a"), &error)) << error;
    ASSERT_TRUE(wal.Append(MakeEntry(3, 2, "b"), &error)) << error;
    ASSERT_TRUE(wal.Append(MakeEntry(2, 3, "c"), &error)) << error;
  }
  MatrixRig rig;
  EXPECT_FALSE(rig.Build(dir, /*reset=*/false)) << "WAL term 回退必须 FENCE";
  EXPECT_NE(rig.Error().find("term_fence"), std::string::npos) << rig.Error();
}

}  // namespace

}  // namespace bustub::replica::test
