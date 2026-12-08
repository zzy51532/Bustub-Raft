//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_ack_durability_test.cpp
//
// Identification: test/recovery/wal_ack_durability_test.cpp
//
// 方向一 C2（W1/W2 写路径持久性）验收测试：
//
//   1. ACK 四条件（docs/整合/32 §3.1）：
//        W1 只看 LEADER 角色；
//        W2 只有 leader WAL write+fsync 成功才算"该条存在"（失败回滚内存日志 + index=0）；
//        W3 多数派 match 未过该下标不 ACK；
//        W4 返回 success 前状态机必须 apply 到该下标（apply 失败返回 false）。
//   2. follower AppendEntries：只有 WAL 成功才 ACK；失败回滚内存日志（F-1/F-2 路径）、
//      reply.success=false / match_index=0，leader 侧 match/next 不推进。
//      （WAL 失败用 test 侧 ToggleFailingWalStorage 注入；不改变生产磁盘格式。）
//   3. 重启恢复：ACK 过的条目重启后仍在 WAL，重新当选后重新 apply（commit/applied 不持久化）。
//   4. 崩溃点探针：P-1/P-2/P-3/F-1/F-2/F-3 通过 RaftDeps::test_hooks + WalWriter IO hook
//      接入 test/support/crash_point 的 Hook（src/** 不 include crash_point.h）；用
//      CrashHarness 真崩（fork+exec+_exit）后按 docs/整合/34 的"期望恢复状态"断言。
//
// 边界：
//   - 本文件不改 wire/disk 格式，也不改 61 API；所有注入点都是测试侧：
//       * 状态机异常：CountingStateMachine（apply 失败路径）；
//       * WAL 追加失败：ToggleFailingWalStorage 装饰器；
//       * 崩溃探针：RaftDeps::test_hooks（默认 nullptr）+ WalWriter::SetIoTestHook。
//   - 崩溃真崩依赖 POSIX fork/exec：Windows 上对应用例 GTEST_SKIP（doc33 §5.3）。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>  // NOLINT
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/raft_messages.h"
#include "replication/raft_node.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_file.h"
#include "replication/wal_writer.h"

#include "../support/crash_harness.h"
#include "../support/crash_point.h"

namespace bustub::replication {

using bustub::replica::test::CrashAction;
using bustub::replica::test::CrashChildResult;
using bustub::replica::test::CrashChildSpec;
using bustub::replica::test::CrashHarness;
using bustub::replica::test::CrashPointId;
using bustub::replica::test::kCrashExitCode;
using bustub::replica::test::MaybeCrash;

namespace {

// ── 子进程调度约定（CrashHarness 通过 env 注入；与 parent 侧 spec 一一对应）──────
constexpr const char *kChildPointEnv = "BUSTUB_C2_CRASH_POINT";
constexpr const char *kChildDirEnv = "BUSTUB_C2_CRASH_DIR";
constexpr const char *kChildTestFilter = "WalAckDurabilityTest.CrashPointChildWorkload";
constexpr const char *kWindowsSkipNote =
    "Windows：crash harness 需要 POSIX fork/exec（当前实现未提供 CreateProcess 分支）；"
    "按 doc33 §5.3 登记平台差异";

auto GetEnv(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

/** 每个用例独立目录（避免重复运行/并行执行互相污染）。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_wal_ack_durability" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  return dir.string();
}

auto WalPathForDir(const std::string &dir) -> std::string {
  return (std::filesystem::path(dir) / "wal.bin").string();
}

/** 用真实 WalFile 恢复指定目录的 WAL（父进程"重启"用）。 */
auto RecoverWalAt(const std::string &dir, std::vector<WalEntry> *entries) -> bool {
  WalFile wal{WalPathForDir(dir)};
  std::string error;
  if (!wal.Open(&error)) {
    return false;
  }
  return wal.Recover(entries, &error);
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

auto MakeEntry(int term, int index, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = index;
  entry.payload = payload;
  return entry;
}

auto MakeEntries(int term, int first_index, int count) -> std::vector<WalEntry> {
  std::vector<WalEntry> entries;
  entries.reserve(static_cast<std::size_t>(count));
  for (int offset = 0; offset < count; offset++) {
    const int index = first_index + offset;
    entries.push_back(MakeEntry(term, index, "payload-" + std::to_string(index)));
  }
  return entries;
}

/**
 * `RaftDeps::fill_append_entries` 的测试实现（生产实现是 tcp_transport.cpp 的编解码预算版本）。
 *
 * ReplicateOnce 只有在装配了这个回调时才把日志条目放进 AppendEntries；不装的话 leader
 * 永远只发心跳（独立 RaftNode 单测/工具的历史约定）。测试里没有 8MiB 帧预算，直接整段复制
 * 已经够用（条目数都很少）。
 */
void FillEntriesFromLog(const LogStore &log, int from_index, AppendEntriesRequest *request) {
  request->entries.clear();
  const int last = log.LastIndex();
  for (int index = from_index; index <= last; ++index) {
    request->entries.push_back(log.EntryAt(index));
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// 测试替身：可注入 apply 异常的状态机（W4）+ 可开关失败的 WAL 装饰器（W2 follower）
// ─────────────────────────────────────────────────────────────────────────────

/**
 * 计数/可注入异常的状态机。
 *
 * - `ThrowOnPayload(p)`：apply 到 payload == p 时抛 std::runtime_error，用来验证
 *   ApplyCommitted 的失败返回与 Propose 不 ACK（ACK W4）；
 * - 其余时候按顺序记录已 apply 的条目（可断言"ACK 后状态机已可见"）。
 *
 * RaftNode 的 apply 由 apply_mutex_ 串行化，这里的 mutex 只为跨线程读断言安全。
 */
class CountingStateMachine final : public StateMachine {
 public:
  void Apply(const WalEntry &entry) override {
    std::scoped_lock lock(mutex_);
    if (throw_on_payload_.has_value() && entry.payload == *throw_on_payload_) {
      throw std::runtime_error("injected state machine apply failure");
    }
    applied_.push_back(entry);
  }

  auto Serialize(std::vector<char> *state) -> bool override {
    state->clear();
    return true;
  }
  auto Restore(const char * /*data*/, std::size_t /*size*/) -> bool override { return true; }
  void Reset() override {
    std::scoped_lock lock(mutex_);
    applied_.clear();
  }

  void ThrowOnPayload(const std::string &payload) {
    std::scoped_lock lock(mutex_);
    throw_on_payload_ = payload;
  }
  void ClearThrow() {
    std::scoped_lock lock(mutex_);
    throw_on_payload_.reset();
  }

  auto AppliedCount() const -> std::size_t {
    std::scoped_lock lock(mutex_);
    return applied_.size();
  }
  auto HasPayload(const std::string &payload) const -> bool {
    std::scoped_lock lock(mutex_);
    return std::any_of(applied_.begin(), applied_.end(),
                       [&payload](const WalEntry &entry) { return entry.payload == payload; });
  }

 private:
  mutable std::mutex mutex_;
  std::vector<WalEntry> applied_;
  std::optional<std::string> throw_on_payload_;
};

/**
 * `WalStorage` 装饰器：按 run-time 开关注入 append/rewind 失败（其余完全透传）。
 *
 * 与 src/replication/fault_injection.h 的 `FaultyWalStorage` 的区别：那份故障计划是
 * **构造期冻结**的（按第 N 次失败，适合"election 用掉第 1 次 append"这种固定剧本）；
 * 本测试需要在"leader 已经当选、no-op 已落盘之后"再打开失败开关，因此用可切换版本，
 * 且只存在于测试代码里（不改变生产磁盘格式 / 不新增 src 钩子）。
 */
class ToggleFailingWalStorage final : public WalStorage {
 public:
  explicit ToggleFailingWalStorage(WalStorage *inner) : inner_(inner) {}

  void SetAppendsFail(bool fail) { fail_appends_.store(fail, std::memory_order_relaxed); }
  void SetRewindsFail(bool fail) { fail_rewinds_.store(fail, std::memory_order_relaxed); }
  auto InjectedFailures() const -> int { return injected_.load(std::memory_order_relaxed); }

  auto Append(const WalEntry &entry, std::string *error) -> bool override {
    return AppendBatch(std::vector<WalEntry>{entry}, error);
  }

  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override {
    if (fail_appends_.load(std::memory_order_relaxed)) {
      injected_.fetch_add(1, std::memory_order_relaxed);
      if (error != nullptr) {
        *error = "injected wal append failure";
      }
      return false;
    }
    return inner_->AppendBatch(entries, error);
  }

  auto RewindTo(std::size_t records, std::string *error) -> bool override {
    if (fail_rewinds_.load(std::memory_order_relaxed)) {
      injected_.fetch_add(1, std::memory_order_relaxed);
      if (error != nullptr) {
        *error = "injected wal rewind failure";
      }
      return false;
    }
    return inner_->RewindTo(records, error);
  }

  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool override {
    return inner_->Recover(entries, error);
  }
  auto Reset(std::string *error) -> bool override { return inner_->Reset(error); }
  auto SizeBytes() const -> std::uint64_t override { return inner_->SizeBytes(); }
  auto RecordCount() const -> std::size_t override { return inner_->RecordCount(); }
  auto FsyncCount() const -> std::uint64_t override { return inner_->FsyncCount(); }
  auto SegmentCount() const -> std::size_t override { return inner_->SegmentCount(); }
  void SetBaseIndex(int index) override { inner_->SetBaseIndex(index); }
  auto BaseIndex() const -> int override { return inner_->BaseIndex(); }
  auto NextAppendIndex() const -> int override { return inner_->NextAppendIndex(); }
  auto TruncateBefore(int index, std::string *error) -> bool override {
    return inner_->TruncateBefore(index, error);
  }

 private:
  WalStorage *inner_;
  std::atomic<bool> fail_appends_{false};
  std::atomic<bool> fail_rewinds_{false};
  std::atomic<int> injected_{0};
};

// ─────────────────────────────────────────────────────────────────────────────
// 单进程独立 RaftNode rig（真实 WalFile/WalWriter/InMemoryRaftTransport）
//
// 直接构造 RaftNode（ReplicaServer 内部同一个装配方式），不依赖端口/SQL：
//   - 单节点：StartRaft 后自己当选，Propose 走完整持久化+commit+apply；
//   - 多节点：transport handler 由用例注入（假 peer / 转发给另一个真 RaftNode）；
//   - follower：start_raft=false 时直接调 AppendEntries，验证入站写路径。
// ─────────────────────────────────────────────────────────────────────────────

struct RigOptions {
  std::string dir;
  bool reset_dir{true};
  int cluster_size{1};
  bool failing_storage{false};
  StateMachine *state_machine{nullptr};  // nullptr = 内部 LogPrefixStateMachine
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

    wal_path_ = WalPathForDir(options.dir);
    wal_ = std::make_unique<WalFile>(wal_path_);
    std::string error;
    if (!wal_->Open(&error)) {
      error_ = "open wal: " + error;
      return false;
    }
    WalStorage *storage = wal_.get();
    if (options.failing_storage) {
      failing_ = std::make_unique<ToggleFailingWalStorage>(wal_.get());
      storage = failing_.get();
    }
    storage_ = storage;
    writer_ = std::make_unique<WalWriter>(storage_);
    host_ = std::make_unique<StateMachineHost>(options.state_machine == nullptr ? &default_machine_
                                                                                : options.state_machine);
    node_ = std::make_unique<RaftNode>();

    RaftDeps deps;
    deps.wal_storage = storage_;
    deps.wal_writer = writer_.get();
    deps.state_machine_host = host_.get();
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

  /** 显式启动 raft 线程（Build 时 start_raft=false 的用例在注入 transport handler 后调用）。 */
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

  auto WaitLeader(int timeout_ms) -> bool {
    return node_ != nullptr &&
           WaitUntil([this] { return node_->GetRole() == Role::LEADER; }, timeout_ms);
  }
  auto WaitLeaderCommitted(int timeout_ms) -> bool {
    return node_ != nullptr &&
           WaitUntil(
               [this] { return node_->GetRole() == Role::LEADER && node_->CurrentTermCommitted(); }, timeout_ms);
  }

  auto Node() -> RaftNode * { return node_.get(); }
  auto Writer() -> WalWriter * { return writer_.get(); }
  auto Transport() -> InMemoryRaftTransport * { return &transport_; }
  auto FailingStorage() -> ToggleFailingWalStorage * { return failing_.get(); }
  auto DefaultMachine() -> LogPrefixStateMachine * { return &default_machine_; }
  auto WalPath() const -> const std::string & { return wal_path_; }
  auto Error() const -> const std::string & { return error_; }
  auto RecoverEntries(std::vector<WalEntry> *entries) -> bool {
    WalFile reader{wal_path_};
    std::string error;
    if (!reader.Open(&error)) {
      return false;
    }
    return reader.Recover(entries, &error);
  }
  void SetHooks(const RaftTestHooks &hooks) {
    if (node_ != nullptr) {
      node_->Deps().test_hooks = hooks;
    }
  }
  void SetWalIoHook(WalWriter::IoTestHook hook) {
    if (writer_ != nullptr) {
      writer_->SetIoTestHook(hook);
    }
  }

 private:
  RigOptions options_;
  std::string wal_path_;
  std::string error_;
  LogPrefixStateMachine default_machine_;  // 必须比 host_ 活得久
  std::unique_ptr<WalFile> wal_;
  std::unique_ptr<ToggleFailingWalStorage> failing_;
  WalStorage *storage_{nullptr};
  std::unique_ptr<WalWriter> writer_;
  std::unique_ptr<StateMachineHost> host_;
  InMemoryRaftTransport transport_;
  std::unique_ptr<RaftNode> node_;
};

// ─────────────────────────────────────────────────────────────────────────────
// 崩溃点 Hook：test 侧回调 → crash_point::Hit
//
// 生产代码只调用 RaftDeps::test_hooks 的函数指针；这里把每个点接到对应的崩溃点，
// 由 BUSTUB_CRASH_POINT 决定到底哪个点真崩（其它 Hit 立即返回）。
// ─────────────────────────────────────────────────────────────────────────────

void CrashHookBeforeWalAppend(int /*index*/) { MaybeCrash(CrashPointId::kP1); }
void CrashHookAfterWalAppend(int /*index*/) { MaybeCrash(CrashPointId::kP3); }
void CrashHookFollowerBeforeWalWrite(int /*last_index*/) { MaybeCrash(CrashPointId::kF1); }
void CrashHookFollowerAfterRewind(int /*last_index*/) { MaybeCrash(CrashPointId::kF2); }
void CrashHookFollowerAfterWalFsync(int /*last_index*/) { MaybeCrash(CrashPointId::kF3); }
void CrashHookWalIoBeforeWrite() { MaybeCrash(CrashPointId::kP2); }

auto AllHooks() -> RaftTestHooks {
  RaftTestHooks hooks;
  hooks.before_wal_append = &CrashHookBeforeWalAppend;
  hooks.after_wal_append = &CrashHookAfterWalAppend;
  hooks.follower_before_wal_write = &CrashHookFollowerBeforeWalWrite;
  hooks.follower_after_rewind = &CrashHookFollowerAfterRewind;
  hooks.follower_after_wal_fsync = &CrashHookFollowerAfterWalFsync;
  return hooks;
}

auto IsProposeCrashPoint(CrashPointId point) -> bool {
  return point == CrashPointId::kP1 || point == CrashPointId::kP2 || point == CrashPointId::kP3;
}

auto IsFollowerCrashPoint(CrashPointId point) -> bool {
  return point == CrashPointId::kF1 || point == CrashPointId::kF2 || point == CrashPointId::kF3;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// W2 基础：WalWriter::Append 的返回值语义 = "write+fsync 完成"
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, WalWriterAppendReturnsOnlyAfterFsync) {
  const auto dir = TempDir("wal_writer_append");
  const auto path = WalPathForDir(dir);

  WalFile wal{path};
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;
  WalWriter writer{&wal};
  ASSERT_TRUE(writer.Start(&error)) << error;

  WalEntry entry = MakeEntry(3, 1, "durable");
  ASSERT_TRUE(writer.Append(entry, &error)) << error;
  EXPECT_GE(writer.FsyncCount(), 1U) << "Append 返回 true 时至少已经 fsync 过一次";
  EXPECT_EQ(writer.RecordsAppended(), 1U);

  // 独立句柄立刻能 recover 出这条记录：true 的语义是"已经落盘"，不是"已入队"。
  WalFile reader{path};
  ASSERT_TRUE(reader.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reader.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 1U) << "Append 返回后记录必须已在磁盘上";
  EXPECT_EQ(entries[0].payload, "durable");

  writer.Stop();
}

// ─────────────────────────────────────────────────────────────────────────────
// ACK W1：非 LEADER 不得 ACK
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, ProposeRequiresLeaderRole) {
  RigOptions options;
  options.dir = TempDir("not_leader");
  options.start_raft = false;  // 保持 FOLLOWER

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  ASSERT_EQ(rig.Node()->GetRole(), Role::FOLLOWER);

  const auto reply = rig.Node()->Propose("not-leader-write", 1);
  EXPECT_FALSE(reply.success) << "W1：非 LEADER 不得 ACK";
  EXPECT_EQ(rig.Node()->LogSize(), 0) << "W1 拒绝发生在内存日志/WAL 之前";
  EXPECT_EQ(rig.Node()->PersistErrors(), 0);
  rig.Shutdown();
}

// ─────────────────────────────────────────────────────────────────────────────
// ACK 正路径：成功 ACK 时持久化 / 多数派 / commit / apply 四条都成立
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, ProposeAckImpliesPersistCommitAndApply) {
  CountingStateMachine machine;
  RigOptions options;
  options.dir = TempDir("ack_happy_path");
  options.state_machine = &machine;

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  ASSERT_TRUE(rig.WaitLeaderCommitted(5000)) << "单节点应能当选并提交 no-op";
  const int noop_index = rig.Node()->LogSize();
  ASSERT_GE(noop_index, 1);

  const auto reply = rig.Node()->Propose("ack-me", 7);
  ASSERT_TRUE(reply.success) << "单节点 leader 的写应当成功（term=" << reply.term << "）";
  EXPECT_EQ(reply.term, rig.Node()->Term());

  // W3：多数派（单节点 = 自己）已提交到该下标；W4：状态机已 apply 到该下标。
  EXPECT_GE(rig.Node()->CommitIndex(), reply.index);
  EXPECT_GE(rig.Node()->LastApplied(), reply.index);
  EXPECT_TRUE(machine.HasPayload("ack-me")) << "W4：ACK 前状态机必须已可见";
  EXPECT_EQ(machine.AppliedCount(), static_cast<std::size_t>(rig.Node()->LastApplied()));

  // W2：ACK 返回时 WAL 已经落盘（独立句柄立刻 recover 得到全部记录）。
  std::vector<WalEntry> entries;
  WalFile reader{rig.WalPath()};
  std::string error;
  ASSERT_TRUE(reader.Open(&error)) << error;
  ASSERT_TRUE(reader.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), static_cast<std::size_t>(rig.Node()->LogSize()));
  ASSERT_FALSE(entries.empty());
  EXPECT_EQ(entries.back().payload, "ack-me") << "W2：ACK 返回时 leader WAL 已 fsync";

  rig.Shutdown();
}

// ─────────────────────────────────────────────────────────────────────────────
// ACK W2：leader WAL 失败不得 ACK；内存日志回滚 + index=0 + match/next 夹回
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, ProposeWalFailureNeverAcksAndRollsBackMemoryLog) {
  CountingStateMachine machine;
  RigOptions options;
  options.dir = TempDir("propose_wal_fail");
  options.state_machine = &machine;
  options.failing_storage = true;

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  ASSERT_TRUE(rig.WaitLeaderCommitted(5000)) << "单节点应能当选并提交 no-op";
  const int before_index = rig.Node()->LogSize();
  ASSERT_GE(before_index, 1);

  rig.FailingStorage()->SetAppendsFail(true);
  const auto reply = rig.Node()->Propose("will-fail", 11);
  EXPECT_FALSE(reply.success) << "W2：WAL append/fsync 失败绝不能 ACK";
  EXPECT_EQ(reply.index, 0) << "W2：失败回复的 index 不能指向不存在的条目";
  EXPECT_EQ(rig.Node()->LogSize(), before_index) << "W2/R-INV-06：内存日志必须回滚到本条之前";
  EXPECT_GE(rig.Node()->PersistErrors(), 1);
  EXPECT_EQ(rig.Node()->CommitIndex(), before_index) << "失败的条目不参与提交（commit 仍停在 no-op）";
  EXPECT_FALSE(machine.HasPayload("will-fail")) << "未持久化的条目不应当被 apply";

  // 恢复磁盘后重试：同一逻辑写入可以成功（W2 失败语义 = 该条不算存在，可重试）。
  rig.FailingStorage()->SetAppendsFail(false);
  const auto retry = rig.Node()->Propose("will-succeed", 12);
  ASSERT_TRUE(retry.success) << "WAL 恢复后重试应当成功";
  EXPECT_GT(retry.index, before_index);
  EXPECT_GE(rig.Node()->LastApplied(), retry.index);
  EXPECT_TRUE(machine.HasPayload("will-succeed"));

  rig.Shutdown();
  std::vector<WalEntry> entries;
  ASSERT_TRUE(rig.RecoverEntries(&entries)) << "WAL 必须可恢复";
  ASSERT_EQ(entries.size(), static_cast<std::size_t>(retry.index)) << "失败条目不得留在 WAL 里";
  EXPECT_EQ(entries.back().payload, "will-succeed");
}

// ─────────────────────────────────────────────────────────────────────────────
// ACK W3：leader 本地已持久化，但没有多数派 commit 时不得 ACK
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, ProposeWithoutMajorityNeverAcks) {
  RigOptions options;
  options.dir = TempDir("no_majority");
  options.cluster_size = 3;  // 需要 self + 1 个 peer 才能提交
  options.start_raft = false;
  options.election_timeout_ms = 600;
  options.heartbeat_ms = 20;

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  // 两个 peer 的投票都成功（能当选），但 AppendEntries 永远失败（无法凑多数派）。
  rig.Transport()->vote_handler = [](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) {
    reply->term = request.term;
    reply->granted = true;
    return true;
  };
  rig.Transport()->append_handler = [](int /*peer*/, const AppendEntriesRequest & /*request*/,
                                       AppendEntriesReply * /*reply*/) { return false; };
  rig.StartRaft();
  ASSERT_TRUE(rig.WaitLeader(6000)) << "3 节点 + 假投票应能当选";

  ProposeReply reply;
  std::thread propose_thread([&]() { reply = rig.Node()->Propose("no-majority", 21); });
  // 等到 Propose 已经持久化本地日志、且确实没有提交（W2 成立、W3 不成立）。
  ASSERT_TRUE(WaitUntil(
      [&]() {
        return rig.Node()->LogSize() >= 2 && rig.Node()->CommitIndex() < rig.Node()->LogSize();
      },
      3000));
  const int commit_seen = rig.Node()->CommitIndex();
  const int local_last = rig.Node()->LogSize();
  EXPECT_LT(commit_seen, local_last) << "W3：没有多数派时 commit 不得越过本节点最后一条";

  // 提前结束等待：用更高 term 的 AppendEntries 让本节点退位（Propose 的等待循环会立即失败返回）。
  AppendEntriesRequest step_down;
  step_down.term = rig.Node()->Term() + 1;
  step_down.leader_id = 1;
  (void)rig.Node()->AppendEntries(step_down);

  if (propose_thread.joinable()) {
    propose_thread.join();
  }
  EXPECT_FALSE(reply.success) << "W3：多数派未确认前绝不能 ACK";
  EXPECT_GT(reply.index, 0) << "超时/退位失败回复仍允许带 index>0（该条可能后续被提交）";
  EXPECT_LE(commit_seen, reply.index - 1);

  rig.Shutdown();
  std::vector<WalEntry> entries;
  ASSERT_TRUE(rig.RecoverEntries(&entries));
  EXPECT_GE(entries.size(), 2U) << "W2 已持久化的本地日志不受 W3 失败影响";
}

// ─────────────────────────────────────────────────────────────────────────────
// ACK W4：状态机 apply 失败时不得 ACK；恢复后可以重新应用并成功
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, ProposeApplyFailureNeverAcksThenRecovers) {
  CountingStateMachine machine;
  RigOptions options;
  options.dir = TempDir("apply_failure");
  options.state_machine = &machine;

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  ASSERT_TRUE(rig.WaitLeaderCommitted(5000));
  const int applied_before = static_cast<int>(machine.AppliedCount());

  machine.ThrowOnPayload("boom");
  const auto reply = rig.Node()->Propose("boom", 31);
  EXPECT_FALSE(reply.success) << "W4：apply 失败不得 ACK";
  EXPECT_GE(rig.Node()->ApplyErrors(), 1) << "G1：apply 失败必须有可观测计数";
  EXPECT_EQ(static_cast<int>(machine.AppliedCount()), applied_before)
      << "apply 异常后 last_applied_ 不推进（不假装成功）";
  EXPECT_LT(rig.Node()->LastApplied(), reply.index);

  // 去掉注入后重试：之前提交的条目与本次条目都会按序 apply（幂等重试语义由状态机保证）。
  machine.ClearThrow();
  const auto retry = rig.Node()->Propose("ok-after-recover", 32);
  ASSERT_TRUE(retry.success) << "apply 恢复后同 leader 重试应当成功";
  EXPECT_GE(rig.Node()->LastApplied(), retry.index);
  EXPECT_TRUE(machine.HasPayload("boom"));
  EXPECT_TRUE(machine.HasPayload("ok-after-recover"));

  rig.Shutdown();
}

// ─────────────────────────────────────────────────────────────────────────────
// follower W2：只有 WAL 成功才 ACK；失败回滚内存日志、match_index=0；重发幂等成功
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, FollowerAckRequiresWalSuccessAndRollsBack) {
  CountingStateMachine machine;
  RigOptions options;
  options.dir = TempDir("follower_wal_fail");
  options.state_machine = &machine;
  options.failing_storage = true;
  options.start_raft = false;  // 纯 follower：直接调 AppendEntries

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  auto *node = rig.Node();

  AppendEntriesRequest request;
  request.term = 1;
  request.leader_id = 1;
  request.prev_log_index = 0;
  request.prev_log_term = 0;
  request.leader_commit = 2;
  request.entries = MakeEntries(1, 1, 3);

  rig.FailingStorage()->SetAppendsFail(true);
  const auto failed = node->AppendEntries(request);
  EXPECT_FALSE(failed.success) << "W2-follower：WAL 失败绝不能 ACK";
  EXPECT_EQ(failed.match_index, 0) << "失败回复不得回报 match，leader 侧 match/next 不推进";
  EXPECT_EQ(node->LogSize(), 0) << "W2-follower：内存日志必须回滚到请求之前（F-1 语义）";
  EXPECT_GE(node->PersistErrors(), 1);
  EXPECT_EQ(static_cast<int>(machine.AppliedCount()), 0);

  // leader 重发同一批：WAL 恢复后必须成功；重复 AE 幂等（同 index+term 跳过）。
  rig.FailingStorage()->SetAppendsFail(false);
  const auto accepted = node->AppendEntries(request);
  ASSERT_TRUE(accepted.success) << "WAL 恢复后重发应当被接受";
  EXPECT_EQ(accepted.match_index, 3);
  EXPECT_EQ(node->LogSize(), 3);
  EXPECT_EQ(node->CommitIndex(), 2);
  EXPECT_GE(node->LastApplied(), 2);

  // 同一条请求再发一次：幂等，不重复追加。
  const auto idempotent = node->AppendEntries(request);
  EXPECT_TRUE(idempotent.success);
  EXPECT_EQ(node->LogSize(), 3) << "重复 AE 必须幂等跳过（F-3/F-4 语义）";

  rig.Shutdown();
  std::vector<WalEntry> entries;
  ASSERT_TRUE(rig.RecoverEntries(&entries));
  ASSERT_EQ(entries.size(), 3U);
  EXPECT_EQ(entries[2].payload, "payload-3");
}

// ─────────────────────────────────────────────────────────────────────────────
// follower W2：冲突截断后 WAL 失败 —— 必须回滚内存日志（F-2），且 persisted 进度夹回
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, FollowerConflictRewindFailureRollsBackMemoryLog) {
  RigOptions options;
  options.dir = TempDir("follower_conflict_rollback");
  options.failing_storage = true;
  options.start_raft = false;

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  auto *node = rig.Node();

  AppendEntriesRequest first;
  first.term = 1;
  first.leader_id = 1;
  first.prev_log_index = 0;
  first.prev_log_term = 0;
  first.entries = MakeEntries(1, 1, 3);
  ASSERT_TRUE(node->AppendEntries(first).success);
  ASSERT_EQ(node->LogSize(), 3);

  // 冲突：index 2/3 的 term 从 1 变成 2；WAL RewindTo 成功、re-append 失败。
  rig.FailingStorage()->SetAppendsFail(true);
  AppendEntriesRequest conflict;
  conflict.term = 2;
  conflict.leader_id = 1;
  conflict.prev_log_index = 1;
  conflict.prev_log_term = 1;
  conflict.entries = MakeEntries(2, 2, 2);
  const auto failed = node->AppendEntries(conflict);
  EXPECT_FALSE(failed.success) << "F-2：截断后的 re-append 失败不得 ACK";
  EXPECT_EQ(node->LogSize(), 3) << "F-2 回滚：内存日志必须恢复成请求之前的 3 条";
  EXPECT_EQ(node->Log().TermAt(2), 1) << "被替换的旧尾部必须原样找回";
  EXPECT_EQ(node->Log().TermAt(3), 1);
  EXPECT_GE(node->PersistErrors(), 1);

  // 重发同一冲突请求：幂等成功，最终日志是新 term 的 3 条。
  rig.FailingStorage()->SetAppendsFail(false);
  const auto accepted = node->AppendEntries(conflict);
  ASSERT_TRUE(accepted.success);
  EXPECT_EQ(node->LogSize(), 3);
  EXPECT_EQ(node->Log().TermAt(2), 2);
  EXPECT_EQ(node->Log().TermAt(3), 2);

  rig.Shutdown();
  std::vector<WalEntry> entries;
  ASSERT_TRUE(rig.RecoverEntries(&entries));
  ASSERT_EQ(entries.size(), 3U) << "冲突截断必须同步截断 WAL 文件";
  EXPECT_EQ(entries[1].term, 2);
  EXPECT_EQ(entries[2].term, 2);
}

// ─────────────────────────────────────────────────────────────────────────────
// follower W2 对 leader 的影响：ACK=false 时 leader 的 match/next 不推进
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, FollowerWalFailureDoesNotAdvanceLeaderMatch) {
  // follower：真实 RaftNode（不跑自己的 raft 线程，只收 AppendEntries）
  CountingStateMachine follower_machine;
  RigOptions follower_options;
  follower_options.dir = TempDir("leader_match_follower");
  follower_options.state_machine = &follower_machine;
  follower_options.failing_storage = true;
  follower_options.start_raft = false;
  NodeRig follower;
  ASSERT_TRUE(follower.Build(follower_options)) << follower.Error();

  // leader：2 节点，peer 1 的 RPC 直接转发给上面的真 follower。
  RigOptions leader_options;
  leader_options.dir = TempDir("leader_match_leader");
  leader_options.cluster_size = 2;
  leader_options.start_raft = false;
  leader_options.election_timeout_ms = 300;
  leader_options.heartbeat_ms = 20;
  NodeRig leader;
  ASSERT_TRUE(leader.Build(leader_options)) << leader.Error();
  leader.Transport()->vote_handler = [](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) {
    reply->term = request.term;
    reply->granted = true;
    return true;
  };
  leader.Transport()->append_handler = [&follower](int /*peer*/, const AppendEntriesRequest &request,
                                                   AppendEntriesReply *reply) {
    *reply = follower.Node()->AppendEntries(request);
    return true;
  };
  leader.StartRaft();
  ASSERT_TRUE(leader.WaitLeaderCommitted(6000)) << "2 节点（peer 由真 follower 应答）应能当选并提交 no-op";
  ASSERT_GE(leader.Node()->PeerMatchIndex(1), 1) << "健康 follower 应立即匹配 no-op";

  // 让 follower 的 WAL 失败：leader 的下一轮复制只能收到 success=false。
  follower.FailingStorage()->SetAppendsFail(true);

  ProposeReply reply;
  std::thread propose_thread([&]() { reply = leader.Node()->Propose("follower-wal-fail", 41); });

  // W2：follower ACK=false ⇒ leader 的 match 不得推进；follower 内存日志也不得留下未持久条目。
  const bool match_stalled = WaitUntil(
      [&]() {
        return follower.Node()->PersistErrors() >= 1 && leader.Node()->PeerMatchIndex(1) == 1 &&
               follower.Node()->LogSize() == 1;
      },
      3000);
  EXPECT_TRUE(match_stalled) << "follower WAL 失败：match 不得推进（"
                             << "match=" << leader.Node()->PeerMatchIndex(1)
                             << ", follower_log=" << follower.Node()->LogSize() << "）";
  EXPECT_LT(leader.Node()->CommitIndex(), 2) << "match 未推进 ⇒ 该条不得被提交";
  EXPECT_EQ(leader.Node()->PeerMatchIndex(1), 1);
  EXPECT_LE(leader.Node()->PeerNextIndex(1), 2) << "W2-follower：失败回包只能让 next 回退，不得推进";

  // 恢复 follower 的 WAL：Propose 的重试循环应把 match 推上去并成功 ACK。
  follower.FailingStorage()->SetAppendsFail(false);
  if (propose_thread.joinable()) {
    propose_thread.join();
  }
  ASSERT_TRUE(reply.success) << "follower WAL 恢复后 leader 应能完成多数派提交并 ACK";
  EXPECT_GE(leader.Node()->PeerMatchIndex(1), reply.index);
  EXPECT_GE(leader.Node()->CommitIndex(), reply.index);

  leader.Shutdown();
  follower.Shutdown();
}

// ─────────────────────────────────────────────────────────────────────────────
// 重启恢复：ACK 过的条目在 WAL 尾部；重新当选后按 base 重新 apply
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, RestartRecoversAckedWalTailAndReapplies) {
  const auto dir = TempDir("restart_recovery");
  int log_size_after_acks = 0;
  int acked_last_index = 0;

  {
    CountingStateMachine machine;
    RigOptions options;
    options.dir = dir;
    options.state_machine = &machine;
    NodeRig rig;
    ASSERT_TRUE(rig.Build(options)) << rig.Error();
    ASSERT_TRUE(rig.WaitLeaderCommitted(5000));

    const auto first = rig.Node()->Propose("v1", 1);
    ASSERT_TRUE(first.success);
    const auto second = rig.Node()->Propose("v2", 2);
    ASSERT_TRUE(second.success);
    acked_last_index = second.index;
    log_size_after_acks = rig.Node()->LogSize();
    EXPECT_GE(log_size_after_acks, acked_last_index);
    EXPECT_EQ(static_cast<int>(machine.AppliedCount()), log_size_after_acks);

    rig.Shutdown();
  }

  // 重启：同一目录重新装配（RecoverFromWal 只恢复 WAL 尾部；commit/last_applied 从 base 重来）。
  CountingStateMachine restored_machine;
  RigOptions options;
  options.dir = dir;
  options.reset_dir = false;  // 保留 WAL 文件
  options.state_machine = &restored_machine;
  options.start_raft = false;
  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  EXPECT_EQ(rig.Node()->LogSize(), log_size_after_acks) << "ACK 过的 WAL 尾部重启后必须还在";
  EXPECT_EQ(rig.Node()->CommitIndex(), 0) << "commit 不持久化：重启从 base 重新推进";
  EXPECT_EQ(rig.Node()->LastApplied(), 0) << "重启后不得提前 apply 未重新确认的尾部";
  EXPECT_EQ(static_cast<int>(restored_machine.AppliedCount()), 0);

  // 重新当选：no-op 提交后，旧尾部按序重新 apply（docs/整合/34 §0-4 语义）。
  rig.StartRaft();
  ASSERT_TRUE(rig.WaitLeaderCommitted(6000)) << "重启后应能重新当选";
  ASSERT_TRUE(WaitUntil(
      [&]() { return rig.Node()->LastApplied() >= log_size_after_acks; }, 5000))
      << "重新当选后必须把恢复出的尾部重新 apply 到状态机";
  EXPECT_TRUE(restored_machine.HasPayload("v1"));
  EXPECT_TRUE(restored_machine.HasPayload("v2"));
  EXPECT_EQ(static_cast<int>(restored_machine.AppliedCount()), rig.Node()->LastApplied());
  EXPECT_GE(rig.Node()->LogSize(), log_size_after_acks);
  EXPECT_EQ(rig.Node()->LastApplied() > 0, true);

  rig.Shutdown();
}

// ─────────────────────────────────────────────────────────────────────────────
// 子进程工作负载：由 CrashHarness 以 --gtest_filter=... 调度；正常运行跳过。
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, CrashPointChildWorkload) {
  const auto point_name = GetEnv(kChildPointEnv);
  if (point_name.empty()) {
    GTEST_SKIP() << "child-only：本用例只由 CrashHarness 以 --gtest_filter=" << kChildTestFilter
                 << " 调度（含 CTest/gtest_discover_tests 的常规运行）；直接跑时跳过";
  }
  const auto dir = GetEnv(kChildDirEnv);
  ASSERT_FALSE(dir.empty()) << "子进程缺少环境变量 " << kChildDirEnv;
  const auto parsed = bustub::replica::test::ParseCrashPoint(point_name);
  ASSERT_TRUE(parsed.has_value()) << "非法崩溃点名：" << point_name;
  const auto point = *parsed;

  // 使用真实 RaftNode + WalFile + WalWriter 装配；崩溃点由 RaftDeps::test_hooks 触发。
  RigOptions options;
  options.dir = dir;
  options.reset_dir = false;
  options.cluster_size = 1;
  options.start_raft = IsProposeCrashPoint(point);

  NodeRig rig;
  ASSERT_TRUE(rig.Build(options)) << rig.Error();
  rig.SetHooks(AllHooks());

  if (IsProposeCrashPoint(point)) {
    ASSERT_TRUE(rig.WaitLeaderCommitted(8000)) << "子进程工作负载：单节点 leader 未就绪";
    // P-2 需要 IO 线程内的探针；leader 选举的 no-op 已经落盘，这里再装探针只命中 Propose。
    rig.SetWalIoHook(&CrashHookWalIoBeforeWrite);
    const auto reply = rig.Node()->Propose("crash-me", 77);
    FAIL() << "崩溃点 " << point_name << " 未命中（Propose 已返回 success=" << reply.success
           << "；检查 BUSTUB_CRASH_POINT=" << GetEnv("BUSTUB_CRASH_POINT") << "）";
  }

  // F 类：作为 follower 直接收 AppendEntries。
  ASSERT_TRUE(IsFollowerCrashPoint(point)) << "未知崩溃点类别：" << point_name;
  AppendEntriesRequest first;
  first.term = 1;
  first.leader_id = 1;
  first.prev_log_index = 0;
  first.prev_log_term = 0;
  first.entries = MakeEntries(1, 1, 3);
  const auto first_reply = rig.Node()->AppendEntries(first);
  ASSERT_TRUE(first_reply.success) << "F-2 需要先建立 3 条前缀日志；第一轮 AE 应成功";
  if (point == CrashPointId::kF2) {
    AppendEntriesRequest conflict;
    conflict.term = 2;
    conflict.leader_id = 1;
    conflict.prev_log_index = 1;
    conflict.prev_log_term = 1;
    conflict.entries = MakeEntries(2, 2, 2);
    (void)rig.Node()->AppendEntries(conflict);
  }
  FAIL() << "崩溃点 " << point_name << " 未命中（检查 BUSTUB_CRASH_POINT=" << GetEnv("BUSTUB_CRASH_POINT")
         << "）";
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩 + 重启恢复：P-1/P-2/P-3（leader Propose 写路径）/ F-1/F-2/F-3（follower 入站）
//
// 父进程用 CrashHarness 跑同一测试二进制的子进程工作负载；子进程在 RaftNode 的
// test hook 指令边界调用 crash_point::Hit → _exit(9)（等价 kill -9，跳过析构/close/flush）。
// 父进程收尸后在同一目录用真实 WalFile 恢复，按 docs/整合/34 的"期望恢复状态"断言。
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalAckDurabilityTest, CrashPointsP2P3F2F3RecoverAsDocumented) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }

  struct CrashCase {
    CrashPointId point;
    const char *name;
    std::size_t expected_records;
    bool expect_crash_payload;
  };
  // 必测 P-2/P-3/F-2/F-3；顺带把 P-1/F-1 也接上（探针已接线，成本很低）。
  const CrashCase cases[] = {
      {CrashPointId::kP1, "P-1", 1U, false},
      {CrashPointId::kP2, "P-2", 1U, false},
      {CrashPointId::kP3, "P-3", 2U, true},
      {CrashPointId::kF1, "F-1", 0U, false},
      {CrashPointId::kF2, "F-2", 1U, false},
      {CrashPointId::kF3, "F-3", 3U, false},
  };

  for (const auto &test_case : cases) {
    SCOPED_TRACE(test_case.name);
    const auto dir = TempDir(std::string("crash_recovery_") + test_case.name);

    CrashChildSpec spec;
    spec.point = test_case.point;
    spec.action = CrashAction::kExit;  // _exit(9) ≈ kill -9：跳过析构/close/flush
    spec.work_dir = dir;
    spec.tag = test_case.name;
    spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
    spec.env = {{kChildPointEnv, test_case.name}, {kChildDirEnv, dir}};
    spec.timeout = std::chrono::seconds(30);

    CrashChildResult result;
    ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();
    EXPECT_TRUE(result.Exited());
    EXPECT_EQ(result.exit_code, kCrashExitCode);
    EXPECT_NE(result.stderr_tail.find(std::string("[crash-point] hit ") + test_case.name),
              std::string::npos)
        << "必须能证明真崩在指定点，而不是碰巧退出码 9\n"
        << result.Describe();

    std::vector<WalEntry> entries;
    ASSERT_TRUE(RecoverWalAt(dir, &entries)) << "崩溃点 " << test_case.name << " 后 WAL 必须可恢复";
    EXPECT_EQ(entries.size(), test_case.expected_records)
        << test_case.name << " 的期望恢复状态见 docs/整合/34 §2（P/F 类表格）";
    if (test_case.expect_crash_payload) {
      ASSERT_FALSE(entries.empty());
      EXPECT_EQ(entries.back().payload, "crash-me") << "P-3：fsync 已成功的条目恢复后必须存在";
    }
  }
}

}  // namespace bustub::replication
