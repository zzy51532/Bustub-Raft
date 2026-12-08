//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// recovery_e2e_test.cpp
//
// Identification: test/recovery/recovery_e2e_test.cpp
//
// 方向一 P0-5（docs/整合/37 §2 P0-5）：崩溃 → 重启 → 查询 → 快照 → PITR 的
// 恢复端到端测试。补齐 doc33 §C6 原计划交付但一直未交付的 `recovery_e2e_test`。
//
// 覆盖（验收口径：至少 WAL 恢复 / 快照恢复 / term 不回退）：
//   1. WalRecoveryAfterRestartKeepsAckedPrefixAndServesQueries
//      已 ACK 的 KV 写入 → 停机 → 同一目录重启（真实 WalLog 恢复）→ 断言
//      LastApplied/CommitIndex/状态机内容 → App Start 后 `Query` 读回（read-your-writes）；
//   2. SnapshotRecoveryRestoresBaseAndReplaysWalTail
//      写 4 条 → `TakeSnapshot`（v2 世代 + WAL 回收）→ 再写 3 条 → 重启：断言快照
//      base 被恢复、快照之后的 WAL 尾巴被重放（状态 = 7 条 KV）、`SnapshotIndex` 前进；
//   3. RestartPreservesTermAndRejectsRollback
//      正常重启 `Term()` 不回退；重启后再选举 term 单调递增；把 HST1 人工写成更低的
//      term 后重启必须被 `term_fence` 拒绝（宁可拒绝启动也不带病服务）；
//   4. RealCrashThenRestartRecoversAckedWrites（POSIX；Windows GTEST_SKIP）
//      `CrashHarness` fork+exec 同一测试二进制：子进程等 leader → 提交 5 条拿到 ACK →
//      `_Exit(9)` 真崩（跳过全部析构/flush）→ 父进程在同一目录重启并断言 ACK 前缀
//      全部恢复、`Query` 可读；
//   5. PitrRestoreToTargetIndexThenQueryAndTerm（需要 `BUSTUB_PITR_BIN`/`bin/bustub-pitr`）
//      真实节点写 8 条 → 快照 → 归档（`ReplicaArchiveService` 上传快照 + WAL 段 +
//      timeline 到 file:// 对象存储）→ `bustub-pitr` 进程级恢复到 target index（target
//      比最后一条少 1，验证"只恢复到 target，丢弃 target 之后的记录"）→ 用恢复目录
//      重启节点：断言 LastApplied==target、快照之后的记录在、target 之后的记录不在、
//      term >= target term、启动后可 `Query`。缺 PITR 二进制时明确 GTEST_SKIP（CI 会在
//      单测阶段前构建 `bustub-pitr`，见 scripts/linux/ci.sh）。
//
// 有界等待 + 诊断：所有等待都用 `WaitUntil`（20ms 轮询、有限超时），失败时打印
// 节点 role/term/commit/applied/log 诊断，不无限 sleep/重试。
//
// 边界（诚实声明）：
//   - 不改 wire / disk 字节格式 / 61 API：本测试只消费既有生产装配（ReplicaBuilder/
//     ReplicaApp/WalLog/SnapshotStore/HardState/SnapshotStore/ReplicaArchiveService）；
//   - 真崩用例依赖 POSIX fork/exec（与 crash_points_test 同一 harness），Windows 上
//     按平台差异 GTEST_SKIP；
//   - PITR 用例是**进程级** e2e（独立 `bustub-pitr` 进程 + 独立恢复目录），其余用例
//     为同进程多线程/多世代 e2e。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_archive_service.h"
#include "bustub_replica/replica_builder.h"
#include "gtest/gtest.h"

#include "../support/crash_harness.h"
#include "replication/client_messages.h"
#include "replication/hard_state.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/object_store.h"
#include "replication/raft_types.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"
#include "replication/wal_timeline.h"

namespace bustub::replica {

namespace {

namespace fs = std::filesystem;

/** 真崩子进程的工作目录 / 端口（由 CrashHarness 注入；空 = 不是 harness 启动的）。 */
constexpr const char *kChildRootEnv = "BUSTUB_RECOVERY_E2E_CHILD_ROOT";
constexpr const char *kChildPortEnv = "BUSTUB_RECOVERY_E2E_CHILD_PORT";
constexpr const char *kChildTestFilter = "RecoveryE2ETest.ChildAckedWritesThenExit";
/** 子进程真崩方式：`_Exit(9)`（与 crash_harness 的 kExit / kCrashExitCode 一致）。 */
constexpr int kCrashExitCode = 9;

auto GetEnv(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

/** 临时根目录（先清空，保证用例跨次运行可重复）。 */
auto TempRoot(const std::string &name) -> std::string {
  const auto dir = fs::temp_directory_path() / "bustub_recovery_e2e" / name;
  std::error_code error;
  fs::remove_all(dir, error);
  fs::create_directories(dir, error);
  return dir.string();
}

/** 端口探测（与既有集群/App 测试同一手法）：临时 ReplicaServer 试 bind 后立刻释放。 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    replication::ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/** 有界轮询等待（20ms/次）；返回最后一次判断结果。 */
auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return predicate();
}

/** 绝对路径 → file:// URI（Windows 盘符 → file:///C:/...；POSIX → file:///tmp/...）。 */
auto PathToFileUri(const std::string &path) -> std::string {
  const auto generic = fs::path(path).generic_string();
  if (generic.size() >= 2 && generic[1] == ':') {
    return "file:///" + generic;
  }
  return "file://" + generic;
}

/** POSIX shell 用的粗粒度引号（命令里只有路径/数字/flag，不含单引号）。 */
auto QuoteArg(const std::string &arg) -> std::string { return "\"" + arg + "\""; }

/**
 * 运行一个子进程（PITR CLI），stdout/stderr 重定向到 `log_path`；返回退出码。
 * POSIX 上把 wait status 解码成进程退出码；Windows 上 std::system 直接返回退出码。
 */
auto RunCommand(const std::vector<std::string> &args, const std::string &log_path) -> int {
  std::string command;
  for (const auto &arg : args) {
    if (!command.empty()) {
      command += ' ';
    }
    command += QuoteArg(arg);
  }
  command += " > " + QuoteArg(log_path) + " 2>&1";
  const int rc = std::system(command.c_str());
#if defined(_WIN32)
  return rc;
#else
  if (rc == -1) {
    return -1;
  }
  if (WIFEXITED(rc)) {
    return WEXITSTATUS(rc);
  }
  return WIFSIGNALED(rc) ? 128 + WTERMSIG(rc) : -1;
#endif
}

/** 读文本文件（诊断用；失败返回空串）。 */
auto ReadTextFile(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return "";
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

/** 定位 bustub-pitr CLI：优先 BUSTUB_PITR_BIN，否则 <测试二进制目录>/../bin/bustub-pitr[.exe]。 */
auto FindPitrBinary() -> std::string {
  const auto from_env = GetEnv("BUSTUB_PITR_BIN");
  if (!from_env.empty()) {
    return fs::exists(from_env) ? from_env : std::string();
  }
  const auto self = test::CrashHarness::SelfExecutablePath();
  if (self.empty()) {
    return "";
  }
  auto candidate = fs::path(self).parent_path().parent_path() / "bin" / "bustub-pitr";
  if (fs::exists(candidate)) {
    return candidate.string();
  }
#if defined(_WIN32)
  candidate += ".exe";
  if (fs::exists(candidate)) {
    return candidate.string();
  }
#endif
  return "";
}

/**
 * 一个"节点世代"：真实分段 WalLog / v2 SnapshotStore / HardState / KvStateMachine +
 * ReplicaBuilder 生产装配（WithRecovery=true → Build 内执行 RecoverFromWal/LoadHardState）。
 *
 * 生命周期顺序（成员声明 = 析构逆序）：App（最后声明，最先析构 → 停 server/WAL writer）
 * 先于 borrowed 的 WAL/快照/hard state/状态机析构（C15-6 / R-TH-07 借用约定）。
 * `Build()` 只做恢复 + 装配；`Start()` 才 bind 端口/启动 Raft。
 */
class KvNode {
 public:
  KvNode(std::string root, int port, std::size_t segment_entries = 0, std::string archive_dir = {})
      : root_(std::move(root)),
        wal_dir_((fs::path(root_) / "raft").string()),
        snapshot_dir_((fs::path(root_) / "snap").string()),
        hard_state_path_((fs::path(root_) / "hard_state.bin").string()),
        wal_(wal_dir_),
        snapshots_(snapshot_dir_),
        hard_state_(hard_state_path_) {
    wal_.SetSegmentLimits(0, segment_entries);
    if (!archive_dir.empty()) {
      wal_.SetArchiveDir(std::move(archive_dir));
    }
    std::string error;
    if (!wal_.Open(&error)) {
      open_error_ = error;
      return;
    }
    snapshots_.CleanupBroken();
    config_.node_id = 0;
    config_.port = port;
    config_.peers = std::vector<int>{port};
    config_.election_timeout_ms = 150;
    config_.heartbeat_ms = 30;
    config_.data_dir = wal_dir_;
    config_.snapshot_dir = snapshot_dir_;
    config_.hard_state_path = hard_state_path_;
    config_.state_machine = "kv";
    config_.snapshot_interval_ms = 0;
  }

  KvNode(const KvNode &) = delete;
  auto operator=(const KvNode &) = delete;

  /** Build：装配 + 恢复（失败填 error；`LastFailure` 由调用方从 error 文本判断）。 */
  auto Build(std::string *error) -> bool {
    if (!open_error_.empty()) {
      if (error != nullptr) {
        *error = "wal open failed: " + open_error_;
      }
      return false;
    }
    if (app_ != nullptr) {
      if (error != nullptr) {
        *error = "KvNode::Build 只能调用一次";
      }
      return false;
    }
    ReplicaBuilder builder;
    builder.WithConfig(config_)
        .WithStateMachine(&machine_)
        .WithStorageEngine(&wal_)
        .WithTransport(&transport_)
        .WithSnapshotStore(&snapshots_)
        .WithHardState(&hard_state_)
        .WithRecovery(true);
    app_ = builder.Build(error);
    return app_ != nullptr;
  }

  /** Build（若尚未）→ App::Start（bind 端口 + StartRaft）。 */
  auto Start(std::string *error) -> bool {
    if (app_ == nullptr && !Build(error)) {
      return false;
    }
    return app_->Start(error);
  }

  auto Stop() -> void {
    if (app_ != nullptr) {
      app_->Stop();
    }
  }

  auto App() -> ReplicaApp & { return *app_; }
  auto Server() -> replication::ReplicaServer & { return app_->Server(); }
  auto Machine() -> replication::KvStateMachine & { return machine_; }
  auto Wal() -> replication::WalLog & { return wal_; }
  auto WalDir() const -> const std::string & { return wal_dir_; }
  auto SnapshotDir() const -> const std::string & { return snapshot_dir_; }
  auto HardStatePath() const -> const std::string & { return hard_state_path_; }
  auto Root() const -> const std::string & { return root_; }

  auto WaitLeader(int timeout_ms) -> bool {
    return WaitUntil(
        [this] {
          return app_ != nullptr && app_->Running() &&
                 Server().GetRole() == replication::Role::LEADER && Server().LeaderId() == 0;
        },
        timeout_ms);
  }

  auto Describe() const -> std::string {
    std::ostringstream out;
    out << "root=" << root_ << " state=" << (app_ == nullptr ? "null" : app_->StateName());
    if (app_ != nullptr && app_->HasServer()) {
      auto &server = const_cast<KvNode *>(this)->Server();
      out << " role=" << replication::RoleName(server.GetRole()) << " term=" << server.Term()
          << " commit=" << server.CommitIndex() << " applied=" << server.LastApplied()
          << " log=" << server.LogSize() << " snapshot=" << server.SnapshotIndex();
    }
    return out.str();
  }

  /**
   * 从 `first` 开始连续提出 `count` 条 KV 写（payload = `<prefix><i>=v<i>`，i 从 start 起）。
   * 每条都等 `Propose` 成功（= 已 fsync + commit + apply，符合 R1 契约），失败重试到超时。
   */
  auto ProposeRange(const std::string &prefix, int start, int count, int timeout_ms, std::string *error) -> bool {
    for (int i = start; i < start + count; i++) {
      const std::string payload = prefix + (i < 10 ? "0" : "") + std::to_string(i) + "=v" + std::to_string(i);
      bool acked = false;
      WaitUntil(
          [&] {
            // 每次尝试都换一个 lsn：失败重试不会复用序号（KvStateMachine 不依赖 lsn，但保持单调更接近生产）。
            auto reply = Server().Propose(payload, next_lsn_++);
            if (reply.success) {
              acked = true;
              return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return false;
          },
          timeout_ms);
      if (!acked) {
        if (error != nullptr) {
          *error = "propose '" + payload + "' not acked within " + std::to_string(timeout_ms) + "ms; " + Describe();
        }
        return false;
      }
    }
    return true;
  }

 private:
  std::string root_;
  std::string wal_dir_;
  std::string snapshot_dir_;
  std::string hard_state_path_;
  std::string open_error_;
  replication::ReplicaConfig config_;
  replication::WalLog wal_;
  replication::SnapshotStore snapshots_;
  replication::HardState hard_state_;
  replication::KvStateMachine machine_;
  replication::InMemoryRaftTransport transport_;
  std::unique_ptr<ReplicaApp> app_;  ///< 最后声明 → 最先析构（先停 App，再销毁借用依赖）
  lsn_t next_lsn_{1};
};

/** `Query`（线性一致读的简化 ReadIndex）带有限重试：新 leader no-op 提交前会失败。 */
auto QueryWithRetry(replication::ReplicaServer &server, const std::string &key, int timeout_ms,
                    replication::QueryReply *reply_out) -> bool {
  replication::QueryReply reply;
  const auto ok = WaitUntil(
      [&] {
        replication::QueryRequest request;
        request.term = server.Term();
        request.key = key;
        reply = server.Query(request);
        return reply.success;
      },
      timeout_ms);
  if (reply_out != nullptr) {
    *reply_out = reply;
  }
  return ok;
}

/** 等 LastApplied 追上指定下标（恢复后由 leader 重新提交 WAL 后缀时使用）。 */
auto WaitApplied(replication::ReplicaServer &server, int index, int timeout_ms) -> bool {
  return WaitUntil([&server, index] { return server.LastApplied() >= index; }, timeout_ms);
}

/** 枚举快照目录下所有完整代（`snap-<N>/{MANIFEST,state.bin}`），升序返回 index。 */
auto ListCompleteSnapshotGenerations(const std::string &snapshot_dir) -> std::vector<int> {
  std::vector<int> indices;
  std::error_code error;
  if (!fs::is_directory(snapshot_dir, error)) {
    return indices;
  }
  for (const auto &entry : fs::directory_iterator(snapshot_dir, error)) {
    if (!entry.is_directory()) {
      continue;
    }
    const auto name = entry.path().filename().string();
    if (name.rfind("snap-", 0) != 0) {
      continue;
    }
    if (!fs::exists(entry.path() / "MANIFEST") || !fs::exists(entry.path() / "state.bin")) {
      continue;
    }
    indices.push_back(std::atoi(name.c_str() + 5));
  }
  std::sort(indices.begin(), indices.end());
  return indices;
}

/** 把 `src_dir` 里的 `wal-*.log` 复制到新建的 `dest_dir`（构造"只有快照之后段"的归档输入）。 */
auto CopyWalSegments(const std::string &src_dir, const std::string &dest_dir, std::string *error) -> bool {
  std::error_code fs_error;
  fs::remove_all(dest_dir, fs_error);
  fs::create_directories(dest_dir, fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create wal archive dir '" + dest_dir + "': " + fs_error.message();
    }
    return false;
  }
  std::size_t copied = 0;
  for (const auto &entry : fs::directory_iterator(src_dir, fs_error)) {
    const auto name = entry.path().filename().string();
    if (!entry.is_regular_file() || name.rfind("wal-", 0) != 0 || entry.path().extension() != ".log") {
      continue;
    }
    fs::copy_file(entry.path(), fs::path(dest_dir) / name, fs::copy_options::overwrite_existing, fs_error);
    if (fs_error) {
      if (error != nullptr) {
        *error = "cannot copy " + entry.path().string() + ": " + fs_error.message();
      }
      return false;
    }
    copied++;
  }
  if (copied == 0) {
    if (error != nullptr) {
      *error = "no wal-*.log segment found in '" + src_dir + "'";
    }
    return false;
  }
  return true;
}

/** 防挂起看门狗（与 replica_sql_e2e_test 同款：超时 abort 而不是让 CI 卡死）。 */
class HangWatchdog {
 public:
  HangWatchdog(std::chrono::milliseconds timeout, std::string what) : what_(std::move(what)) {
    thread_ = std::thread([this, timeout]() {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (!done_.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() >= deadline) {
          std::fprintf(stderr, "\n[recovery_e2e_test] watchdog timeout: %s\n", what_.c_str());
          std::fflush(stderr);
          std::abort();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    });
  }
  ~HangWatchdog() { Disarm(); }
  HangWatchdog(const HangWatchdog &) = delete;
  auto operator=(const HangWatchdog &) = delete;

  void Disarm() {
    done_.store(true, std::memory_order_relaxed);
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::string what_;
  std::atomic<bool> done_{false};
  std::thread thread_;
};

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 1. WAL 恢复：已 ACK 的写入在"停机 → 同目录重启"后全部保留，并可通过 Query 读回
// ────────────────────────────────────────────────────────────────────────────

TEST(RecoveryE2ETest, WalRecoveryAfterRestartKeepsAckedPrefixAndServesQueries) {
  HangWatchdog watchdog(std::chrono::seconds(60), "WAL 恢复 e2e（启动/写/重启/查询）");
  const auto root = TempRoot("wal_recovery");
  const int port = PickFreePort(34500);
  ASSERT_GT(port, 0);

  int term_before = 0;
  int applied_before = 0;
  {
    KvNode node(root, port);
    std::string error;
    ASSERT_TRUE(node.Start(&error)) << error << "\n" << node.Describe();
    ASSERT_TRUE(node.WaitLeader(15000)) << node.Describe();
    ASSERT_TRUE(node.ProposeRange("wal", 0, 5, 15000, &error)) << error;
    term_before = node.Server().Term();
    applied_before = node.Server().LastApplied();
    ASSERT_GE(applied_before, 5);
    ASSERT_GE(term_before, 1);
    EXPECT_EQ(node.Machine().Size(), 5U);
    node.Stop();
  }

  // 同目录重启：Build 内 RecoverFromWal 只信任磁盘（WAL + HST1）重建日志与快照状态；
  // Raft 的 commitIndex/last_applied 本来就不持久化（崩溃后从快照 base 重新推进），
  // 因此 Build 之后 LastApplied == 快照 base、WAL 后缀在 log 里等 leader 重新提交。
  KvNode recovered(root, port);
  std::string error;
  ASSERT_TRUE(recovered.Build(&error)) << "WAL 恢复失败: " << error << "\n" << recovered.Describe();
  EXPECT_EQ(recovered.Server().Term(), term_before) << "重启后的 term 不允许回退（HST1 term 应被恢复）";
  EXPECT_EQ(recovered.Server().LastApplied(), 0) << "没有快照时恢复的 applied base = 0（commit 不持久化）\n"
                                                 << recovered.Describe();
  EXPECT_GE(recovered.Server().LogSize(), applied_before) << "WAL 里的 ACK 前缀必须全部装回内存日志\n"
                                                          << recovered.Describe();

  // Start + 重新选主：leader 重新提交 WAL 后缀后，ACK 过的写入才重新 apply 并可查。
  ASSERT_TRUE(recovered.Start(&error)) << error << "\n" << recovered.Describe();
  ASSERT_TRUE(recovered.WaitLeader(15000)) << recovered.Describe();
  ASSERT_TRUE(WaitApplied(recovered.Server(), applied_before, 15000)) << recovered.Describe();
  EXPECT_EQ(recovered.Machine().Size(), 5U) << "WAL 重放后状态机必须回到 ACK 前缀（read-your-writes）";
  EXPECT_EQ(recovered.Machine().Get("wal00"), "v0");
  EXPECT_EQ(recovered.Machine().Get("wal04"), "v4");
  replication::QueryReply reply;
  ASSERT_TRUE(QueryWithRetry(recovered.Server(), "wal03", 10000, &reply)) << recovered.Describe();
  EXPECT_TRUE(reply.found);
  EXPECT_EQ(reply.value, "v3");
  EXPECT_GT(recovered.Server().Term(), term_before) << "重新选举后 term 必须单调递增（不回退）";
  recovered.Stop();
  watchdog.Disarm();
}

// ────────────────────────────────────────────────────────────────────────────
// 2. 快照恢复：快照 base 被恢复 + 快照之后的 WAL 尾巴被重放
// ────────────────────────────────────────────────────────────────────────────

TEST(RecoveryE2ETest, SnapshotRecoveryRestoresBaseAndReplaysWalTail) {
  HangWatchdog watchdog(std::chrono::seconds(60), "快照恢复 e2e（快照/回收/WAL 尾巴/重启）");
  const auto root = TempRoot("snapshot_recovery");
  const int port = PickFreePort(34560);
  ASSERT_GT(port, 0);

  int snapshot_index = 0;
  int total_applied = 0;
  int term_before = 0;
  {
    KvNode node(root, port);
    std::string error;
    ASSERT_TRUE(node.Start(&error)) << error << "\n" << node.Describe();
    ASSERT_TRUE(node.WaitLeader(15000)) << node.Describe();
    ASSERT_TRUE(node.ProposeRange("snap", 0, 4, 15000, &error)) << error;

    snapshot_index = node.Server().TakeSnapshot();
    ASSERT_GT(snapshot_index, 0) << "TakeSnapshot 必须产出 v2 世代（" << node.Describe() << "）";
    EXPECT_EQ(snapshot_index, node.Server().LastApplied());

    // 快照之后再写 3 条：重启必须"快照 base + WAL 尾巴"一起恢复。
    ASSERT_TRUE(node.ProposeRange("snap", 4, 3, 15000, &error)) << error;
    total_applied = node.Server().LastApplied();
    ASSERT_GT(total_applied, snapshot_index);
    term_before = node.Server().Term();

    const auto generations = ListCompleteSnapshotGenerations(node.SnapshotDir());
    ASSERT_FALSE(generations.empty()) << "快照目录里必须有完整世代: " << node.SnapshotDir();
    EXPECT_EQ(generations.back(), snapshot_index);
    node.Stop();
  }

  KvNode recovered(root, port);
  std::string error;
  ASSERT_TRUE(recovered.Build(&error)) << "快照恢复失败: " << error << "\n" << recovered.Describe();
  EXPECT_EQ(recovered.Server().SnapshotIndex(), snapshot_index) << "重启后必须识别最新完整快照代";
  EXPECT_EQ(recovered.Server().LastApplied(), snapshot_index) << "恢复后 applied base = 快照 index（commit 不持久化）\n"
                                                             << recovered.Describe();
  EXPECT_GE(recovered.Server().LogSize(), total_applied) << "快照之后的 WAL 尾巴必须装回内存日志\n"
                                                         << recovered.Describe();
  EXPECT_EQ(recovered.Server().Term(), term_before);
  // 快照里的状态：4 条写（leader no-op 空 payload 被 KvStateMachine 忽略）。
  EXPECT_EQ(recovered.Machine().Size(), 4U) << "恢复后状态机先回到快照 base（4 条写）\n" << recovered.Describe();
  EXPECT_EQ(recovered.Machine().Get("snap03"), "v3") << "快照 base 内的 key";

  // Start + 选主：leader 重新提交 (snapshot, last] 的 WAL 尾巴后，7 条写全部可见。
  ASSERT_TRUE(recovered.Start(&error)) << error << "\n" << recovered.Describe();
  ASSERT_TRUE(recovered.WaitLeader(15000)) << recovered.Describe();
  ASSERT_TRUE(WaitApplied(recovered.Server(), total_applied, 15000)) << recovered.Describe();
  EXPECT_EQ(recovered.Machine().Size(), 7U) << "快照恢复 + WAL 尾巴重放后状态必须是 7 条写";
  EXPECT_EQ(recovered.Machine().Get("snap00"), "v0");
  EXPECT_EQ(recovered.Machine().Get("snap06"), "v6") << "快照之后的 WAL 尾巴 key";
  replication::QueryReply reply;
  ASSERT_TRUE(QueryWithRetry(recovered.Server(), "snap06", 10000, &reply)) << recovered.Describe();
  EXPECT_TRUE(reply.found);
  EXPECT_EQ(reply.value, "v6");
  recovered.Stop();
  watchdog.Disarm();
}

// ────────────────────────────────────────────────────────────────────────────
// 3. term 不回退：正常重启保持 term；重新选举单调递增；人工回退 HST1 必须 FENCE
// ────────────────────────────────────────────────────────────────────────────

TEST(RecoveryE2ETest, RestartPreservesTermAndRejectsRollback) {
  HangWatchdog watchdog(std::chrono::seconds(60), "term 不回退 e2e（重启/再选举/HST1 回退拒绝）");
  const auto root = TempRoot("term_no_regress");
  const int port = PickFreePort(34620);
  ASSERT_GT(port, 0);

  const auto hard_state_path = (fs::path(root) / "hard_state.bin").string();
  int first_term = 0;
  {
    KvNode node(root, port);
    std::string error;
    ASSERT_TRUE(node.Start(&error)) << error << "\n" << node.Describe();
    ASSERT_TRUE(node.WaitLeader(15000)) << node.Describe();
    ASSERT_TRUE(node.ProposeRange("term", 0, 2, 15000, &error)) << error;
    first_term = node.Server().Term();
    ASSERT_GE(first_term, 1);
    node.Stop();
  }

  int second_term = 0;
  {
    KvNode recovered(root, port);
    std::string error;
    ASSERT_TRUE(recovered.Build(&error)) << error << "\n" << recovered.Describe();
    EXPECT_EQ(recovered.Server().Term(), first_term) << "重启后 term 必须等于 HST1 里的持久值（不回退）";
    ASSERT_TRUE(recovered.Start(&error)) << error << "\n" << recovered.Describe();
    ASSERT_TRUE(recovered.WaitLeader(15000)) << recovered.Describe();
    second_term = recovered.Server().Term();
    EXPECT_GT(second_term, first_term) << "重新选举必须抬 term（单调递增，不回退）";
    recovered.Stop();
  }

  // 人工把 HST1 写成比 WAL 记录更低的 term：恢复必须 term_fence 拒绝启动，而不是带病服务。
  {
    replication::HardState rollback(hard_state_path);
    std::string error;
    ASSERT_TRUE(rollback.Save(second_term - 1, -1, &error)) << error;
  }
  KvNode fenced(root, port);
  std::string error;
  EXPECT_FALSE(fenced.Build(&error)) << "HST1 term 回退必须被恢复拒绝（term_fence）";
  EXPECT_NE(error.find("term_fence"), std::string::npos) << "期望 term_fence，实际: " << error;
  watchdog.Disarm();
}

// ────────────────────────────────────────────────────────────────────────────
// 4. 真崩（POSIX）：子进程 ACK 后 _Exit(9) → 父进程同目录重启并恢复 ACK 前缀
// ────────────────────────────────────────────────────────────────────────────

TEST(RecoveryE2ETest, ChildAckedWritesThenExit) {
  const auto root = GetEnv(kChildRootEnv);
  const auto port_text = GetEnv(kChildPortEnv);
  if (root.empty() || port_text.empty()) {
    GTEST_SKIP() << "harness-only 子进程工作负载（由 CrashHarness 通过环境变量启动）";
  }
  const int port = std::atoi(port_text.c_str());
  ASSERT_GT(port, 0);
  KvNode node(root, port);
  std::string error;
  ASSERT_TRUE(node.Start(&error)) << error << "\n" << node.Describe();
  ASSERT_TRUE(node.WaitLeader(15000)) << node.Describe();
  ASSERT_TRUE(node.ProposeRange("crash", 0, 5, 15000, &error)) << error;
  ASSERT_EQ(node.Machine().Size(), 5U);
  // 到这里 5 条写入都已 ACK（Propose 成功 = WAL fsync + commit + apply）。
  // 真崩：跳过所有析构/close/flush，等价 kill -9 / 掉电（只留已 fsync 的磁盘状态）。
  std::fflush(nullptr);
  std::_Exit(kCrashExitCode);
}

TEST(RecoveryE2ETest, RealCrashThenRestartRecoversAckedWrites) {
  if (!test::CrashHarness::SupportedByPlatform()) {
    GTEST_SKIP() << "Windows：真崩用例需要 POSIX fork/exec harness（与 crash_points_test 同一平台差异）；"
                    "WAL/快照/term 用例仍覆盖重启恢复";
  }
  HangWatchdog watchdog(std::chrono::seconds(90), "真崩 → 重启恢复 e2e");
  const auto root = TempRoot("real_crash");
  const int port = PickFreePort(34680);
  ASSERT_GT(port, 0);

  test::CrashHarness harness;
  test::CrashChildSpec spec;
  spec.action = test::CrashAction::kExit;
  spec.args = std::vector<std::string>{"--gtest_filter=" + std::string(kChildTestFilter)};
  spec.env = std::vector<std::pair<std::string, std::string>>{{kChildRootEnv, root},
                                                              {kChildPortEnv, std::to_string(port)}};
  spec.work_dir = root;
  spec.timeout = std::chrono::seconds(60);
  test::CrashChildResult result;
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();

  // 父进程在同一目录"重启"（真实恢复路径）并断言 ACK 前缀全部在。
  KvNode recovered(root, port);
  std::string error;
  ASSERT_TRUE(recovered.Build(&error)) << "真崩后恢复失败: " << error << "\n" << recovered.Describe();
  EXPECT_GE(recovered.Server().LogSize(), 5) << "真崩后 WAL 里的 ACK 前缀必须可恢复\n" << recovered.Describe();
  EXPECT_GE(recovered.Server().Term(), 1);
  EXPECT_EQ(recovered.Server().LastApplied(), 0) << "commit 不持久化，恢复后 applied base=0\n"
                                                << recovered.Describe();

  // 重新选主后，leader 重新提交崩溃前的 WAL 前缀 → 5 条 ACK 写入重新 apply 并可查。
  ASSERT_TRUE(recovered.Start(&error)) << error << "\n" << recovered.Describe();
  ASSERT_TRUE(recovered.WaitLeader(15000)) << recovered.Describe();
  ASSERT_TRUE(WaitApplied(recovered.Server(), 5, 15000)) << recovered.Describe();
  EXPECT_EQ(recovered.Machine().Size(), 5U) << "ACK 过的 5 条写入必须全部恢复";
  for (int i = 0; i < 5; i++) {
    const auto key = "crash0" + std::to_string(i);
    EXPECT_EQ(recovered.Machine().Get(key), "v" + std::to_string(i)) << key;
  }
  replication::QueryReply reply;
  ASSERT_TRUE(QueryWithRetry(recovered.Server(), "crash04", 10000, &reply)) << recovered.Describe();
  EXPECT_TRUE(reply.found);
  EXPECT_EQ(reply.value, "v4");
  recovered.Stop();
  watchdog.Disarm();
}

// ────────────────────────────────────────────────────────────────────────────
// 5. PITR（进程级）：快照 + WAL + timeline 归档 → bustub-pitr 恢复到 target
//    → 用恢复目录重启节点：只有 target 及之前的记录可见，term 不回退
// ────────────────────────────────────────────────────────────────────────────

TEST(RecoveryE2ETest, PitrRestoreToTargetIndexThenQueryAndTerm) {
  const auto pitr_bin = FindPitrBinary();
  if (pitr_bin.empty()) {
    GTEST_SKIP() << "找不到 bustub-pitr（设置 BUSTUB_PITR_BIN 或先构建 build-linux/bin/bustub-pitr）；"
                    "CI 在单测阶段前构建该 target";
  }
  HangWatchdog watchdog(std::chrono::seconds(120), "PITR 进程级 e2e（归档/CLI/恢复/查询）");
  const auto root = TempRoot("pitr");
  const auto wal_dir = (fs::path(root) / "raft").string();
  const auto snapshot_dir = (fs::path(root) / "snap").string();
  const auto timeline_path = (fs::path(wal_dir) / "wal_timeline.jsonl").string();
  const auto trunc_archive_dir = (fs::path(root) / "wal_archive").string();
  const auto final_archive_dir = (fs::path(root) / "wal_archive_final").string();
  const auto store_root = (fs::path(root) / "object_store").string();
  const auto pitr_out = (fs::path(root) / "pitr_out").string();
  fs::create_directories(store_root);
  const int port = PickFreePort(34740);
  const int restored_port = PickFreePort(34780);
  ASSERT_GT(port, 0);
  ASSERT_GT(restored_port, 0);

  int first_write_index = 0;
  int snapshot_index = 0;
  int target_index = 0;
  int total_index = 0;
  int target_term = 0;
  {
    // segment_entries=2：制造多个已封存段，快照回收后剩余段覆盖快照之后的记录。
    KvNode node(root, port, 2, trunc_archive_dir);
    std::string error;
    ASSERT_TRUE(node.Start(&error)) << error << "\n" << node.Describe();
    ASSERT_TRUE(node.WaitLeader(15000)) << node.Describe();
    first_write_index = node.Server().LastApplied() + 1;
    ASSERT_TRUE(node.ProposeRange("k", 0, 6, 15000, &error)) << error;
    snapshot_index = node.Server().TakeSnapshot();
    ASSERT_GT(snapshot_index, 0) << node.Describe();
    ASSERT_TRUE(node.ProposeRange("k", 6, 2, 15000, &error)) << error;
    total_index = node.Server().LastApplied();
    ASSERT_GT(total_index, snapshot_index + 1);
    ASSERT_EQ(first_write_index + 7, total_index);
    target_index = total_index - 1;  // 比最后一条少 1：恢复必须丢弃 target 之后的那条
    target_term = node.Server().Term();
    node.Stop();
  }
  ASSERT_GT(first_write_index, 0);

  // 归档集合：快照世代 + 快照之后的 WAL 段 + timeline（P0-2 的三件套）。
  std::string error;
  ASSERT_TRUE(CopyWalSegments(wal_dir, final_archive_dir, &error)) << error;
  ASSERT_TRUE(fs::exists(timeline_path)) << "WalWriter 必须写出 timeline sidecar: " << timeline_path;
  auto store = replication::MakeObjectStore(PathToFileUri(store_root), &error);
  ASSERT_NE(store, nullptr) << error;
  ReplicaArchiveOptions archive_options;
  archive_options.snapshot_dir = snapshot_dir;
  archive_options.wal_archive_dir = final_archive_dir;
  archive_options.wal_timeline_path = timeline_path;
  archive_options.archive_prefix = "p0";
  archive_options.verify_remote = true;
  ReplicaArchiveService archive_service(archive_options, store.get());
  ASSERT_TRUE(archive_service.ArchiveSnapshots(nullptr, &error)) << "快照归档失败: " << error;
  ASSERT_TRUE(archive_service.ArchiveWal(&error)) << "WAL 归档失败: " << error;
  const auto archived_timeline = fs::path(store_root) / "p0" / "wal" / "wal_timeline.jsonl";
  EXPECT_TRUE(fs::exists(archived_timeline)) << "P0-2：timeline 必须随 WAL 归档一起上传: " << archived_timeline;

  // 进程级 PITR：独立 bustub-pitr 进程 + 独立输出目录。
  const auto object_uri = PathToFileUri(store_root);
  const auto pitr_log = (fs::path(root) / "pitr.log").string();
  const auto rc =
      RunCommand({pitr_bin, "restore", "--object-store-uri", object_uri, "--archive-prefix", "p0", "--target-index",
                  std::to_string(target_index), "--out", pitr_out, "--state-machine", "kv"},
                 pitr_log);
  ASSERT_EQ(rc, 0) << "bustub-pitr 恢复失败 rc=" << rc << "\n" << ReadTextFile(pitr_log);
  ASSERT_TRUE(fs::exists(fs::path(pitr_out) / "PITR_INFO"));
  ASSERT_TRUE(fs::exists(fs::path(pitr_out) / "raft" / "CURRENT"));
  const auto pitr_info = ReadTextFile((fs::path(pitr_out) / "PITR_INFO").string());
  EXPECT_NE(pitr_info.find("target_index=" + std::to_string(target_index)), std::string::npos) << pitr_info;

  // 用 PITR 输出目录重启节点（layout: <out>/snap + <out>/raft + <out>/hard_state.bin）。
  KvNode restored(pitr_out, restored_port);
  ASSERT_TRUE(restored.Build(&error)) << "PITR 输出目录恢复失败: " << error << "\n" << restored.Describe();
  EXPECT_EQ(restored.Server().SnapshotIndex(), snapshot_index) << "PITR 必须选到 index <= target 的快照\n"
                                                              << restored.Describe();
  EXPECT_EQ(restored.Server().LastApplied(), snapshot_index) << "恢复后 applied base = 快照 index\n"
                                                            << restored.Describe();
  EXPECT_GE(restored.Server().LogSize(), target_index) << "PITR 截断后的 WAL 必须覆盖到 target\n"
                                                      << restored.Describe();
  EXPECT_GE(restored.Server().Term(), target_term) << "PITR hard_state term 不允许回退";
  const auto key_for_index = [](int index, int first) {
    const int ordinal = index - first;
    std::string key = "k";
    if (ordinal < 10) {
      key += "0";
    }
    return key + std::to_string(ordinal);
  };
  const auto target_key = key_for_index(target_index, first_write_index);
  const auto dropped_key = key_for_index(total_index, first_write_index);
  const auto target_ordinal = target_index - first_write_index;

  // 恢复目录启动 + 选主：leader 重新提交 (snapshot, target] → target 内可读、target 外不可读。
  ASSERT_TRUE(restored.Start(&error)) << error << "\n" << restored.Describe();
  ASSERT_TRUE(restored.WaitLeader(15000)) << restored.Describe();
  ASSERT_TRUE(WaitApplied(restored.Server(), target_index, 15000)) << restored.Describe();
  EXPECT_TRUE(restored.Machine().Has(target_key)) << "target 处的记录必须可见: " << target_key << "\n"
                                                   << restored.Describe();
  EXPECT_FALSE(restored.Machine().Has(dropped_key)) << "target 之后的记录必须被截断: " << dropped_key;
  replication::QueryReply reply;
  ASSERT_TRUE(QueryWithRetry(restored.Server(), target_key, 10000, &reply)) << restored.Describe();
  EXPECT_TRUE(reply.found) << target_key;
  EXPECT_EQ(reply.value, "v" + std::to_string(target_ordinal));
  replication::QueryReply dropped_reply;
  ASSERT_TRUE(QueryWithRetry(restored.Server(), dropped_key, 10000, &dropped_reply)) << restored.Describe();
  EXPECT_FALSE(dropped_reply.found) << "target 之后的 key 不应出现在 PITR 恢复结果里: " << dropped_key;
  EXPECT_GT(restored.Server().Term(), target_term) << "恢复后重新选举 term 单调递增";
  restored.Stop();
  watchdog.Disarm();
}

}  // namespace bustub::replica
