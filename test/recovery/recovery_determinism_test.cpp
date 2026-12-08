//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// recovery_determinism_test.cpp
//
// Identification: test/recovery/recovery_determinism_test.cpp
//
// 方向一 C4（docs/整合/33 W4、docs/整合/34 §8）：**恢复确定性**。
//
// 恢复是"磁盘为真相"的确定性过程：同一份磁盘状态，在任何一次重启里都必须装出同一份
// 内存状态（同样 base / log / commit / applied / 状态机字节），且失败时只能 FENCE
// （拒绝启动），不允许"带病服务"。本文件用真实 WalLog + SnapshotStore + HardState
// + WalWriter + RaftNode 直接装配（与生产 Builder 的同一套依赖），逐条锁定契约：
//
//   1. 正常恢复：最新完整快照 + WAL 尾部 → base/commit/applied/term 确定，尾部不提前 apply；
//   2. 快照损坏回退：最新代 CRC 错 → 回退上一代（仍能启动）；全部代损坏 → FENCE；
//   3. WAL 半记录截断：尾部半条 / 最后一条 CRC 错 → 截断到前一条并记录，恢复后继续写；
//   4. 缺段/空洞：中间段缺失 / 首段缺失 → FENCE（绝不静默错位）；
//   5. term 回退：WAL 尾部 term 递减 / HST1 term 比日志旧 → FENCE；
//   6. 重复恢复幂等：同一节点连续多次 RecoverFromWal 结果逐字节一致；
//   7. restart 状态 checksum：同一目录连续两次重启，状态机序列化字节与日志标号 checksum 相同。
//
// 跨平台：全部为软故障（构造损坏文件/截断/改 term），不依赖 fork，Windows 也可跑。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "gtest/gtest.h"
#include "replication/crc32.h"
#include "replication/hard_state.h"
#include "replication/raft_messages.h"
#include "replication/raft_node.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_entry.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

namespace bustub::replica::test {

namespace {

using replication::Crc32;
using replication::HardState;
using replication::KvStateMachine;
using replication::RaftDeps;
using replication::RaftNode;
using replication::RecoveryDiagnostics;
using replication::SnapshotStore;
using replication::StateMachineHost;
using replication::WalEntry;
using replication::WalLog;
using replication::WalWriter;

auto ProcessId() -> unsigned long {
#if defined(_WIN32)
  return static_cast<unsigned long>(_getpid());
#else
  return static_cast<unsigned long>(getpid());
#endif
}

/** 每个用例独立目录（按进程隔离，避免并行/重复运行时互相污染）。 */
auto TempDir(const std::string &name) -> std::string {
  static const auto root =
      std::filesystem::temp_directory_path() / ("bustub_recovery_determinism_p" + std::to_string(ProcessId()));
  const auto dir = root / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  return dir.string();
}

auto MakeEntry(int term, int index, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = index;
  entry.payload = payload;
  return entry;
}

auto KvEntry(int term, int index, const std::string &key, const std::string &value) -> WalEntry {
  return MakeEntry(term, index, key + "=" + value);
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

auto SegmentFiles(const std::string &wal_dir) -> std::vector<std::string> {
  std::vector<std::string> files;
  for (const auto &entry : std::filesystem::directory_iterator(wal_dir)) {
    const auto name = entry.path().filename().string();
    if (name.rfind("wal-", 0) == 0 && entry.path().extension() == ".log") {
      files.push_back(entry.path().string());
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

auto FileSizeOf(const std::string &path) -> std::uint64_t {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  return error ? 0 : static_cast<std::uint64_t>(size);
}

/**
 * 恢复线 rig：真实 WalLog + SnapshotStore + HardState + WalWriter + RaftNode，按生产
 * Builder 的同一套依赖接线（不跑 raft 线程、不开端口），恢复时机由 `Build()` 控制。
 *
 * 一次 Build = 一个"进程生命周期"；重启验证用同一目录 new 一个 rig。
 */
class RecoveryRig {
 public:
  RecoveryRig() = default;
  RecoveryRig(const RecoveryRig &) = delete;
  auto operator=(const RecoveryRig &) -> RecoveryRig & = delete;
  ~RecoveryRig() { Shutdown(); }

  auto Build(const std::string &base, bool reset, std::size_t segment_entries = 1000) -> bool {
    base_ = base;
    wal_dir_ = (std::filesystem::path(base) / "wal").string();
    snap_dir_ = (std::filesystem::path(base) / "snap").string();
    hard_state_path_ = (std::filesystem::path(base) / "hard_state").string();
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
    hard_state_ = std::make_unique<HardState>(hard_state_path_);
    writer_ = std::make_unique<WalWriter>(wal_.get());
    node_ = std::make_unique<RaftNode>();

    RaftDeps deps;
    deps.wal_storage = wal_.get();
    deps.wal_writer = writer_.get();
    deps.state_machine_host = host_.get();
    deps.snapshot_store = store_.get();
    deps.hard_state = hard_state_.get();
    node_->Deps() = deps;
    node_->SetNodeId(0);
    node_->SetElectionTimeoutMs(200);
    node_->SetHeartbeatMs(50);
    node_->SetClusterPorts(std::vector<int>{1});

    if (!node_->RecoverFromWal(&error)) {
      diag_ = node_->RecoveryDiag();
      error_ = "recover: " + error;
      return false;
    }
    diag_ = node_->RecoveryDiag();
    built_ = true;
    return true;
  }

  /** 模拟进程退出：先停组提交线程（否则 Windows 上文件句柄会挡住下一次 Open）。 */
  void Shutdown() {
    if (writer_ != nullptr) {
      writer_->Stop();
      writer_.reset();
    }
  }

  auto Node() -> RaftNode & { return *node_; }
  auto Wal() -> WalLog & { return *wal_; }
  auto Store() -> SnapshotStore & { return *store_; }
  auto HardStateFile() -> HardState & { return *hard_state_; }
  auto Kv() -> KvStateMachine & { return kv_; }

  auto Diag() const -> const RecoveryDiagnostics & { return diag_; }
  auto Error() const -> const std::string & { return error_; }
  auto WalDir() const -> const std::string & { return wal_dir_; }
  auto SnapDir() const -> const std::string & { return snap_dir_; }
  auto HardStatePath() const -> const std::string & { return hard_state_path_; }

  /** 把当前状态机序列化后落成一代快照（模拟 TakeSnapshot 的 store 侧结果）。 */
  auto SaveSnapshot(int index, int term) -> bool {
    std::vector<char> state;
    if (!kv_.Serialize(&state)) {
      return false;
    }
    std::string error;
    return store_->Save(index, term, state, &error);
  }

 private:
  std::string base_;
  std::string wal_dir_;
  std::string snap_dir_;
  std::string hard_state_path_;
  std::string error_;
  RecoveryDiagnostics diag_{};
  bool built_{false};
  // 声明顺序 = 析构逆序契约：kv_ 最先声明、最后析构（host/node/writer 都借用它）。
  KvStateMachine kv_;
  std::unique_ptr<WalLog> wal_;
  std::unique_ptr<SnapshotStore> store_;
  std::unique_ptr<StateMachineHost> host_;
  std::unique_ptr<HardState> hard_state_;
  std::unique_ptr<WalWriter> writer_;
  std::unique_ptr<RaftNode> node_;
};

/**
 * 恢复结果的指纹：状态机序列化字节 + 日志标号摘要（base/last/commit/applied/term/内存条数）。
 *
 * 用途：重复恢复 / 两次重启必须得到同一个指纹——"确定性"不是"看起来差不多"。
 */
struct RecoveryFingerprint {
  std::uint32_t state_crc{0};
  std::uint32_t summary_crc{0};
  std::string summary;

  auto operator==(const RecoveryFingerprint &other) const -> bool {
    return state_crc == other.state_crc && summary_crc == other.summary_crc;
  }
};

auto Fingerprint(RecoveryRig &rig) -> RecoveryFingerprint {
  RecoveryFingerprint print;
  std::vector<char> state;
  (void)rig.Kv().Serialize(&state);
  print.state_crc = Crc32(state.data(), state.size());
  auto &node = rig.Node();
  print.summary = "base=" + std::to_string(node.SnapshotBaseIndex()) + ";log=" + std::to_string(node.LogSize()) +
                  ";mem=" + std::to_string(node.InMemoryLogSize()) + ";commit=" + std::to_string(node.CommitIndex()) +
                  ";applied=" + std::to_string(node.LastApplied()) + ";term=" + std::to_string(node.Term());
  print.summary_crc = Crc32(print.summary.data(), print.summary.size());
  return print;
}

/** 把一条日志（1..count，term 固定）通过 AppendEntries 提交并 apply。 */
void AppendAndCommit(RecoveryRig &rig, int term, int from_index, int count) {
  std::vector<WalEntry> entries;
  for (int i = 0; i < count; i++) {
    const int index = from_index + i;
    entries.push_back(KvEntry(term, index, "k" + std::to_string(index), "v" + std::to_string(index)));
  }
  const auto request = MakeAppendEntries(term, from_index - 1, from_index == 1 ? 0 : term, from_index + count - 1,
                                        std::move(entries));
  const auto reply = rig.Node().AppendEntries(request);
  ASSERT_TRUE(reply.success);
  ASSERT_EQ(rig.Node().LastApplied(), from_index + count - 1);
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// 1) 正常恢复：快照 base + WAL 尾部，commit/applied 回到 base；HST1 term 装回
// ─────────────────────────────────────────────────────────────────────────────
TEST(RecoveryDeterminismTest, NormalRecoveryReplaysSnapshotAndWalTail) {
  const auto dir = TempDir("normal");
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    AppendAndCommit(rig, /*term=*/1, /*from_index=*/1, /*count=*/4);

    // 快照 4：状态机 = 1..4 的 KV。
    ASSERT_TRUE(rig.SaveSnapshot(4, 1));

    // 5、6 只落盘、未提交（leader_commit=4）：尾部必须留在日志里，但不能提前 apply。
    const auto reply = rig.Node().AppendEntries(MakeAppendEntries(
        1, 4, 1, 4, {KvEntry(1, 5, "k5", "v5"), KvEntry(1, 6, "k6", "v6")}));
    ASSERT_TRUE(reply.success);
    EXPECT_EQ(rig.Node().LogSize(), 6);
    EXPECT_EQ(rig.Node().LastApplied(), 4);
    EXPECT_FALSE(rig.Kv().Has("k5"));
    EXPECT_EQ(rig.HardStateFile().Term(), 1);
    rig.Shutdown();
  }

  RecoveryRig restarted;
  ASSERT_TRUE(restarted.Build(dir, /*reset=*/false)) << restarted.Error();
  const auto &diag = restarted.Diag();
  EXPECT_TRUE(diag.attempted);
  EXPECT_TRUE(diag.succeeded);
  EXPECT_TRUE(diag.failure_reason.empty());
  EXPECT_TRUE(diag.snapshot_used) << "恢复必须优先用最新完整快照";
  EXPECT_EQ(diag.snapshot_index, 4);
  EXPECT_EQ(diag.snapshot_term, 1);
  EXPECT_EQ(diag.snapshot_generations_rejected, 0U);
  EXPECT_FALSE(diag.snapshot_fallback_used);
  EXPECT_EQ(diag.wal_base_index, 4);
  EXPECT_EQ(diag.wal_records_recovered, 2U) << "从 snapshot+1=5 开始扫出 5、6 两条尾部";
  EXPECT_EQ(diag.wal_truncated_bytes, 0U);
  EXPECT_TRUE(diag.wal_contiguous);
  EXPECT_TRUE(diag.terms_monotonic);
  EXPECT_EQ(diag.last_log_term, 1);
  EXPECT_EQ(diag.commit_index, 4);
  EXPECT_EQ(diag.last_applied, 4);
  EXPECT_TRUE(diag.hard_state_loaded) << "RecoverFromWal 的最后一步必须加载 HST1";
  EXPECT_EQ(diag.hard_state_term, 1);

  auto &node = restarted.Node();
  EXPECT_EQ(node.Term(), 1);
  EXPECT_EQ(node.LogSize(), 6);
  EXPECT_EQ(node.InMemoryLogSize(), 2U) << "快照覆盖的前缀不占内存";
  EXPECT_EQ(node.CommitIndex(), 4);
  EXPECT_EQ(node.LastApplied(), 4);
  EXPECT_EQ(restarted.Kv().Get("k1"), "v1");
  EXPECT_EQ(restarted.Kv().Get("k4"), "v4");
  EXPECT_FALSE(restarted.Kv().Has("k5")) << "未提交的尾部不能进状态机";
  EXPECT_FALSE(restarted.Kv().Has("k6"));

  // leader 追认提交点后，尾部才被 apply（doc34 §0-4）。
  ASSERT_TRUE(node.AppendEntries(MakeAppendEntries(1, 6, 1, 6, {})).success);
  EXPECT_EQ(node.LastApplied(), 6);
  EXPECT_EQ(restarted.Kv().Get("k5"), "v5");
  EXPECT_EQ(restarted.Kv().Get("k6"), "v6");
}

// ─────────────────────────────────────────────────────────────────────────────
// 2) 快照损坏回退：最新代 CRC 错 → 回退上一代；全部代损坏 → FENCE（拒绝启动）
// ─────────────────────────────────────────────────────────────────────────────
namespace {

/** 把一代快照的 state.bin 翻一个字节（尺寸不变，只有 CRC 会查出）。 */
void CorruptSnapshotState(const std::string &snap_dir, int index) {
  const auto path = (std::filesystem::path(snap_dir) / ("snap-" + std::to_string(index)) / "state.bin").string();
  std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
  ASSERT_TRUE(file.is_open()) << path;
  file.seekg(0, std::ios::end);
  const auto size = static_cast<std::streamoff>(file.tellg());
  ASSERT_GT(size, 0) << "测试需要非空 state.bin";
  file.seekp(size - 1);
  char byte = 0;
  file.seekg(size - 1);
  ASSERT_TRUE(static_cast<bool>(file.get(byte)));
  byte = static_cast<char>(byte ^ 0x5A);
  file.clear();
  file.seekp(size - 1);
  file.write(&byte, 1);
  file.flush();
  ASSERT_TRUE(static_cast<bool>(file));
}

}  // namespace

TEST(RecoveryDeterminismTest, CorruptLatestSnapshotFallsBackThenFencesWhenAllCorrupt) {
  const auto dir = TempDir("snapshot-fallback");
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    AppendAndCommit(rig, 1, 1, 3);
    ASSERT_TRUE(rig.SaveSnapshot(3, 1));
    AppendAndCommit(rig, 1, 4, 3);
    ASSERT_TRUE(rig.SaveSnapshot(6, 1));
    ASSERT_EQ(rig.Store().GenerationCount(), 2U);
    rig.Shutdown();
  }
  // 最新代（snap-6）state.bin 翻字节：CRC32 必须查出 → 恢复回退 snap-3。
  CorruptSnapshotState((std::filesystem::path(dir) / "snap").string(), 6);

  RecoveryRig fallback;
  ASSERT_TRUE(fallback.Build(dir, /*reset=*/false)) << fallback.Error();
  const auto &diag = fallback.Diag();
  EXPECT_TRUE(diag.succeeded);
  EXPECT_TRUE(diag.snapshot_fallback_used) << "最新代 CRC 坏必须回退上一代，而不是拒绝启动";
  EXPECT_EQ(diag.snapshot_index, 3);
  EXPECT_GE(diag.snapshot_generations_rejected, 1U);
  EXPECT_EQ(diag.wal_base_index, 3);
  EXPECT_EQ(diag.wal_records_recovered, 3U) << "回退到 base=3 后 WAL 尾部是 4、5、6";
  EXPECT_EQ(diag.commit_index, 3);
  EXPECT_EQ(diag.last_applied, 3);
  EXPECT_EQ(fallback.Node().LogSize(), 6);
  EXPECT_EQ(fallback.Kv().Get("k3"), "v3");
  EXPECT_FALSE(fallback.Kv().Has("k4")) << "回退代之后的内容只能从 WAL 重放，未提交不得 apply";
  fallback.Shutdown();

  // 再损坏唯一剩下的 snap-3：没有任何完整代 → FENCE（拒绝启动，绝不猜状态）。
  CorruptSnapshotState((std::filesystem::path(dir) / "snap").string(), 3);
  RecoveryRig fenced;
  EXPECT_FALSE(fenced.Build(dir, /*reset=*/false)) << "所有快照代都坏掉时必须拒绝启动";
  EXPECT_NE(fenced.Error().find("snapshot_fence"), std::string::npos) << fenced.Error();
  const auto &fenced_diag = fenced.Diag();
  EXPECT_TRUE(fenced_diag.attempted);
  EXPECT_FALSE(fenced_diag.succeeded);
  EXPECT_FALSE(fenced_diag.failure_reason.empty());
}

// ─────────────────────────────────────────────────────────────────────────────
// 3) WAL 半记录截断：尾部半条 / 最后一条 CRC 错 → 截断到前一条并记录，恢复后能继续写
// ─────────────────────────────────────────────────────────────────────────────
TEST(RecoveryDeterminismTest, TornTailIsTruncatedAndRecoveryContinues) {
  // 3a) 尾部半条记录（崩溃现场）：截掉、保留前 3 条、之后还能继续追加且下标连续。
  const auto dir = TempDir("torn-tail");
  std::uint64_t clean_size = 0;
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    AppendAndCommit(rig, 1, 1, 3);
    const auto files = SegmentFiles(rig.WalDir());
    ASSERT_EQ(files.size(), 1U);
    clean_size = FileSizeOf(files.back());
    rig.Shutdown();
  }
  {
    std::ofstream out(SegmentFiles((std::filesystem::path(dir) / "wal").string()).back(),
                      std::ios::binary | std::ios::app);
    const char garbage[13] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
    out.write(garbage, sizeof(garbage));
  }

  RecoveryRig truncated;
  ASSERT_TRUE(truncated.Build(dir, /*reset=*/false)) << truncated.Error();
  const auto &diag = truncated.Diag();
  EXPECT_TRUE(diag.succeeded);
  EXPECT_EQ(diag.wal_truncated_bytes, 13U) << "torn tail 被截掉的字节数必须可观测";
  EXPECT_TRUE(diag.wal_contiguous);
  EXPECT_EQ(diag.wal_records_recovered, 3U) << "前 3 条完整记录必须保留";
  EXPECT_EQ(truncated.Node().LogSize(), 3);
  EXPECT_EQ(FileSizeOf(SegmentFiles(truncated.WalDir()).back()), clean_size) << "文件必须被物理截断回干净边界";
  // 截断后继续写：新条目下标从 4 开始，重启后仍连续。
  ASSERT_TRUE(truncated.Node().AppendEntries(
                  MakeAppendEntries(1, 3, 1, 4, {KvEntry(1, 4, "k4", "v4")}))
                  .success);
  EXPECT_EQ(truncated.Node().LastApplied(), 4);
  EXPECT_EQ(truncated.Node().LogSize(), 4);
  truncated.Shutdown();

  RecoveryRig after_append;
  ASSERT_TRUE(after_append.Build(dir, /*reset=*/false)) << after_append.Error();
  EXPECT_EQ(after_append.Node().LogSize(), 4) << "截断后追加的条目下标必须连续";
  EXPECT_EQ(after_append.Diag().wal_truncated_bytes, 0U) << "已经截干净，第二次恢复不应再截";
  ASSERT_TRUE(after_append.Node().AppendEntries(MakeAppendEntries(1, 4, 1, 4, {})).success);
  EXPECT_EQ(after_append.Kv().Get("k4"), "v4");

  // 3b) 最后一条记录 CRC 错（不是半条，是字节损坏）：同样截断到前一条并记录。
  const auto crc_dir = TempDir("crc-tail");
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(crc_dir, /*reset=*/true)) << rig.Error();
    AppendAndCommit(rig, 1, 1, 3);
    rig.Shutdown();
  }
  {
    const auto files = SegmentFiles((std::filesystem::path(crc_dir) / "wal").string());
    ASSERT_EQ(files.size(), 1U);
    // 段头 20B + 记录头 24B；把最后一条记录的 payload 翻一个字节 → CRC32 不对。
    std::fstream file(files.back(), std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(file.is_open());
    file.seekg(0, std::ios::end);
    const auto size = static_cast<std::streamoff>(file.tellg());
    file.seekg(size - 1);
    char byte = 0;
    ASSERT_TRUE(static_cast<bool>(file.get(byte)));
    byte = static_cast<char>(byte ^ 0x7F);
    file.clear();
    file.seekp(size - 1);
    file.write(&byte, 1);
    file.flush();
    ASSERT_TRUE(static_cast<bool>(file));
  }
  RecoveryRig crc_truncated;
  ASSERT_TRUE(crc_truncated.Build(crc_dir, /*reset=*/false)) << crc_truncated.Error();
  EXPECT_GT(crc_truncated.Diag().wal_truncated_bytes, 0U) << "CRC 错的尾部记录必须被截掉并记录";
  EXPECT_EQ(crc_truncated.Node().LogSize(), 2) << "只保留 CRC 正确的前 2 条";
  EXPECT_EQ(crc_truncated.Node().LastApplied(), 0) << "没有快照时 commit/applied 从 base=0 重新推进";
  EXPECT_FALSE(crc_truncated.Kv().Has("k3"));
}

// ─────────────────────────────────────────────────────────────────────────────
// 4) 缺段 / 空洞：中间段缺失、首段缺失 → FENCE（禁止静默错位）
// ─────────────────────────────────────────────────────────────────────────────
TEST(RecoveryDeterminismTest, MissingSegmentsFenceStartup) {
  // 4a) 中间段被删：段链出现空洞 → 打开 WAL 时就必须拒绝。
  const auto dir = TempDir("missing-middle");
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true, /*segment_entries=*/2)) << rig.Error();
    AppendAndCommit(rig, 1, 1, 6);
    ASSERT_EQ(SegmentFiles(rig.WalDir()).size(), 3U);
    rig.Shutdown();
  }
  {
    const auto files = SegmentFiles((std::filesystem::path(dir) / "wal").string());
    ASSERT_EQ(files.size(), 3U);
    std::error_code error;
    std::filesystem::remove(files[1], error);  // 删掉中间段（下标 3、4）
    ASSERT_FALSE(error);
  }
  RecoveryRig hole;
  EXPECT_FALSE(hole.Build(dir, /*reset=*/false)) << "缺段必须 FENCE，不能静默跳过";
  EXPECT_FALSE(hole.Error().empty());
  EXPECT_NE(hole.Error().find("hole"), std::string::npos) << hole.Error();

  // 4b) 首段被删：没有空洞的"段链"（3→5 连续），但 base+1=1 所在的段没了 → 恢复期 FENCE。
  const auto first_dir = TempDir("missing-first");
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(first_dir, /*reset=*/true, /*segment_entries=*/2)) << rig.Error();
    AppendAndCommit(rig, 1, 1, 6);
    rig.Shutdown();
  }
  {
    const auto files = SegmentFiles((std::filesystem::path(first_dir) / "wal").string());
    ASSERT_EQ(files.size(), 3U);
    std::error_code error;
    std::filesystem::remove(files[0], error);
    ASSERT_FALSE(error);
  }
  RecoveryRig missing_first;
  EXPECT_FALSE(missing_first.Build(first_dir, /*reset=*/false)) << "缺 base+1 所在段必须 FENCE";
  EXPECT_NE(missing_first.Error().find("wal_fence"), std::string::npos) << missing_first.Error();
  EXPECT_FALSE(missing_first.Diag().wal_contiguous);
  EXPECT_FALSE(missing_first.Diag().failure_reason.empty());
}

// ─────────────────────────────────────────────────────────────────────────────
// 5) term 回退：WAL 尾部 term 递减 / HST1 term 比日志旧 → FENCE
// ─────────────────────────────────────────────────────────────────────────────
TEST(RecoveryDeterminismTest, TermRegressionFencesStartup) {
  // 5a) WAL 尾部 term 递减（3,3,2）：日志被回滚过的痕迹 → FENCE。
  const auto dir = TempDir("wal-term-regression");
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(dir, /*reset=*/true)) << rig.Error();
    ASSERT_TRUE(rig.Wal().Append(MakeEntry(3, 1, "a"), nullptr));
    ASSERT_TRUE(rig.Wal().Append(MakeEntry(3, 2, "b"), nullptr));
    ASSERT_TRUE(rig.Wal().Append(MakeEntry(2, 3, "c"), nullptr));
    rig.Shutdown();
  }
  RecoveryRig wal_fenced;
  EXPECT_FALSE(wal_fenced.Build(dir, /*reset=*/false)) << "WAL term 回退必须 FENCE";
  EXPECT_NE(wal_fenced.Error().find("term_fence"), std::string::npos) << wal_fenced.Error();
  EXPECT_FALSE(wal_fenced.Diag().terms_monotonic);
  EXPECT_FALSE(wal_fenced.Diag().succeeded);

  // 5b) HST1 term 比日志旧（term/vote 被回滚）：硬状态被改写成 term=1，而日志最大 term=3。
  const auto hs_dir = TempDir("hard-state-rollback");
  {
    RecoveryRig rig;
    ASSERT_TRUE(rig.Build(hs_dir, /*reset=*/true)) << rig.Error();
    const auto reply = rig.Node().AppendEntries(
        MakeAppendEntries(3, 0, 0, 2, {KvEntry(3, 1, "k1", "v1"), KvEntry(3, 2, "k2", "v2")}));
    ASSERT_TRUE(reply.success);
    ASSERT_EQ(rig.HardStateFile().Term(), 3);
    rig.Shutdown();
  }
  {
    // 直接覆盖 HST1：模拟"hard state 比日志还旧"的磁盘损坏/回滚。
    HardState rolled_back((std::filesystem::path(hs_dir) / "hard_state").string());
    ASSERT_TRUE(rolled_back.Save(1, -1, nullptr));
  }
  RecoveryRig hs_fenced;
  EXPECT_FALSE(hs_fenced.Build(hs_dir, /*reset=*/false)) << "HST1 term 回退必须 FENCE";
  EXPECT_NE(hs_fenced.Error().find("term_fence"), std::string::npos) << hs_fenced.Error();
  EXPECT_FALSE(hs_fenced.Diag().terms_monotonic);
  EXPECT_TRUE(hs_fenced.Diag().hard_state_loaded);
  EXPECT_EQ(hs_fenced.Diag().hard_state_term, 1);
}

// ─────────────────────────────────────────────────────────────────────────────
// 6) 重复恢复幂等：同一节点连续 RecoverFromWal 多次，结果指纹逐字节一致
// ─────────────────────────────────────────────────────────────────────────────
TEST(RecoveryDeterminismTest, RepeatedRecoveryIsIdempotent) {
  const auto dir = TempDir("repeat-recovery");
  {
    RecoveryRig seed;
    ASSERT_TRUE(seed.Build(dir, /*reset=*/true)) << seed.Error();
    AppendAndCommit(seed, 1, 1, 4);
    ASSERT_TRUE(seed.SaveSnapshot(4, 1));
    ASSERT_TRUE(seed.Node()
                    .AppendEntries(MakeAppendEntries(1, 4, 1, 4, {KvEntry(1, 5, "k5", "v5")}))
                    .success);
    seed.Shutdown();
  }

  RecoveryRig rig;
  ASSERT_TRUE(rig.Build(dir, /*reset=*/false)) << rig.Error();
  const auto first = Fingerprint(rig);
  const auto first_diag = rig.Diag();

  for (int round = 0; round < 3; round++) {
    std::string error;
    ASSERT_TRUE(rig.Node().RecoverFromWal(&error)) << "第 " << (round + 2) << " 次恢复失败: " << error;
    const auto repeated = Fingerprint(rig);
    const auto &diag = rig.Diag();
    EXPECT_EQ(repeated, first) << "重复恢复必须幂等（第 " << (round + 2) << " 次指纹漂移）";
    EXPECT_EQ(diag.snapshot_index, first_diag.snapshot_index);
    EXPECT_EQ(diag.wal_base_index, first_diag.wal_base_index);
    EXPECT_EQ(diag.wal_records_recovered, first_diag.wal_records_recovered);
    EXPECT_EQ(diag.wal_truncated_bytes, first_diag.wal_truncated_bytes);
    EXPECT_EQ(diag.commit_index, first_diag.commit_index);
    EXPECT_EQ(diag.last_applied, first_diag.last_applied);
    EXPECT_EQ(diag.last_log_term, first_diag.last_log_term);
    EXPECT_TRUE(diag.succeeded);
  }
  EXPECT_EQ(rig.Node().LogSize(), 5);
  EXPECT_EQ(rig.Node().LastApplied(), 4);
}

// ─────────────────────────────────────────────────────────────────────────────
// 7) restart 状态 checksum：同一目录两次重启得到同一个指纹（确定性）
// ─────────────────────────────────────────────────────────────────────────────
TEST(RecoveryDeterminismTest, RestartStateChecksumIsStable) {
  const auto dir = TempDir("restart-checksum");
  {
    RecoveryRig seed;
    ASSERT_TRUE(seed.Build(dir, /*reset=*/true)) << seed.Error();
    AppendAndCommit(seed, 1, 1, 5);
    ASSERT_TRUE(seed.SaveSnapshot(5, 1));
    ASSERT_TRUE(seed.Node()
                    .AppendEntries(MakeAppendEntries(1, 5, 1, 5,
                                                     {KvEntry(1, 6, "k6", "v6"), KvEntry(1, 7, "k7", "v7")}))
                    .success);
    seed.Shutdown();
  }

  RecoveryRig first;
  ASSERT_TRUE(first.Build(dir, /*reset=*/false)) << first.Error();
  const auto first_print = Fingerprint(first);
  const auto first_summary = first_print.summary;
  EXPECT_EQ(first_summary.find("base=5;"), 0U) << first_summary;
  EXPECT_EQ(first.Node().LogSize(), 7);
  EXPECT_EQ(first.Node().LastApplied(), 5);
  first.Shutdown();

  RecoveryRig second;
  ASSERT_TRUE(second.Build(dir, /*reset=*/false)) << second.Error();
  const auto second_print = Fingerprint(second);
  EXPECT_EQ(second_print, first_print) << "两次重启的状态 checksum 必须一致: [" << first_print.summary << "] vs ["
                                       << second_print.summary << "]";
  EXPECT_EQ(second_print.summary, first_summary);
  EXPECT_EQ(second.Node().LogSize(), 7);
  EXPECT_EQ(second.Kv().Get("k5"), "v5");
  EXPECT_FALSE(second.Kv().Has("k6")) << "尾部仍未提交，重启后依旧不得提前 apply";

  // 两次重启的恢复诊断关键字段也必须一致（同盘 → 同恢复路径）。
  EXPECT_EQ(second.Diag().snapshot_index, first.Diag().snapshot_index);
  EXPECT_EQ(second.Diag().wal_base_index, first.Diag().wal_base_index);
  EXPECT_EQ(second.Diag().wal_records_recovered, first.Diag().wal_records_recovered);
  EXPECT_EQ(second.Diag().wal_truncated_bytes, first.Diag().wal_truncated_bytes);
  EXPECT_EQ(second.Diag().commit_index, first.Diag().commit_index);
  EXPECT_EQ(second.Diag().last_applied, first.Diag().last_applied);
  EXPECT_EQ(second.Diag().last_log_term, first.Diag().last_log_term);
  EXPECT_EQ(second.Diag().hard_state_term, first.Diag().hard_state_term);
}

}  // namespace bustub::replica::test
