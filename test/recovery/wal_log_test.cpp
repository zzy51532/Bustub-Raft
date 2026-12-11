//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_log_test.cpp
//
// 分段 WAL：产品化之后，日志不再是"一个越写越大的文件"，而是
// `<dir>/wal-<start_index>.log` + `CURRENT`。这个文件测五件事：
//   1) 追加/恢复的语义与单文件完全一致（下标是隐式的：start_index + 偏移）；
//   2) 写满就切段，段名带着自己的起始下标，重启后能按顺序拼回来；
//   3) 回收 = 删整段（`TruncateBefore`），不重写、不影响活动段；
//   4) 回退（`RewindTo`）只保留前缀，之后继续追加仍然连续；
//   5) 崩溃尾巴只截最后一段；中间段坏掉要报错，绝不能悄悄丢数据。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "gtest/gtest.h"
#include "replication/snapshot_file.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"
#include "replication/wal_record.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_wal_log_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto MakeEntry(int term, lsn_t lsn, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = lsn;
  entry.payload = payload;
  return entry;
}

auto SegmentFiles(const std::string &dir) -> std::vector<std::string> {
  std::vector<std::string> files;
  for (const auto &entry : std::filesystem::directory_iterator(dir)) {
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

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 30; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

auto MakeEntries(int term, int count, lsn_t base_lsn) -> std::vector<WalEntry> {
  std::vector<WalEntry> entries;
  for (int i = 0; i < count; i++) {
    WalEntry entry;
    entry.term = term;
    entry.lsn = base_lsn + i;
    entry.payload = "payload-" + std::to_string(base_lsn + i);
    entries.push_back(std::move(entry));
  }
  return entries;
}

/**
 * P0-1 删除失败注入：只让"第一段"（`wal-000000001.log`）的删除失败一次。
 *
 * 用于在两个平台确定性覆盖 Reset / TruncateBefore / RewindTo 的"删旧段失败 → 返回失败"
 * 路径，以及"失败时绝不创建新段制造 wal hole"的不变量。
 */
auto InjectFirstSegmentRemoveFailure(const std::string &path) -> bool {
  return path.find("wal-000000001.log") != std::string::npos;
}

/** P0-1 删除失败注入：只让 `wal-000000003.log` 的删除失败（RewindTo 不删第一段，用它）。 */
auto InjectSegment3RemoveFailure(const std::string &path) -> bool {
  return path.find("wal-000000003.log") != std::string::npos;
}

#if !defined(_WIN32)
auto RunningAsRoot() -> bool { return ::geteuid() == 0; }
#endif

auto Append(TcpTransport *transport, int term, int prev_index, int prev_term, int commit,
            std::vector<WalEntry> entries) -> AppendEntriesReply {
  AppendEntriesRequest request;
  request.term = term;
  request.leader_id = 0;
  request.prev_log_index = prev_index;
  request.prev_log_term = prev_term;
  request.leader_commit = commit;
  request.entries = std::move(entries);
  AppendEntriesReply reply;
  if (!transport->SendAppendEntries(0, request, &reply)) {
    AppendEntriesReply failed;
    failed.term = -1;
    failed.success = false;
    return failed;
  }
  return reply;
}

}  // namespace

TEST(WalLogTest, AppendAndRecoverRoundTrip) {
  const auto dir = TempDir("roundtrip");
  {
    WalLog log{dir};
    std::string error;
    ASSERT_TRUE(log.Open(&error)) << error;
    ASSERT_EQ(log.SegmentCount(), 1U) << "首次打开必须建好第一个段";
    for (int i = 1; i <= 3; i++) {
      ASSERT_TRUE(log.Append(MakeEntry(1, i * 10, "v" + std::to_string(i)), &error)) << error;
    }
    EXPECT_EQ(log.RecordCount(), 3U);
  }
  // 重启：段列表从目录重建（manifest 只提供 base_index）。
  WalLog reopened{dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 3U);
  for (std::size_t i = 0; i < entries.size(); i++) {
    EXPECT_EQ(entries[i].payload, "v" + std::to_string(i + 1));
    EXPECT_EQ(entries[i].lsn, static_cast<lsn_t>((i + 1) * 10));
    EXPECT_EQ(entries[i].term, 1);
  }
  EXPECT_EQ(reopened.RecordCount(), 3U);
  EXPECT_EQ(reopened.SegmentCount(), 1U);
}

TEST(WalLogTest, RotatesWhenSegmentIsFull) {
  const auto dir = TempDir("rotate");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(64ULL * 1024 * 1024, 4);  // 每 4 条切一段
  for (int i = 1; i <= 10; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "payload-" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U) << "10 条 / 每段 4 条 = 3 段";

  const auto files = SegmentFiles(dir);
  ASSERT_EQ(files.size(), 3U);
  EXPECT_NE(files[0].find("wal-000000001.log"), std::string::npos);
  EXPECT_NE(files[1].find("wal-000000005.log"), std::string::npos);
  EXPECT_NE(files[2].find("wal-000000009.log"), std::string::npos);

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 10U);
  for (std::size_t i = 0; i < entries.size(); i++) {
    EXPECT_EQ(entries[i].payload, "payload-" + std::to_string(i + 1));
  }
}

/**
 * 组提交账本：一个段内一批 100 条，只该付一次记录 fsync。
 *
 * 基线取 `Open()` 之后：建第一个段时要 fsync 一次段头（`CreateSegment` 记账），那是建段
 * 成本、不是本批次成本，所以断言看的是"这次 AppendBatch 带来的增量"。
 */
TEST(WalLogTest, BatchPaysOneFsyncPerSegment) {
  const auto dir = TempDir("batch-one-fsync");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  const auto fsync_before = log.FsyncCount();

  ASSERT_TRUE(log.AppendBatch(MakeEntries(1, 100, 1), &error)) << error;
  EXPECT_EQ(log.FsyncCount(), fsync_before + 1U) << "100 条一批、同段：只该付一次记录 fsync";
  EXPECT_EQ(log.SegmentCount(), 1U);
  EXPECT_EQ(log.RecordCount(), 100U);

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 100U);
  for (std::size_t i = 0; i < entries.size(); i++) {
    EXPECT_EQ(entries[i].term, 1);
    EXPECT_EQ(entries[i].lsn, static_cast<lsn_t>(i + 1));
    EXPECT_EQ(entries[i].payload, "payload-" + std::to_string(i + 1));
  }
}

/**
 * 批内跨段：25 条 / 每段 10 条 = 10 + 10 + 5。
 *
 * 段边界在批中间也必须"先 flush 再 Rotate"，否则 11..20 会被写到第一段的文件末尾、
 * 恢复时下标错位；同时跨段也只是每段一次 fsync，不能退回逐条 fsync。
 */
TEST(WalLogTest, BatchAcrossSegmentsKeepsOrder) {
  const auto dir = TempDir("batch-across-segments");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(64ULL * 1024 * 1024, 10);  // 每 10 条切一段

  ASSERT_TRUE(log.AppendBatch(MakeEntries(1, 25, 1), &error)) << error;
  EXPECT_EQ(log.SegmentCount(), 3U) << "25 条 / 每段 10 条 = 3 段";
  EXPECT_LT(log.FsyncCount(), 25U) << "跨 3 段也不该退回逐条 fsync";

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 25U);
  for (std::size_t i = 0; i < entries.size(); i++) {
    EXPECT_EQ(entries[i].lsn, static_cast<lsn_t>(i + 1)) << "批内跨段后下标仍须从 1 连续到 25";
    EXPECT_EQ(entries[i].payload, "payload-" + std::to_string(i + 1));
  }

  // 段文件按隐式下标连续：1..10 / 11..20 / 21..25。
  const auto files = SegmentFiles(dir);
  ASSERT_EQ(files.size(), 3U);
  EXPECT_NE(files[0].find("wal-000000001.log"), std::string::npos);
  EXPECT_NE(files[1].find("wal-000000011.log"), std::string::npos);
  EXPECT_NE(files[2].find("wal-000000021.log"), std::string::npos);
}

/**
 * 批内编码失败：整批一条都不写（不能留下"前半批已 fsync、后半批丢掉"）。
 *
 * 段界限特意调小（每 4 条切一段）且有效记录数 6 > 4：如果实现是"边编码边落盘"，
 * 超长 payload 的前 4 条会在段边界真的 fsync 下去，RecordCount / SegmentCount /
 * FsyncCount 就会变——本测试就是抓这个。
 */
TEST(WalLogTest, BatchEncodeFailureWritesNothing) {
  const auto dir = TempDir("batch-encode-failure");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(64ULL * 1024 * 1024, 4);
  const auto fsync_before = log.FsyncCount();

  std::vector<WalEntry> batch;
  for (int i = 1; i <= 6; i++) {
    batch.push_back(MakeEntry(1, i, "v" + std::to_string(i)));
  }
  batch.push_back(MakeEntry(1, 7, std::string(wal::kMaxPayloadBytes + 1, 'x')));  // 超长 → EncodeRecord 失败

  EXPECT_FALSE(log.AppendBatch(batch, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(log.RecordCount(), 0U) << "编码失败不得留下半批";
  EXPECT_EQ(log.SegmentCount(), 1U) << "半批不该触发切段";
  EXPECT_EQ(log.FsyncCount(), fsync_before) << "一条记录都不该落盘";

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  EXPECT_TRUE(entries.empty()) << "磁盘上也不能有半批残留";
}

TEST(WalLogTest, SegmentsSurviveReopen) {
  const auto dir = TempDir("reopen-segments");
  {
    WalLog log{dir};
    std::string error;
    ASSERT_TRUE(log.Open(&error)) << error;
    log.SetSegmentLimits(64ULL * 1024 * 1024, 2);
    for (int i = 1; i <= 7; i++) {
      ASSERT_TRUE(log.Append(MakeEntry(2, i, "e" + std::to_string(i)), &error)) << error;
    }
  }
  WalLog reopened{dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  EXPECT_EQ(reopened.SegmentCount(), 4U) << "2+2+2+1 条 → 4 段";
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 7U);
  EXPECT_EQ(entries.back().payload, "e7");

  // 重启之后继续写：下标接着隐含延续，不分叉。
  ASSERT_TRUE(reopened.Append(MakeEntry(2, 8, "e8"), &error)) << error;
  std::vector<WalEntry> after;
  ASSERT_TRUE(reopened.Recover(&after, &error)) << error;
  ASSERT_EQ(after.size(), 8U);
  EXPECT_EQ(after.back().payload, "e8");
}

TEST(WalLogTest, RecoverSkipsRecordsCoveredBySnapshot) {
  const auto dir = TempDir("base-index");
  {
    WalLog log{dir};
    std::string error;
    ASSERT_TRUE(log.Open(&error)) << error;
    for (int i = 1; i <= 6; i++) {
      ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
    }
    log.SetBaseIndex(4);  // 快照覆盖了 1..4
    ASSERT_TRUE(log.TruncateBefore(4, &error)) << error;
  }
  WalLog reopened{dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  EXPECT_EQ(reopened.BaseIndex(), 4) << "base_index 要落在 manifest 里";
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 2U) << "只重放快照之后的尾部";
  EXPECT_EQ(entries[0].payload, "v5");
  EXPECT_EQ(entries[1].payload, "v6");
}

TEST(WalLogTest, TruncateBeforeDeletesWholeSegments) {
  const auto dir = TempDir("gc");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(64ULL * 1024 * 1024, 4);
  for (int i = 1; i <= 12; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U);

  ASSERT_TRUE(log.TruncateBefore(8, &error)) << error;
  EXPECT_EQ(log.SegmentCount(), 1U) << "1..4 和 5..8 两段都整段删掉；9..12 保留";
  const auto files = SegmentFiles(dir);
  ASSERT_EQ(files.size(), 1U);
  EXPECT_NE(files[0].find("wal-000000009.log"), std::string::npos);

  // 活动段永远保留，哪怕它整体都 <= index（否则会新建一个空段、白丢写入点）。
  ASSERT_TRUE(log.TruncateBefore(1000, &error)) << error;
  EXPECT_EQ(log.SegmentCount(), 1U);

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  EXPECT_TRUE(entries.empty()) << "全部被快照覆盖之后，恢复出来的尾部应该是空的";
}

TEST(WalLogTest, RewindToKeepsPrefixAndKeepsAppending) {
  const auto dir = TempDir("rewind");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(64ULL * 1024 * 1024, 3);
  for (int i = 1; i <= 9; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U);

  ASSERT_TRUE(log.RewindTo(4, &error)) << error;
  EXPECT_EQ(log.RecordCount(), 4U);
  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 4U);
  EXPECT_EQ(entries.back().payload, "v4");

  ASSERT_TRUE(log.Append(MakeEntry(1, 5, "v5-new"), &error)) << error;
  std::vector<WalEntry> after;
  ASSERT_TRUE(log.Recover(&after, &error)) << error;
  ASSERT_EQ(after.size(), 5U);
  EXPECT_EQ(after.back().payload, "v5-new");
}

TEST(WalLogTest, TornTailIsTruncated) {
  const auto dir = TempDir("torn");
  {
    WalLog log{dir};
    std::string error;
    ASSERT_TRUE(log.Open(&error)) << error;
    for (int i = 1; i <= 5; i++) {
      ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
    }
  }
  // 模拟崩溃：最后一段尾部被写了半条垃圾。
  const auto files = SegmentFiles(dir);
  ASSERT_EQ(files.size(), 1U);
  {
    std::ofstream out(files.back(), std::ios::binary | std::ios::app);
    const char garbage[13] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
    out.write(garbage, sizeof(garbage));
  }

  WalLog reopened{dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 5U) << "半条记录必须被截掉，前面的记录不受影响";

  ASSERT_TRUE(reopened.Append(MakeEntry(1, 6, "v6"), &error)) << error;
  std::vector<WalEntry> after;
  ASSERT_TRUE(reopened.Recover(&after, &error)) << error;
  ASSERT_EQ(after.size(), 6U) << "截断之后还能继续写";
}

TEST(WalLogTest, CorruptMiddleSegmentIsRejected) {
  const auto dir = TempDir("corrupt-middle");
  {
    WalLog log{dir};
    std::string error;
    ASSERT_TRUE(log.Open(&error)) << error;
    log.SetSegmentLimits(64ULL * 1024 * 1024, 2);
    for (int i = 1; i <= 6; i++) {
      ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
    }
  }
  const auto files = SegmentFiles(dir);
  ASSERT_EQ(files.size(), 3U);
  {
    // 破坏中间段第一条记录的 payload（段头 20 + 记录头 24），CRC 会查到。
    std::fstream file(files[1], std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(20 + 24 + 1);
    const char bad = 0x7F;
    file.write(&bad, 1);
  }

  WalLog reopened{dir};
  std::string error;
  EXPECT_FALSE(reopened.Open(&error)) << "中间段坏了必须拒绝启动，不能悄悄丢一段";
  EXPECT_FALSE(error.empty());
}

TEST(WalLogTest, ServerRecoversSegmentedLogAfterRestart) {
  const auto dir = TempDir("server-restart");
  const int port = PickFreePort(19701);
  ASSERT_GT(port, 0);

  {
    WalLog log{dir};
    log.SetSegmentLimits(1ULL << 20, 2);  // 每 2 条切一段，让测试真的跨段
    std::string error;
    ASSERT_TRUE(log.Open(&error)) << error;

    // P4b：ReplicaTestEnv 装配；默认 WithRecovery(true) 在 Build 内 RecoverFromWal。
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&log);
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(server.Start());

    TcpTransport transport{std::vector<int>{port}};
    ASSERT_TRUE(Append(&transport, 1, 0, 0, 4, MakeEntries(1, 4, 1)).success);
    EXPECT_EQ(server.LogSize(), 4);
    EXPECT_EQ(server.PersistErrors(), 0);
    EXPECT_EQ(log.SegmentCount(), 2U) << "4 条 / 每段 2 条 = 2 段";
  }

  // 重启：同一个目录，段按顺序拼回来，日志长度与内容都不变。
  WalLog reopened{dir};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  const int port2 = PickFreePort(19711);
  ASSERT_GT(port2, 0);
  // P4b：ReplicaTestEnv 装配，Build 内 RecoverFromWal（旧代码手工调用）。
  ReplicaTestEnv restored_env{0, port2};
  restored_env.WithStorageEngine(&reopened);
  ASSERT_TRUE(restored_env.Build()) << restored_env.Error();
  auto &restored = restored_env.Server();
  EXPECT_EQ(restored.LogSize(), 4);
  EXPECT_EQ(restored.CommitIndex(), 0) << "提交点由 leader 后续的 AppendEntries 告知";
}

TEST(WalLogTest, SnapshotBaseIndexSkipsCompactedSegments) {
  const auto dir = TempDir("snapshot-base");
  const auto snapshot_path = (std::filesystem::path(dir) / "state.snapshot").string();

  // 快照覆盖 1..4，WAL 里有 1..6（模拟"快照已写、GC 还没来得及跑"）。
  SnapshotFile snapshot{snapshot_path};
  std::string error;
  ASSERT_TRUE(snapshot.Write(4, 1, MakeEntries(1, 4, 1), &error)) << error;

  WalLog log{dir};
  ASSERT_TRUE(log.Open(&error)) << error;
  ASSERT_TRUE(log.AppendBatch(MakeEntries(1, 6, 1), &error)) << error;

  const int port = PickFreePort(19801);
  ASSERT_GT(port, 0);
  // P4b：ReplicaTestEnv 装配，Build 内 RecoverFromWal（旧代码手工调用）。
  ReplicaTestEnv env{0, port};
  env.WithStorageEngine(&log).WithSnapshotFile(&snapshot);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();

  EXPECT_EQ(server.LogSize(), 6) << "快照 4 条 + 尾部 2 条 = 6";
  EXPECT_EQ(server.InMemoryLogSize(), 2U) << "1..4 在快照里，内存只装尾部";
  EXPECT_EQ(server.CommitIndex(), 4);
}

TEST(WalLogTest, RecoveryRejectsSnapshotOlderThanCompactedWal) {
  const auto dir = TempDir("stale-snapshot");
  const auto snapshot_path = (std::filesystem::path(dir) / "state.snapshot").string();

  SnapshotFile snapshot{snapshot_path};
  std::string error;
  ASSERT_TRUE(snapshot.Write(4, 1, MakeEntries(1, 4, 1), &error)) << error;

  WalLog log{dir};
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(1ULL << 20, 2);
  ASSERT_TRUE(log.AppendBatch(MakeEntries(1, 6, 1), &error)) << error;
  ASSERT_TRUE(log.TruncateBefore(5, &error)) << error;  // 日志回收点(5) 比快照(4) 新

  const int port = PickFreePort(19811);
  ASSERT_GT(port, 0);
  // P4b：恢复失败 = Build 失败（Build 内 RecoverFromWal 失败会让 Builder 返回 nullptr）。
  ReplicaTestEnv env{0, port};
  env.WithStorageEngine(&log).WithSnapshotFile(&snapshot);
  EXPECT_FALSE(env.Build()) << "中段已经被删掉，装出来的状态一定是错的";
  EXPECT_FALSE(env.Error().empty());
}

TEST(WalLogTest, ServerCompactsWholeSegmentsAndExposesMetrics) {
  const auto dir = TempDir("server-gc");
  const int port = PickFreePort(19851);
  ASSERT_GT(port, 0);
  WalLog log{dir};
  log.SetSegmentLimits(1ULL << 20, 2);
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;

  MetricsRegistry metrics;
  // P4b：ReplicaTestEnv 装配；Build 内 RecoverFromWal + 注册外部 metrics（WithMetrics）。
  ReplicaTestEnv env{0, port};
  env.WithStorageEngine(&log).WithMetrics(&metrics);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());

  TcpTransport transport{std::vector<int>{port}};
  ASSERT_TRUE(Append(&transport, 1, 0, 0, 6, MakeEntries(1, 6, 1)).success);
  ASSERT_EQ(log.SegmentCount(), 3U);
  EXPECT_EQ(server.LogSize(), 6) << "内存日志不受回收影响";

  // 快照覆盖到 4：1..4 所在的两段整段删掉，5..6 保留。
  ASSERT_TRUE(server.CompactWal(4));
  EXPECT_EQ(log.SegmentCount(), 1U);
  EXPECT_EQ(log.BaseIndex(), 4);

  const std::string rendered = metrics.Render();
  EXPECT_NE(rendered.find("raft_wal_base_index{node=\"0\"} 4"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("raft_wal_compactions_total{node=\"0\"} 1"), std::string::npos) << rendered;
  // WAL 大小/段数是并发安全的原子值：HTTP 线程读它们不会和切段/回收抢数据。
  EXPECT_NE(rendered.find("wal_bytes{node=\"0\"}"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("wal_segments{node=\"0\"} 1"), std::string::npos) << rendered;
  // 回收之后磁盘上只剩活动段里的 2 条（RecordCount 统计的是"实际还在盘上的记录"）。
  EXPECT_NE(rendered.find("wal_records{node=\"0\"} 2"), std::string::npos) << rendered;
}

TEST(WalLogTest, RewindToOnlyTruncatesAffectedSegment) {
  const auto dir = TempDir("rewind-segment");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(1ULL << 20, 3);
  for (int i = 1; i <= 9; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U);
  const auto before = SegmentFiles(dir);
  ASSERT_EQ(before.size(), 3U);
  const auto first_size = FileSizeOf(before[0]);
  const auto second_size = FileSizeOf(before[1]);

  // 保留 1..5：第一段原封不动，第二段截到 2 条，第三段整段删掉。
  ASSERT_TRUE(log.RewindTo(5, &error)) << error;
  EXPECT_EQ(log.SegmentCount(), 2U);
  const auto after = SegmentFiles(dir);
  ASSERT_EQ(after.size(), 2U);
  EXPECT_EQ(FileSizeOf(after[0]), first_size) << "前面的段一个字节都不该被重写";
  EXPECT_EQ(after[0], before[0]);
  EXPECT_NE(after[1].find("wal-000000004.log"), std::string::npos);
  EXPECT_LT(FileSizeOf(after[1]), second_size);

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 5U);
  EXPECT_EQ(entries.back().payload, "v5");

  ASSERT_TRUE(log.Append(MakeEntry(1, 6, "v6"), &error)) << error;
  std::vector<WalEntry> after_append;
  ASSERT_TRUE(log.Recover(&after_append, &error)) << error;
  ASSERT_EQ(after_append.size(), 6U);
  EXPECT_EQ(after_append.back().payload, "v6");
}

TEST(WalLogTest, RewindToZeroResetsToBaseBoundary) {
  const auto dir = TempDir("rewind-zero");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  for (int i = 1; i <= 5; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  log.SetBaseIndex(3);
  ASSERT_TRUE(log.RewindTo(0, &error)) << error;
  EXPECT_EQ(log.SegmentCount(), 1U);
  EXPECT_EQ(log.RecordCount(), 0U);
  EXPECT_EQ(log.LastSegmentStart(), 4) << "回退到 0 条 = 从 base+1 重新开始";

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  EXPECT_TRUE(entries.empty());

  ASSERT_TRUE(log.Append(MakeEntry(1, 4, "after"), &error)) << error;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 1U);
  EXPECT_EQ(entries[0].payload, "after");
}

TEST(WalLogTest, ResetStartsAtSnapshotBoundary) {
  const auto dir = TempDir("reset");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  for (int i = 1; i <= 5; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  log.SetBaseIndex(100);  // 安装了一份到 100 的快照
  ASSERT_TRUE(log.Reset(&error)) << error;
  EXPECT_EQ(log.SegmentCount(), 1U);
  EXPECT_EQ(log.RecordCount(), 0U);
  EXPECT_EQ(log.LastSegmentStart(), 101) << "新段必须从 101 开始，否则下标会错位";

  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  EXPECT_TRUE(entries.empty());

  ASSERT_TRUE(log.Append(MakeEntry(2, 101, "after-snapshot"), &error)) << error;
  std::vector<WalEntry> after;
  ASSERT_TRUE(log.Recover(&after, &error)) << error;
  ASSERT_EQ(after.size(), 1U);
  EXPECT_EQ(after[0].payload, "after-snapshot");
}

// ─────────────────────────────────────────────────────────────────────────────
// P0-1（docs/整合/37）：旧段删除失败不得静默忽略
//
// Reset 的契约："旧段全删干净 → 才创建 base+1 的新段"；任何一个旧段删不掉都必须返回
// false + error（调用方 FENCE/拒绝安装），绝不允许继续建新段。否则磁盘上"旧段 + 新段"
// 并存，下次恢复的段链校验会判 wal hole，二次重启也起不来（doc35 R35-14）。
// ─────────────────────────────────────────────────────────────────────────────

TEST(WalLogTest, ResetReportsRemoveFailureAndCreatesNoNewSegment) {
  const auto dir = TempDir("reset-remove-fail");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(1ULL << 20, 2);  // 5 条 / 每段 2 条 → 3 段：1..2 / 3..4 / 5
  for (int i = 1; i <= 5; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U);
  const auto before = SegmentFiles(dir);
  ASSERT_EQ(before.size(), 3U);

  log.SetBaseIndex(100);  // 模拟安装了一份到 100 的快照
  log.SetTestRemoveFailureHook(&InjectFirstSegmentRemoveFailure);
  EXPECT_FALSE(log.Reset(&error)) << "删旧段失败必须返回 false，不能静默继续";
  EXPECT_NE(error.find("cannot remove wal segment during reset"), std::string::npos) << error;
  EXPECT_NE(error.find("injected remove failure"), std::string::npos) << error;
  EXPECT_EQ(log.SegmentCount(), 3U) << "失败时不得清空内存段表假装成功";
  EXPECT_EQ(SegmentFiles(dir), before) << "删旧段失败时不得创建 base+1 的新段（否则就是 wal hole）";
  for (const auto &file : SegmentFiles(dir)) {
    EXPECT_EQ(file.find("wal-00000101.log"), std::string::npos) << "失败路径上不允许出现新段: " << file;
  }

  // 解除注入后重试：真的删干净、新段从 base+1 开始，恢复无 hole。
  log.SetTestRemoveFailureHook(nullptr);
  ASSERT_TRUE(log.Reset(&error)) << error;
  EXPECT_EQ(log.SegmentCount(), 1U);
  EXPECT_EQ(log.LastSegmentStart(), 101);
  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  EXPECT_TRUE(entries.empty());
}

TEST(WalLogTest, ResetRemoveFailureDuringRecoveryFencesInsteadOfWalHole) {
  // 真实恢复窗口（doc34 I-4）：快照 base=6 已 publish，WAL 物理位置还停在 1..5
  // （NextAppendIndex=6 <= base）→ RecoverFromWal 必须把 WAL rebase 到 base=6。
  // 让这次 rebase 的旧段删除失败：恢复必须 FENCE（Build 失败），且不得造出新段。
  const auto dir = TempDir("reset-remove-fence");
  const auto snapshot_path = (std::filesystem::path(dir) / "state.snapshot").string();
  SnapshotFile snapshot{snapshot_path};
  std::string error;
  ASSERT_TRUE(snapshot.Write(6, 1, MakeEntries(1, 6, 1), &error)) << error;

  {
    WalLog log{dir};
    ASSERT_TRUE(log.Open(&error)) << error;
    log.SetSegmentLimits(1ULL << 20, 2);
    ASSERT_TRUE(log.AppendBatch(MakeEntries(1, 5, 1), &error)) << error;
    ASSERT_EQ(log.SegmentCount(), 3U);
    const auto before = SegmentFiles(dir);
    ASSERT_EQ(before.size(), 3U);

    log.SetTestRemoveFailureHook(&InjectFirstSegmentRemoveFailure);
    const int port = PickFreePort(19821);
    ASSERT_GT(port, 0);
    ReplicaTestEnv env{0, port};
    env.WithStorageEngine(&log).WithSnapshotFile(&snapshot);
    EXPECT_FALSE(env.Build()) << "rebase 删旧段失败必须拒绝启动（FENCE），不能静默建新段";
    EXPECT_NE(env.Error().find("wal_fence"), std::string::npos) << env.Error();
    EXPECT_NE(env.Error().find("cannot remove wal segment"), std::string::npos) << env.Error();
    EXPECT_EQ(SegmentFiles(dir), before) << "FENCE 路径不得创建 base+1 的新段";
  }  // 旧进程退出（真实重启语义）

  // 二次重启：磁盘上仍是完整的旧段链（没有新段）→ 只应拒绝"rebasing"，不应误判 wal hole；
  // 打开+恢复旧段链本身必须成功（证明失败路径没有破坏磁盘布局）。
  WalLog reopened{dir};
  ASSERT_TRUE(reopened.Open(&error)) << "失败的重置不应破坏旧段链: " << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << "失败的重置不得造出 wal hole: " << error;
  EXPECT_EQ(entries.size(), 5U);
}

TEST(WalLogTest, ResetFailsWhenOldSegmentIsReallyUndeletable) {
  // 平台真实故障注入（不是探针）：Windows 用占用的句柄（fopen 打开的文件没有
  // FILE_SHARE_DELETE，DeleteFile 会 sharing violation）；POSIX 用只读父目录（EACCES）。
  const auto dir = TempDir("reset-remove-blocked");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(1ULL << 20, 2);
  for (int i = 1; i <= 5; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U);
  const auto before = SegmentFiles(dir);
  ASSERT_EQ(before.size(), 3U);
  log.SetBaseIndex(100);

#if defined(_WIN32)
  std::FILE *blocked = std::fopen(before.front().c_str(), "rb");
  ASSERT_NE(blocked, nullptr) << "无法打开旧段用于占用: " << before.front();
  const bool reset_ok = log.Reset(&error);
  std::fclose(blocked);
  EXPECT_FALSE(reset_ok) << "Windows 上被占用的旧段删不掉，Reset 必须返回 false";
#else
  if (RunningAsRoot()) {
    GTEST_SKIP() << "只读目录故障注入在 root 下无效";
  }
  const auto original_perms = std::filesystem::status(dir).permissions();
  std::error_code permission_error;
  std::filesystem::permissions(dir,
                               std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec |
                                   std::filesystem::perms::group_read | std::filesystem::perms::group_exec,
                               std::filesystem::perm_options::replace, permission_error);
  ASSERT_FALSE(permission_error) << permission_error.message();
  const bool reset_ok = log.Reset(&error);
  std::filesystem::permissions(dir, original_perms, std::filesystem::perm_options::replace, permission_error);
  EXPECT_FALSE(reset_ok) << "POSIX 上只读目录里的旧段删不掉，Reset 必须返回 false";
#endif
  EXPECT_NE(error.find("cannot remove wal segment during reset"), std::string::npos) << error;
  EXPECT_EQ(SegmentFiles(dir), before) << "删除失败时不得创建新段";

  // 解除阻塞后重试必须成功收敛：单段、从 base+1 开始。
  ASSERT_TRUE(log.Reset(&error)) << error;
  EXPECT_EQ(log.SegmentCount(), 1U);
  EXPECT_EQ(log.LastSegmentStart(), 101);
  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  EXPECT_TRUE(entries.empty());
}

TEST(WalLogTest, TruncateBeforeRemoveFailureKeepsBaseAndSegments) {
  const auto dir = TempDir("gc-remove-fail");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(1ULL << 20, 2);  // 1..2 / 3..4 / 5
  for (int i = 1; i <= 5; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U);

  log.SetTestRemoveFailureHook(&InjectFirstSegmentRemoveFailure);
  EXPECT_FALSE(log.TruncateBefore(2, &error)) << "回收删旧段失败必须返回 false";
  EXPECT_NE(error.find("cannot remove wal segment during truncate"), std::string::npos) << error;
  EXPECT_EQ(log.SegmentCount(), 3U) << "失败时不得假装已回收";
  EXPECT_EQ(log.BaseIndex(), 0) << "失败时 base 不得前移（否则日志被跳过）";

  log.SetTestRemoveFailureHook(nullptr);
  ASSERT_TRUE(log.TruncateBefore(2, &error)) << error;
  EXPECT_EQ(log.SegmentCount(), 2U);
  EXPECT_EQ(log.BaseIndex(), 2);
}

TEST(WalLogTest, RewindToRemoveFailureIsReported) {
  const auto dir = TempDir("rewind-remove-fail");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  log.SetSegmentLimits(1ULL << 20, 2);  // 1..2 / 3..4 / 5
  for (int i = 1; i <= 5; i++) {
    ASSERT_TRUE(log.Append(MakeEntry(1, i, "v" + std::to_string(i)), &error)) << error;
  }
  ASSERT_EQ(log.SegmentCount(), 3U);

  log.SetTestRemoveFailureHook(&InjectSegment3RemoveFailure);
  // 回退到 2 条：目标段 1..2 不变，要整体删除 3..4 与 5 两段；删 3..4 失败。
  EXPECT_FALSE(log.RewindTo(2, &error)) << "回退时删后续段失败必须返回 false";
  EXPECT_NE(error.find("cannot remove wal segment during rewind"), std::string::npos) << error;

  log.SetTestRemoveFailureHook(nullptr);
  ASSERT_TRUE(log.RewindTo(2, &error)) << error;
  EXPECT_EQ(log.SegmentCount(), 1U);
  std::vector<WalEntry> entries;
  ASSERT_TRUE(log.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 2U);
  EXPECT_EQ(entries.back().payload, "v2");
}

}  // namespace bustub::replication
