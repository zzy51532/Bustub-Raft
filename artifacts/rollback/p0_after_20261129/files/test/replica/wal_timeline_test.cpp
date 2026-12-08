//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_timeline_test.cpp
//
// Identification: test/replica/wal_timeline_test.cpp
//
// Phase 7 P2a：WAL 时间线 sidecar。
//
// 覆盖范围（纯本地文件，不建 socket、不启动服务）：
//   1) JSONL 追加 / Load / Scan；
//   2) 时间查找 LookupIndexAtOrBefore(ts_ms)（二分，含时钟回拨钳制）；
//   3) index 校验：重复 / 非单调在 Append 时拒绝，在 Load 时跳过并计数；
//   4) 损坏行 / 崩溃尾巴（半行）不阻塞加载，尾巴会被截掉且不影响后续追加；
//   5) 重启续写（新实例读旧文件后继续追加）；
//   6) Rewind/Reset 后的 TruncateAfter（时间线尾部裁剪）；
//   7) WalWriter 写入钩子：append 成功才追加；时间线打开/追加失败只告警，不影响 Append；
//   8) ReplicaConfig 新字段 + ResolveWalTimelinePath 推导 + key=value 解析。
//
// 不变量：不读也不写 WalRecord/WalLog 的磁盘格式；所有状态都在临时目录里的
// `wal_timeline.jsonl` 这一个旁路文件上。
//
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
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
#include "replication/config.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_timeline.h"
#include "replication/wal_writer.h"

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_wal_timeline_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto TimelinePath(const std::string &dir) -> std::string {
  return (std::filesystem::path(dir) / "wal_timeline.jsonl").string();
}

void WriteRaw(const std::string &path, const std::string &content) {
  std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
  out << content;
}

auto ReadWholeFile(const std::string &path) -> std::string {
  std::ifstream in(path, std::ios::in | std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

auto CountLines(const std::string &path) -> std::size_t {
  const auto content = ReadWholeFile(path);
  std::size_t lines = 0;
  for (const char c : content) {
    if (c == '\n') {
      lines++;
    }
  }
  return lines;
}

/** 记录一条（ts 显式给，便于测时间查找）。 */
void AppendRecord(WalTimeline *timeline, std::int64_t index, std::int64_t term, std::int64_t ts_ms) {
  std::string error;
  ASSERT_TRUE(timeline->Append(index, term, ts_ms, &error)) << error;
}

/** 测试用内存 WalStorage：不落盘，只按调用顺序保存条目（模拟物理 append 成功）。 */
class MemoryWalStorage : public WalStorage {
 public:
  auto Append(const WalEntry &entry, std::string *error) -> bool override {
    (void)error;
    entries_.push_back(entry);
    return true;
  }
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override {
    (void)error;
    entries_.insert(entries_.end(), entries.begin(), entries.end());
    return true;
  }
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool override {
    (void)error;
    *entries = entries_;
    return true;
  }
  auto RewindTo(std::size_t records, std::string *error) -> bool override {
    (void)error;
    if (records > entries_.size()) {
      return false;
    }
    entries_.resize(records);
    return true;
  }
  auto Reset(std::string *error) -> bool override {
    (void)error;
    entries_.clear();
    return true;
  }
  auto SizeBytes() const -> std::uint64_t override { return entries_.size() * 16U; }
  auto RecordCount() const -> std::size_t override { return entries_.size(); }
  auto FsyncCount() const -> std::uint64_t override { return 0; }

  auto Entries() const -> const std::vector<WalEntry> & { return entries_; }

 private:
  std::vector<WalEntry> entries_;
};

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 1. 路径 / 基础追加 / Load
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineTest, PathForWalDir) {
  // 期望值统一用 `std::filesystem::path` 拼（TimelinePath），不要把分隔符硬编码成 '/'：
  // Windows 的 `path::string()` 是原生 '\\' 分隔符，硬编码 POSIX 断言会误红（P0-3）。
  EXPECT_EQ(WalTimeline::PathForWalDir("/tmp/wal"), TimelinePath("/tmp/wal"));
  EXPECT_EQ(WalTimeline::PathForWalDir("wal"), TimelinePath("wal"));
  EXPECT_EQ(WalTimeline::PathForWalDir(""), "wal_timeline.jsonl");
#if defined(_WIN32)
  EXPECT_EQ(WalTimeline::PathForWalDir("wal"), "wal\\wal_timeline.jsonl")
      << "Windows 原生分隔符是 '\\\\'（fopen 两种都接受，但返回字符串要如实反映 path::string）";
#else
  EXPECT_EQ(WalTimeline::PathForWalDir("wal"), "wal/wal_timeline.jsonl");
#endif
}

TEST(WalTimelineTest, AppendThenLoad) {
  const auto dir = TempDir("append-load");
  const auto path = TimelinePath(dir);
  WalTimeline timeline{path};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  EXPECT_TRUE(timeline.Empty());
  EXPECT_EQ(timeline.Size(), 0U);

  AppendRecord(&timeline, 1, 1, 1000);
  AppendRecord(&timeline, 2, 1, 2000);
  AppendRecord(&timeline, 3, 2, 3000);
  EXPECT_EQ(timeline.Size(), 3U);
  EXPECT_EQ(timeline.AppendCount(), 3U);
  EXPECT_EQ(timeline.ErrorCount(), 0U);
  EXPECT_TRUE(std::filesystem::exists(path));

  std::vector<WalTimelineRecord> loaded;
  ASSERT_TRUE(timeline.Load(&loaded, &error)) << error;
  ASSERT_EQ(loaded.size(), 3U);
  EXPECT_EQ(loaded[0].index, 1);
  EXPECT_EQ(loaded[0].term, 1);
  EXPECT_EQ(loaded[0].ts_ms, 1000);
  EXPECT_EQ(loaded[2].index, 3);
  EXPECT_EQ(loaded[2].term, 2);
  EXPECT_EQ(loaded[2].ts_ms, 3000);

  WalTimelineRecord last;
  ASSERT_TRUE(timeline.LastRecord(&last));
  EXPECT_EQ(last.index, 3);

  // 新实例（模拟进程重启）能读回同样的记录。
  WalTimeline reopened{path};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalTimelineRecord> reloaded;
  ASSERT_TRUE(reopened.Load(&reloaded, &error)) << error;
  ASSERT_EQ(reloaded.size(), 3U);
  EXPECT_EQ(reloaded[1].index, 2);
}

TEST(WalTimelineTest, NowMsIsPlausibleWallClock) {
  const auto now = WalTimeline::NowMs();
  EXPECT_GT(now, 1'600'000'000'000LL);  // 2020 年以后
}

/** fsync 是可选开关（默认关；打开后每条 flush+fsync，现场可改）。 */
TEST(WalTimelineTest, FsyncOptionIsHonored) {
  const auto dir = TempDir("fsync");
  const auto path = TimelinePath(dir);
  WalTimeline timeline{path, true};
  EXPECT_TRUE(timeline.FsyncEnabled());
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  AppendRecord(&timeline, 1, 1, 100);
  timeline.SetFsyncEnabled(false);
  EXPECT_FALSE(timeline.FsyncEnabled());
  AppendRecord(&timeline, 2, 1, 200);
  EXPECT_EQ(CountLines(path), 2U);
}

// ────────────────────────────────────────────────────────────────────────────
// 2. 时间查找
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineTest, LookupIndexAtOrBefore) {
  const auto dir = TempDir("lookup");
  WalTimeline timeline{TimelinePath(dir)};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  AppendRecord(&timeline, 11, 1, 100);
  AppendRecord(&timeline, 12, 1, 200);
  AppendRecord(&timeline, 13, 2, 300);

  std::int64_t index = -1;
  EXPECT_FALSE(timeline.LookupIndexAtOrBefore(99, &index));  // 早于第一条
  ASSERT_TRUE(timeline.LookupIndexAtOrBefore(100, &index));
  EXPECT_EQ(index, 11);
  ASSERT_TRUE(timeline.LookupIndexAtOrBefore(250, &index));
  EXPECT_EQ(index, 12);  // 落在两条之间 = 前一条
  ASSERT_TRUE(timeline.LookupIndexAtOrBefore(300, &index));
  EXPECT_EQ(index, 13);
  ASSERT_TRUE(timeline.LookupIndexAtOrBefore(1'000'000, &index));
  EXPECT_EQ(index, 13);  // 晚于最后一条 = 最后一条

  WalTimelineRecord record;
  ASSERT_TRUE(timeline.LookupRecordAtOrBefore(200, &record));
  EXPECT_EQ(record.index, 12);
  EXPECT_EQ(record.term, 1);
  EXPECT_EQ(record.ts_ms, 200);
}

/** 墙上时钟回拨：ts 不降序（内存里抬到上一条），时间查找仍然单调可用。 */
TEST(WalTimelineTest, TimestampIsClampedNonDecreasing) {
  const auto dir = TempDir("ts-clamp");
  WalTimeline timeline{TimelinePath(dir)};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  AppendRecord(&timeline, 1, 1, 500);
  AppendRecord(&timeline, 2, 1, 300);  // 回拨：落盘/内存都记为 500
  AppendRecord(&timeline, 3, 1, 400);

  std::vector<WalTimelineRecord> records;
  ASSERT_TRUE(timeline.Load(&records, &error)) << error;
  ASSERT_EQ(records.size(), 3U);
  EXPECT_EQ(records[1].ts_ms, 500);
  EXPECT_EQ(records[2].ts_ms, 500);

  std::int64_t index = -1;
  ASSERT_TRUE(timeline.LookupIndexAtOrBefore(500, &index));
  EXPECT_EQ(index, 3);
}

// ────────────────────────────────────────────────────────────────────────────
// 3. index 单调 / 重复校验
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineTest, DuplicateIndexRejectedByAppend) {
  const auto dir = TempDir("duplicate");
  const auto path = TimelinePath(dir);
  WalTimeline timeline{path};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  AppendRecord(&timeline, 1, 1, 100);
  AppendRecord(&timeline, 2, 1, 200);

  EXPECT_FALSE(timeline.Append(static_cast<std::int64_t>(2), 1, 300, &error));
  EXPECT_NE(error.find("duplicate index"), std::string::npos) << error;
  EXPECT_EQ(timeline.Size(), 2U);
  EXPECT_EQ(timeline.AppendCount(), 2U);
  EXPECT_EQ(timeline.ErrorCount(), 1U);
  EXPECT_EQ(CountLines(path), 2U);  // 被拒绝的记录不落盘
}

TEST(WalTimelineTest, NonMonotonicIndexRejectedByAppend) {
  const auto dir = TempDir("non-monotonic");
  WalTimeline timeline{TimelinePath(dir)};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  AppendRecord(&timeline, 1, 1, 100);
  AppendRecord(&timeline, 3, 1, 200);
  EXPECT_FALSE(timeline.Append(static_cast<std::int64_t>(2), 1, 300, &error));
  EXPECT_NE(error.find("non-monotonic index"), std::string::npos) << error;

  // 校验只影响拒绝本次追加；后续更大的 index 仍可写。
  AppendRecord(&timeline, 4, 1, 400);
  EXPECT_EQ(timeline.Size(), 3U);
}

/** 人/别的工具写坏了文件：重复与非单调行在 Load 时被跳过并计入报告，有效记录仍可用。 */
TEST(WalTimelineTest, ScanReportsDuplicateAndNonMonotonic) {
  const auto dir = TempDir("scan-duplicate");
  const auto path = TimelinePath(dir);
  WriteRaw(path, "{\"index\":1,\"term\":1,\"ts_ms\":100}\n"
                 "{\"index\":1,\"term\":1,\"ts_ms\":150}\n"  // 重复
                 "{\"index\":3,\"term\":1,\"ts_ms\":300}\n"
                 "{\"index\":2,\"term\":1,\"ts_ms\":250}\n");  // 回退
  WalTimeline timeline{path};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;

  std::vector<WalTimelineRecord> records;
  WalTimelineScanReport report;
  ASSERT_TRUE(timeline.Scan(&records, &report, &error)) << error;
  EXPECT_EQ(report.total_lines, 4U);
  EXPECT_EQ(report.valid_records, 2U);
  EXPECT_EQ(report.duplicate_index, 1U);
  EXPECT_EQ(report.non_monotonic, 1U);
  EXPECT_EQ(report.corrupt_lines, 0U);
  EXPECT_FALSE(report.Ok());
  ASSERT_EQ(records.size(), 2U);
  EXPECT_EQ(records[0].index, 1);
  EXPECT_EQ(records[1].index, 3);

  // 内存索引以"有效前缀"为准：时间查找/续写都按 1,3 处理。
  AppendRecord(&timeline, 4, 1, 400);
  std::vector<WalTimelineRecord> after;
  ASSERT_TRUE(timeline.Load(&after, &error)) << error;
  ASSERT_EQ(after.size(), 3U);
  EXPECT_EQ(after.back().index, 4);
}

// ────────────────────────────────────────────────────────────────────────────
// 4. 损坏行 / 崩溃尾巴
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineTest, CorruptLineSkipped) {
  const auto dir = TempDir("corrupt-line");
  const auto path = TimelinePath(dir);
  WriteRaw(path, "{\"index\":1,\"term\":1,\"ts_ms\":100}\n"
                 "not-a-json-line\n"
                 "{\"index\":2,\"term\":1,\"ts_ms\":200}\n"
                 "\n");
  WalTimeline timeline{path};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;  // 损坏行不阻塞打开

  std::vector<WalTimelineRecord> records;
  WalTimelineScanReport report;
  ASSERT_TRUE(timeline.Scan(&records, &report, &error)) << error;
  EXPECT_EQ(report.total_lines, 4U);  // 3 条内容行 + 末尾空行
  EXPECT_EQ(report.blank_lines, 1U);
  EXPECT_EQ(report.valid_records, 2U);
  EXPECT_EQ(report.corrupt_lines, 1U);
  EXPECT_FALSE(report.Ok());
  EXPECT_FALSE(report.errors.empty());

  // 有效记录照常查找；追加从最后一条有效记录继续，不被坏行污染。
  std::int64_t index = -1;
  ASSERT_TRUE(timeline.LookupIndexAtOrBefore(200, &index));
  EXPECT_EQ(index, 2);
  AppendRecord(&timeline, 3, 1, 300);
  EXPECT_EQ(timeline.Size(), 3U);
}

TEST(WalTimelineTest, TornTailIsTruncatedNotLoaded) {
  const auto dir = TempDir("torn-tail");
  const auto path = TimelinePath(dir);
  // 模拟崩溃：最后一条只写了一半（无换行）。
  WriteRaw(path, "{\"index\":1,\"term\":1,\"ts_ms\":100}\n{\"index\":2,\"te");
  WalTimeline timeline{path};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  EXPECT_EQ(timeline.Size(), 1U);
  EXPECT_EQ(timeline.LastScanReport().corrupt_lines, 1U);

  // 续写不粘连：第 2 条最终是完整一行，重新加载 2 条都有效。
  AppendRecord(&timeline, 2, 1, 200);
  WalTimeline reopened{path};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalTimelineRecord> records;
  ASSERT_TRUE(reopened.Load(&records, &error)) << error;
  ASSERT_EQ(records.size(), 2U);
  EXPECT_EQ(records[1].index, 2);
}

// ────────────────────────────────────────────────────────────────────────────
// 5. 重启续写
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineTest, RestartContinuesAppending) {
  const auto dir = TempDir("restart");
  const auto path = TimelinePath(dir);
  {
    WalTimeline first{path};
    std::string error;
    ASSERT_TRUE(first.Open(&error)) << error;
    for (std::int64_t index = 1; index <= 5; index++) {
      AppendRecord(&first, index, 1, 1000 + index);
    }
  }
  {
    WalTimeline second{path};
    std::string error;
    ASSERT_TRUE(second.Open(&error)) << error;
    EXPECT_EQ(second.Size(), 5U);
    AppendRecord(&second, 6, 2, 2000);
  }
  {
    WalTimeline third{path};
    std::string error;
    ASSERT_TRUE(third.Open(&error)) << error;
    std::vector<WalTimelineRecord> records;
    ASSERT_TRUE(third.Load(&records, &error)) << error;
    ASSERT_EQ(records.size(), 6U);
    EXPECT_EQ(records.back().index, 6);
    EXPECT_EQ(records.back().term, 2);
  }
}

// ────────────────────────────────────────────────────────────────────────────
// 6. Rewind/Reset 之后裁剪时间线尾部
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineTest, TruncateAfterDropTailAndAllowReuse) {
  const auto dir = TempDir("truncate");
  const auto path = TimelinePath(dir);
  WalTimeline timeline{path};
  std::string error;
  ASSERT_TRUE(timeline.Open(&error)) << error;
  for (std::int64_t index = 1; index <= 4; index++) {
    AppendRecord(&timeline, index, 1, index * 100);
  }
  ASSERT_TRUE(timeline.TruncateAfter(2, &error)) << error;
  EXPECT_EQ(timeline.Size(), 2U);

  // 回退后下标 3 可以重新使用（否则时间线会永久拒绝新记录）。
  AppendRecord(&timeline, 3, 2, 350);
  WalTimeline reopened{path};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalTimelineRecord> records;
  ASSERT_TRUE(reopened.Load(&records, &error)) << error;
  ASSERT_EQ(records.size(), 3U);
  EXPECT_EQ(records.back().index, 3);
  EXPECT_EQ(records.back().term, 2);
}

// ────────────────────────────────────────────────────────────────────────────
// 7. WalWriter 写入钩子
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineWriterTest, AppendHookWritesTimeline) {
  const auto dir = TempDir("writer-hook");
  const auto path = TimelinePath(dir);
  MemoryWalStorage storage;
  WalTimelineOptions options;
  options.path = path;
  storage.SetTimelineOptions(options);

  WalWriter writer{&storage};
  std::string error;
  ASSERT_TRUE(writer.Start(&error)) << error;
  EXPECT_TRUE(writer.TimelineEnabled());
  EXPECT_EQ(writer.TimelinePath(), path);

  WalEntry first;
  first.term = 3;
  ASSERT_TRUE(writer.Append(first, &error)) << error;

  WalEntry second;
  second.term = 4;
  WalEntry third;
  third.term = 4;
  ASSERT_TRUE(writer.AppendBatch(std::vector<WalEntry>{second, third}, &error)) << error;
  writer.Stop();

  EXPECT_EQ(writer.TimelineWrites(), 3U);
  EXPECT_EQ(writer.TimelineErrors(), 0U);
  EXPECT_EQ(storage.Entries().size(), 3U);

  WalTimeline timeline{path};
  ASSERT_TRUE(timeline.Open(&error)) << error;
  std::vector<WalTimelineRecord> records;
  ASSERT_TRUE(timeline.Load(&records, &error)) << error;
  ASSERT_EQ(records.size(), 3U);
  EXPECT_EQ(records[0].index, 1);
  EXPECT_EQ(records[0].term, 3);
  EXPECT_EQ(records[1].index, 2);
  EXPECT_EQ(records[1].term, 4);
  EXPECT_EQ(records[2].index, 3);
  EXPECT_GE(records[2].ts_ms, records[0].ts_ms);
}

/** 契约：时间线打不开/写不了时，Append 仍然成功（旁路失败绝不影响 WAL 提交）。 */
TEST(WalTimelineWriterTest, TimelineFailureNeverBlocksAppend) {
  const auto dir = TempDir("writer-failure");
  // 用一个普通文件当"占位目录"：<dir>/blocker 是文件，时间线父目录无法创建。
  const auto blocker = (std::filesystem::path(dir) / "blocker").string();
  WriteRaw(blocker, "not a directory");
  MemoryWalStorage storage;
  WalTimelineOptions options;
  options.path = (std::filesystem::path(blocker) / "wal_timeline.jsonl").string();
  storage.SetTimelineOptions(options);

  WalWriter writer{&storage};
  std::string error;
  ASSERT_TRUE(writer.Start(&error)) << error;
  EXPECT_FALSE(writer.TimelineEnabled());  // 打开失败 → 关闭，但 writer 正常
  EXPECT_GE(writer.TimelineErrors(), 1U);

  WalEntry entry;
  entry.term = 7;
  EXPECT_TRUE(writer.Append(entry, &error)) << error;  // 关键：不被旁路拖垮
  EXPECT_EQ(storage.Entries().size(), 1U);
  writer.Stop();

  // 显式在 Start 之前注入：同一个 writer 也可重新启用。
  const auto good_path = TimelinePath(dir);
  WalWriter second{&storage};
  second.SetTimelinePath(good_path);
  ASSERT_TRUE(second.Start(&error)) << error;
  EXPECT_TRUE(second.TimelineEnabled());
  WalEntry second_entry;
  second_entry.term = 8;
  EXPECT_TRUE(second.Append(second_entry, &error)) << error;
  second.Stop();
  EXPECT_TRUE(std::filesystem::exists(good_path));
}

/** 分段 WAL 的隐式下标：活动段第一条 = start_index（1），不是 start_index+1。 */
TEST(WalTimelineWalLogTest, NextAppendIndexMatchesImplicitWalIndex) {
  const auto dir = TempDir("wal-log-index");
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  EXPECT_EQ(log.NextAppendIndex(), 1);

  WalEntry first;
  first.term = 1;
  WalEntry second;
  second.term = 1;
  ASSERT_TRUE(log.AppendBatch(std::vector<WalEntry>{first, second}, &error)) << error;
  EXPECT_EQ(log.NextAppendIndex(), 3);
  ASSERT_TRUE(log.RewindTo(1, &error)) << error;
  EXPECT_EQ(log.NextAppendIndex(), 2);
  log.SetBaseIndex(5);
  ASSERT_TRUE(log.Reset(&error)) << error;
  EXPECT_EQ(log.NextAppendIndex(), 6);
}

/** 真 WalLog + WalWriter：时间线 index 与 WAL 隐式下标一致（生产装配的同一路径）。 */
TEST(WalTimelineWriterTest, RealWalLogTimelineMatchesImplicitIndex) {
  const auto dir = TempDir("wal-log-writer");
  const auto path = TimelinePath(dir);
  WalLog log{dir};
  std::string error;
  ASSERT_TRUE(log.Open(&error)) << error;
  WalTimelineOptions options;
  options.path = path;
  log.SetTimelineOptions(options);

  WalWriter writer{&log};
  ASSERT_TRUE(writer.Start(&error)) << error;
  WalEntry entry;
  entry.term = 2;
  ASSERT_TRUE(writer.Append(entry, &error)) << error;
  ASSERT_TRUE(writer.AppendBatch(std::vector<WalEntry>{entry, entry}, &error)) << error;
  writer.Stop();
  EXPECT_EQ(writer.TimelineWrites(), 3U);

  WalTimeline timeline{path};
  ASSERT_TRUE(timeline.Open(&error)) << error;
  std::vector<WalTimelineRecord> records;
  ASSERT_TRUE(timeline.Load(&records, &error)) << error;
  ASSERT_EQ(records.size(), 3U);
  EXPECT_EQ(records[0].index, 1);
  EXPECT_EQ(records[1].index, 2);
  EXPECT_EQ(records[2].index, 3);
}

// ────────────────────────────────────────────────────────────────────────────
// 8. ReplicaConfig 字段 / 路径推导 / key=value 解析
// ────────────────────────────────────────────────────────────────────────────
TEST(WalTimelineConfigTest, DefaultsAreEnabledWithDerivedPath) {
  ReplicaConfig config;
  EXPECT_TRUE(config.wal_timeline_enabled);
  EXPECT_TRUE(config.wal_timeline_path.empty());
  EXPECT_FALSE(config.wal_timeline_fsync);
  EXPECT_EQ(ResolveWalTimelinePath(config), "");  // 没有 WAL 目录 = 没有时间线

  config.data_dir = "wal";
  EXPECT_EQ(ResolveWalTimelinePath(config), (std::filesystem::path("wal") / "wal_timeline.jsonl").string());

  config.wal_timeline_path = "/tmp/custom_timeline.jsonl";
  EXPECT_EQ(ResolveWalTimelinePath(config), "/tmp/custom_timeline.jsonl");

  config.wal_timeline_path.clear();
  config.data_dir.clear();
  config.wal_path = (std::filesystem::path("logs") / "wal.log").string();
  EXPECT_EQ(ResolveWalTimelinePath(config), (std::filesystem::path("logs") / "wal_timeline.jsonl").string());

  config.wal_timeline_enabled = false;
  EXPECT_EQ(ResolveWalTimelinePath(config), "");
}

TEST(WalTimelineConfigTest, LoadFromFileParsesTimelineKeys) {
  const auto dir = TempDir("config-keys");
  const auto path = (std::filesystem::path(dir) / "replication.conf").string();
  const auto timeline_path = (std::filesystem::path(dir) / "custom.jsonl").string();
  WriteRaw(path, "wal_timeline = 1\n"
                 "wal_timeline_path = " +
                     timeline_path +
                     "\n"
                     "wal_timeline_fsync = true\n");
  ReplicaConfig config;
  std::string error;
  ASSERT_TRUE(config.LoadFromFile(path, &error)) << error;
  EXPECT_TRUE(config.wal_timeline_enabled);
  EXPECT_EQ(config.wal_timeline_path, timeline_path);
  EXPECT_TRUE(config.wal_timeline_fsync);

  WriteRaw(path, "wal_timeline_enabled = false\nwal_timeline_fsync = 0\n");
  ReplicaConfig disabled;
  ASSERT_TRUE(disabled.LoadFromFile(path, &error)) << error;
  EXPECT_FALSE(disabled.wal_timeline_enabled);
  EXPECT_FALSE(disabled.wal_timeline_fsync);

  WriteRaw(path, "wal_timeline = maybe\n");
  ReplicaConfig bad;
  EXPECT_FALSE(bad.LoadFromFile(path, &error));
  EXPECT_NE(error.find("invalid boolean value for wal_timeline"), std::string::npos) << error;
}

//===----------------------------------------------------------------------===//
// P4c：WalTimeline 真实错误路径（非法路径 / 不可读文件 / 截断重写失败 / 报告上限）
//===----------------------------------------------------------------------===//

namespace {

#if !defined(_WIN32)
auto ChmodPath(const std::string &path, mode_t mode) -> bool { return ::chmod(path.c_str(), mode) == 0; }
auto RunningAsRoot() -> bool { return ::geteuid() == 0; }
#endif

}  // namespace

TEST(WalTimelineTest, OpenRejectsInvalidPaths) {
  std::string error;
  // 空路径：显式失败并累计错误计数。
  {
    WalTimeline timeline("");
    EXPECT_FALSE(timeline.Open(&error));
    EXPECT_NE(error.find("path is empty"), std::string::npos) << error;
    EXPECT_GE(timeline.ErrorCount(), 1U);
    EXPECT_FALSE(timeline.LastError().empty());
  }

  // 父目录的一级是普通文件 → 目录创建失败。
  {
    const auto dir = TempDir("open_parent_file");
    const auto blocking_file = (std::filesystem::path(dir) / "blocked").string();
    WriteRaw(blocking_file, "x");
    WalTimeline timeline((std::filesystem::path(blocking_file) / "wal_timeline.jsonl").string());
    EXPECT_FALSE(timeline.Open(&error));
    EXPECT_FALSE(error.empty());
    EXPECT_GE(timeline.ErrorCount(), 1U);
  }

  // 路径过长（> NAME_MAX）：Load 视为空时间线，但追加流打开失败（真实 ENAMETOOLONG）。
  {
    const auto dir = TempDir("open_name_too_long");
    WalTimeline timeline((std::filesystem::path(dir) / std::string(300, 'a')).string());
    EXPECT_FALSE(timeline.Open(&error));
    EXPECT_NE(error.find("cannot open wal timeline for append"), std::string::npos) << error;
    EXPECT_FALSE(timeline.Append(1, 1, 1, &error));
    EXPECT_GE(timeline.ErrorCount(), 1U);
  }
}

TEST(WalTimelineTest, LoadHandlesTolerantJsonAndClampsTimestamps) {
  const auto dir = TempDir("tolerant_json");
  const auto path = TimelinePath(dir);
  // 空格、显式 '+' 号、时钟回拨、末尾无换行：全部必须被容忍/钳制。
  WriteRaw(path, "  { \"index\" : 1 , \"term\" : +2 , \"ts_ms\" : 1000 }  \n"
                 "{\"index\":2,\"term\":3,\"ts_ms\":900}\n"
                 "not json at all\n"
                 "\n"
                 "{\"index\":3,\"term\":4,\"ts_ms\":1200}");

  WalTimeline timeline(path);
  std::vector<WalTimelineRecord> records;
  WalTimelineScanReport report;
  std::string error;
  ASSERT_TRUE(timeline.Scan(&records, &report, &error)) << error;
  ASSERT_EQ(records.size(), 3U);
  EXPECT_EQ(records[0].index, 1);
  EXPECT_EQ(records[0].term, 2);
  EXPECT_EQ(records[0].ts_ms, 1000);
  EXPECT_EQ(records[1].ts_ms, 1000) << "时钟回拨必须钳制为不降序";
  EXPECT_EQ(records[2].ts_ms, 1200);
  EXPECT_EQ(report.corrupt_lines, 1U);
  EXPECT_EQ(report.blank_lines, 1U);
  // 末尾合法但缺换行：加载后必须补一个换行，后续 append 不会与它粘连。
  const auto content = ReadWholeFile(path);
  ASSERT_FALSE(content.empty());
  EXPECT_EQ(content.back(), '\n');
}

TEST(WalTimelineTest, ScanReportCapsErrorMessages) {
  const auto dir = TempDir("report_cap");
  const auto path = TimelinePath(dir);
  std::string content;
  for (int i = 0; i < 12; ++i) {
    content += "corrupt line " + std::to_string(i) + "\n";
  }
  WriteRaw(path, content);
  WalTimeline timeline(path);
  std::vector<WalTimelineRecord> records;
  WalTimelineScanReport report;
  std::string error;
  ASSERT_TRUE(timeline.Scan(&records, &report, &error)) << error;
  EXPECT_TRUE(records.empty());
  EXPECT_EQ(report.corrupt_lines, 12U);
  EXPECT_EQ(report.errors.size(), 8U) << "诊断文本上限 8 条，避免坏文件撑爆内存";
}

TEST(WalTimelineTest, EmptyTimelineLookupsReturnFalse) {
  const auto dir = TempDir("empty_lookup");
  const auto path = TimelinePath(dir);
  WriteRaw(path, "");
  WalTimeline timeline(path);
  std::string error;
  ASSERT_TRUE(timeline.Load(nullptr, &error)) << error;
  std::int64_t index = 0;
  EXPECT_FALSE(timeline.LookupIndexAtOrBefore(123456, &index));
  WalTimelineRecord record;
  EXPECT_FALSE(timeline.LookupRecordAtOrBefore(123456, &record));
  EXPECT_FALSE(timeline.LastRecord(&record));
  EXPECT_TRUE(timeline.Empty());
  EXPECT_EQ(timeline.Size(), 0U);
}

#if !defined(_WIN32)

TEST(WalTimelineTest, PosixIoFailuresAreReported) {
  if (RunningAsRoot()) {
    GTEST_SKIP() << "chmod 故障注入在 root 下无效";
  }
  const auto dir = TempDir("posix_io");
  const auto path = TimelinePath(dir);
  std::string error;
  {
    WalTimeline timeline(path);
    ASSERT_TRUE(timeline.Open(&error)) << error;
    ASSERT_TRUE(timeline.Append(1, 1, 1000, &error)) << error;
    ASSERT_TRUE(timeline.Append(2, 1, 1001, &error)) << error;
  }

  // 1) 文件不可读 → Load 失败（exists=true 但 ifstream 打不开）。
  ASSERT_TRUE(ChmodPath(path, 0000));
  {
    WalTimeline timeline(path);
    std::vector<WalTimelineRecord> records;
    EXPECT_FALSE(timeline.Load(&records, &error));
    EXPECT_NE(error.find("cannot open wal timeline for read"), std::string::npos) << error;
    EXPECT_TRUE(records.empty());
  }
  ASSERT_TRUE(ChmodPath(path, 0644));

  // 2) 文件不可写 → Open 的追加流打开失败；Append 也失败并累计错误。
  ASSERT_TRUE(ChmodPath(path, 0400));
  {
    WalTimeline timeline(path);
    std::vector<WalTimelineRecord> records;
    EXPECT_FALSE(timeline.Open(&error));
    EXPECT_NE(error.find("cannot open wal timeline for append"), std::string::npos) << error;
    EXPECT_FALSE(timeline.Append(3, 1, 1002, &error));
    EXPECT_GE(timeline.ErrorCount(), 1U);
  }
  ASSERT_TRUE(ChmodPath(path, 0644));

  // 3) 目录只读 → TruncateAfter 的原子重写失败并保留旧时间线。
  {
    WalTimeline timeline(path);
    ASSERT_TRUE(timeline.Open(&error)) << error;
    ASSERT_EQ(timeline.Size(), 2U);
    ASSERT_TRUE(ChmodPath(dir, 0555));
    EXPECT_FALSE(timeline.TruncateAfter(1, &error));
    EXPECT_NE(error.find("cannot rewrite wal timeline after truncate"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(dir, 0755));
    // 旧文件仍在，重新打开可继续读。
    WalTimeline reopened(path);
    std::vector<WalTimelineRecord> records;
    ASSERT_TRUE(reopened.Load(&records, &error)) << error;
    EXPECT_EQ(records.size(), 2U);
  }
}

#endif  // !defined(_WIN32)

}  // namespace bustub::replication
