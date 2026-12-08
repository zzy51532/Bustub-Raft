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
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/snapshot_file.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"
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

}  // namespace bustub::replication
