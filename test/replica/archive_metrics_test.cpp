//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// archive_metrics_test.cpp
//
// Identification: test/replica/archive_metrics_test.cpp
//
// Phase 7 P1-3：归档指标 / RPO 最小闭环契约测试。
//
// 覆盖任务书五类验收：
//   1. 注册：`ArchiveCoordinator::RegisterMetrics()` 把 Status() 接成 MetricsRegistry 的
//      gauge/counter，9 个指标各只有一个样本行；重复注册幂等；`ReplicaApp::Start()`
//      在启动归档线程前完成注册（/metrics 从第一轮归档起可见）；
//   2. 成功前进：归档成功推进 `archive_last_snapshot_index` / `archive_last_wal_index` /
//      `archive_last_success_timestamp_seconds` / `archive_bytes_total` / `snapshot_count`，
//      幂等重跑不倒退、不重复计字节；
//   3. 失败计数：对象存储不可写时 `archive_failures_total` / `archive_retries_total`
//      按尝试次数增加，lag 采样继续推进（RPO 告警依据）；
//   4. lag 计算：用可控 fake clock 验证 `archive_lag_seconds = now − last_success_time`，
//      时钟回拨夹紧为 0；
//   5. Stop 后不更新：后台 worker Stop(flush) 之后指标冻结（lag 不再随墙钟增长、
//      RunOnce 被拒绝且计数不再变化）。
//
// 测试边界：与 archive_coordinator_test 同一"真实写路径"口径 —— 快照用真实
// `SnapshotStore`、WAL 用真实 `WalLog::TruncateBefore` 生产归档段，对象存储用
// `file://` LocalObjectStore（不 mock）。失败注入 = 用普通文件占住对象存储根目录。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "bustub_replica/archive_coordinator.h"
#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_archive_service.h"
#include "bustub_replica/replica_builder.h"
#include "gtest/gtest.h"
#include "replication/local_object_store.h"
#include "replication/metrics.h"
#include "replication/object_store.h"
#include "replication/snapshot_store.h"
#include "replication/tcp_transport.h"
#include "replication/wal_archive.h"
#include "replication/wal_log.h"
#include "replication/wal_record.h"
#include "replication/wal_timeline.h"

#include "../support/replica_test_env.h"

namespace bustub::replica {

namespace {

namespace fs = std::filesystem;

/** 本测试关注的 9 个指标名（与 docs/整合/40_P1实施计划.md P1-3 表格逐字一致）。 */
const std::vector<std::string> kArchiveMetrics = {
    "archive_last_snapshot_index",
    "archive_last_wal_index",
    "archive_lag_seconds",
    "archive_failures_total",
    "archive_retries_total",
    "archive_queue_depth",
    "archive_bytes_total",
    "archive_last_success_timestamp_seconds",
    "snapshot_count",
};

auto ProcessId() -> std::int64_t {
#if defined(_WIN32)
  return static_cast<std::int64_t>(::_getpid());
#else
  return static_cast<std::int64_t>(::getpid());
#endif
}

// 临时目录按进程隔离（同一二进制被并行/重复跑时不互相 remove_all）。
auto TempRoot() -> const fs::path & {
  static const auto root =
      fs::temp_directory_path() / ("bustub_replica_archive_metrics_test_p" + std::to_string(ProcessId()));
  return root;
}

auto TempDir(const std::string &name) -> std::string {
  const auto dir = TempRoot() / name;
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  fs::create_directories(dir, ignored);
  return dir.string();
}

auto PathJoin(const std::string &dir, const std::string &name) -> std::string {
  return (fs::path(dir) / name).string();
}

// 把绝对目录路径转成 file URI（Windows 盘符 → file:///C:/...；POSIX → file:///tmp/...）。
auto PathToFileUri(const std::string &path) -> std::string {
  const auto generic = fs::path(path).generic_string();
  if (generic.size() >= 2 && generic[1] == ':') {
    return "file:///" + generic;
  }
  return "file://" + generic;
}

auto MakeLocalStore(const std::string &root) -> std::unique_ptr<replication::ObjectStore> {
  std::string error;
  auto store = replication::MakeObjectStore(PathToFileUri(root), &error);
  EXPECT_NE(store, nullptr) << error;
  return store;
}

void WriteFile(const std::string &path, const std::string &content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
}

/** 轮询等待条件成立（避免固定 sleep 造成的 CI 抖动）。 */
template <typename Predicate>
auto WaitUntil(Predicate predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

//===----------------------------------------------------------------------===//
// 可控 epoch 毫秒时钟（P1-3 fake clock）
//===----------------------------------------------------------------------===//

/**
 * 可注入时钟：lag = now − last_success_time 的 `now` 完全由测试推进，不依赖墙钟。
 * 线程安全（coordinator 的 worker/Status 可能在不同线程调用 getter）。
 */
class FakeClock {
 public:
  explicit FakeClock(std::int64_t start_ms) : now_ms_(start_ms) {}

  auto NowMs() const -> std::int64_t { return now_ms_.load(std::memory_order_relaxed); }
  void AdvanceMs(std::int64_t delta_ms) { now_ms_.fetch_add(delta_ms, std::memory_order_relaxed); }
  void SetMs(std::int64_t value_ms) { now_ms_.store(value_ms, std::memory_order_relaxed); }

  /** 传给 `SetEpochMillisClockForTesting` 的可调用对象（借用本对象，活过 coordinator）。 */
  auto Function() -> std::function<std::int64_t()> {
    return [this]() { return NowMs(); };
  }

 private:
  std::atomic<std::int64_t> now_ms_;
};

/** 基准 fake epoch（毫秒）：2023-11-14T22:13:20Z，便于人工核对秒级指标。 */
constexpr std::int64_t kFakeEpochMs = 1'700'000'000'000;

//===----------------------------------------------------------------------===//
// Prometheus 文本解析助手
//===----------------------------------------------------------------------===//

/** 是否是 metric `name` 的样本行（`name value` 或 `name{...} value`；排除 `_sum`/`_count` 等前缀）。 */
auto IsSampleLine(const std::string &line, const std::string &name) -> bool {
  return line.rfind(name, 0) == 0 && line.size() > name.size() &&
         (line[name.size()] == ' ' || line[name.size()] == '{');
}

/** 某个 metric 的样本行数（应恰好 = 1）。 */
auto CountSamples(const std::string &rendered, const std::string &name) -> int {
  int count = 0;
  std::istringstream stream(rendered);
  std::string line;
  while (std::getline(stream, line)) {
    if (IsSampleLine(line, name)) {
      count++;
    }
  }
  return count;
}

/** 取某个样本行的数值；不存在/解析失败 → false。 */
auto FindMetricValue(const std::string &rendered, const std::string &name, double *value) -> bool {
  std::istringstream stream(rendered);
  std::string line;
  while (std::getline(stream, line)) {
    if (!IsSampleLine(line, name)) {
      continue;
    }
    auto rest = line.substr(name.size());
    if (!rest.empty() && rest.front() == '{') {
      const auto brace_end = rest.find('}');
      if (brace_end == std::string::npos) {
        return false;
      }
      rest = rest.substr(brace_end + 1);
    }
    std::size_t consumed = 0;
    try {
      *value = std::stod(rest, &consumed);
    } catch (...) {
      return false;
    }
    return consumed > 0;
  }
  return false;
}

/** 断言辅助：取指标值（找不到直接失败）。 */
auto MetricValue(const std::string &rendered, const std::string &name) -> double {
  double value = 0.0;
  EXPECT_TRUE(FindMetricValue(rendered, name, &value)) << "metric not found: " << name << "\n" << rendered;
  return value;
}

//===----------------------------------------------------------------------===//
// 快照 / WAL 样本（真实写路径，与 archive_coordinator_test 同口径）
//===----------------------------------------------------------------------===//

/** 用真实 SnapshotStore 写两代完整快照（5、9），再放一个"半截代" snap-7（只有 MANIFEST）。 */
auto BuildSnapshotFixture(const std::string &name) -> std::string {
  const auto case_dir = TempDir(name);
  const auto snapshot_dir = PathJoin(case_dir, "snap");
  std::error_code ignored;
  fs::create_directories(snapshot_dir, ignored);

  replication::SnapshotStore store(snapshot_dir);
  const std::vector<char> state5 = {'s', 't', 'a', 't', 'e', '-', '5'};
  const std::vector<char> state9 = {'s', 't', 'a', 't', 'e', '-', '9', '!', '!'};
  std::string error;
  EXPECT_TRUE(store.Save(5, 2, state5, &error)) << error;
  EXPECT_TRUE(store.Save(9, 3, state9, &error)) << error;

  // 半截代：只有 MANIFEST、缺 state.bin —— 不是完整代，指标 snapshot_count 不应计入。
  const auto broken_dir = PathJoin(snapshot_dir, "snap-7");
  fs::create_directories(broken_dir, ignored);
  WriteFile(PathJoin(broken_dir, "MANIFEST"),
            "version=2\nlast_index=7\nlast_term=2\nstate_bytes=1\nstate_crc=00000000\n");
  return snapshot_dir;
}

/** 再写一代完整快照（用于"归档成功后出现新代 → 失败注入"场景）。 */
void WriteSnapshotGeneration(const std::string &snapshot_dir, int index, int term) {
  replication::SnapshotStore store(snapshot_dir);
  const std::vector<char> state = {'s', 't', 'a', 't', 'e', '-', static_cast<char>('0' + index % 10)};
  std::string error;
  EXPECT_TRUE(store.Save(index, term, state, &error)) << error;
}

auto PayloadFor(int index) -> std::string { return "payload-" + std::to_string(index); }

auto TermFor(int index) -> int { return 1 + (index - 1) / 3; }

auto LsnFor(int index) -> lsn_t { return static_cast<lsn_t>(100 + index); }

auto MakeEntry(int index) -> replication::WalEntry {
  replication::WalEntry entry;
  entry.term = TermFor(index);
  entry.lsn = LsnFor(index);
  entry.payload = PayloadFor(index);
  return entry;
}

auto MakeEntries(int count) -> std::vector<replication::WalEntry> {
  std::vector<replication::WalEntry> entries;
  entries.reserve(static_cast<std::size_t>(count));
  for (int index = 1; index <= count; index++) {
    entries.push_back(MakeEntry(index));
  }
  return entries;
}

struct WalFixture {
  std::string wal_dir;
  std::string archive_dir;
};

/**
 * 用真实 `WalLog` 写 `count` 条记录（每段 `per_segment` 条），再 `TruncateBefore`
 * 把"整段都 <= truncate_index 的非活动段"复制到 `archive_dir`（生产归档路径）。
 * `count=5, per_segment=2, truncate_index=4` → 归档段 wal-1(1-2) / wal-3(3-4)，last=4。
 */
auto BuildWalFixture(const std::string &name, int count, std::size_t per_segment, int truncate_index) -> WalFixture {
  WalFixture fixture;
  const auto case_dir = TempDir(name);
  fixture.wal_dir = PathJoin(case_dir, "wal");
  fixture.archive_dir = PathJoin(case_dir, "archive");
  std::error_code ignored;
  fs::create_directories(fixture.archive_dir, ignored);

  replication::WalLog log{fixture.wal_dir};
  log.SetSegmentLimits(0, per_segment);
  log.SetArchiveDir(fixture.archive_dir);
  std::string error;
  EXPECT_TRUE(log.Open(&error)) << error;
  EXPECT_TRUE(log.AppendBatch(MakeEntries(count), &error)) << error;
  EXPECT_TRUE(log.TruncateBefore(truncate_index, &error)) << error;
  return fixture;
}

//===----------------------------------------------------------------------===//
// 协调器夹具（store → service → coordinator；借用以声明顺序保证生命周期）
//===----------------------------------------------------------------------===//

auto MakeArchiveOptions(const std::string &snapshot_dir, const std::string &wal_archive_dir) -> ReplicaArchiveOptions {
  ReplicaArchiveOptions options;
  options.snapshot_dir = snapshot_dir;
  options.wal_archive_dir = wal_archive_dir;
  options.verify_remote = true;
  return options;
}

auto MakeCoordinatorOptions(const std::string &data_dir, int interval_ms) -> ArchiveCoordinatorOptions {
  ArchiveCoordinatorOptions options;
  options.data_dir = data_dir;
  options.interval_ms = interval_ms;
  options.max_queue = 16;
  options.max_retries = 3;
  options.retry_backoff_ms = 0;
  return options;
}

//===----------------------------------------------------------------------===//
// 1. 注册：9 个指标 + 幂等 + 初始值
//===----------------------------------------------------------------------===//

TEST(ArchiveMetricsTest, RegistersAllArchiveMetricsWithInitialValuesAndIsIdempotent) {
  const auto case_dir = TempDir("register");
  const auto snapshot_dir = PathJoin(case_dir, "snap");
  std::error_code ignored;
  fs::create_directories(snapshot_dir, ignored);

  auto store = MakeLocalStore(PathJoin(case_dir, "object-store"));
  ASSERT_NE(store, nullptr);
  ReplicaArchiveService service(MakeArchiveOptions(snapshot_dir, ""), store.get());
  ArchiveCoordinator coordinator(MakeCoordinatorOptions(PathJoin(case_dir, "state"), 60000), &service);

  replication::MetricsRegistry registry;
  coordinator.RegisterMetrics(&registry);
  coordinator.RegisterMetrics(&registry);  // 幂等：同一 metric 只能有一个样本行
  coordinator.RegisterMetrics(nullptr);    // nullptr = no-op（生产路径的防御分支）

  const auto rendered = registry.Render();
  for (const auto &name : kArchiveMetrics) {
    EXPECT_EQ(CountSamples(rendered, name), 1) << "metric registered more than once: " << name << "\n" << rendered;
  }
  EXPECT_NE(rendered.find("# TYPE archive_last_snapshot_index gauge"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_last_wal_index gauge"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_lag_seconds gauge"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_failures_total counter"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_retries_total counter"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_queue_depth gauge"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_bytes_total counter"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_last_success_timestamp_seconds gauge"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE snapshot_count gauge"), std::string::npos) << rendered;

  // 未归档过：所有"位置/时间/字节/失败"类指标都是 0（不假装成功）。
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_snapshot_index"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_wal_index"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_lag_seconds"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_failures_total"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_retries_total"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_queue_depth"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_bytes_total"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_success_timestamp_seconds"), 0.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "snapshot_count"), 0.0);

  coordinator.Stop(true);
}

//===----------------------------------------------------------------------===//
// 2. 成功前进：index / 时间戳 / 字节 / snapshot_count，幂等重跑不重复计字节
//===----------------------------------------------------------------------===//

TEST(ArchiveMetricsTest, SuccessfulArchiveAdvancesIndicesBytesAndTimestamp) {
  const auto case_dir = TempDir("advance");
  const auto snapshot_dir = BuildSnapshotFixture("advance-snapshot");
  const auto wal = BuildWalFixture("advance-wal", 5, 2, 4);
  auto store = MakeLocalStore(PathJoin(case_dir, "object-store"));
  ASSERT_NE(store, nullptr);

  FakeClock clock(kFakeEpochMs);
  replication::MetricsRegistry registry;
  {
    ReplicaArchiveService service(MakeArchiveOptions(snapshot_dir, wal.archive_dir), store.get());
    ArchiveCoordinator coordinator(MakeCoordinatorOptions(PathJoin(case_dir, "state"), 60000), &service);
    coordinator.SetEpochMillisClockForTesting(clock.Function());
    coordinator.RegisterMetrics(&registry);

    std::string error;
    ASSERT_TRUE(coordinator.RunOnce(&error)) << error;

    // Status() 与指标同源（Status 是接线前的事实来源）。
    const auto status = coordinator.Status();
    EXPECT_EQ(status.last_snapshot_index, 9);
    EXPECT_EQ(status.last_wal_index, 4);
    EXPECT_EQ(status.snapshot_count, 2) << "半截代 snap-7 不应计入";
    EXPECT_EQ(status.last_success_at, kFakeEpochMs);
    EXPECT_DOUBLE_EQ(status.lag_seconds, 0.0);

    auto rendered = registry.Render();
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_snapshot_index"), 9.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_wal_index"), 4.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "snapshot_count"), 2.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_success_timestamp_seconds"),
                     static_cast<double>(kFakeEpochMs) / 1000.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_lag_seconds"), 0.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_failures_total"), 0.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_retries_total"), 0.0);
    const auto bytes_after_first = MetricValue(rendered, "archive_bytes_total");
    EXPECT_GT(bytes_after_first, 0.0) << "成功上传必须累计 archive_bytes_total";
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_queue_depth"), 0.0);

    // 幂等重跑：内容不再前进、字节不重复累计；lag 用 fake clock 重新采样。
    clock.AdvanceMs(2500);
    ASSERT_TRUE(coordinator.RunOnce(&error)) << error;
    rendered = registry.Render();
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_snapshot_index"), 9.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_wal_index"), 4.0);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_bytes_total"), bytes_after_first);
    EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_lag_seconds"), 2.5)
        << "lag = now − last_success_time（fake clock 推进 2.5s）";

    coordinator.Stop(true);
    // Stop 后 RunOnce 被拒绝（一次性生命周期），且不产生新的计数。
    EXPECT_FALSE(coordinator.RunOnce(&error));
    EXPECT_NE(error.find("Stop"), std::string::npos) << error;
    EXPECT_EQ(registry.Render(), rendered);
  }
}

//===----------------------------------------------------------------------===//
// 3. 失败计数：failures / retries 增加，lag 采样继续增长
//===----------------------------------------------------------------------===//

TEST(ArchiveMetricsTest, FailuresAndRetriesAreCountedAndLagKeepsGrowing) {
  const auto case_dir = TempDir("failure");
  const auto snapshot_dir = BuildSnapshotFixture("failure-snapshot");
  const auto object_root = PathJoin(case_dir, "blocked-object-store");
  auto store = MakeLocalStore(object_root);
  ASSERT_NE(store, nullptr);

  FakeClock clock(kFakeEpochMs);
  ReplicaArchiveService service(MakeArchiveOptions(snapshot_dir, ""), store.get());
  auto coordinator_options = MakeCoordinatorOptions(PathJoin(case_dir, "state"), 60000);
  coordinator_options.max_retries = 3;  // 1 次尝试 + 2 次重试
  ArchiveCoordinator coordinator(coordinator_options, &service);
  coordinator.SetEpochMillisClockForTesting(clock.Function());

  replication::MetricsRegistry registry;
  coordinator.RegisterMetrics(&registry);

  // 先成功归档一轮，建立 last_success_time 基线。
  std::string error;
  ASSERT_TRUE(coordinator.RunOnce(&error)) << error;
  ASSERT_EQ(coordinator.Status().last_snapshot_index, 9);
  const auto bytes_after_success = MetricValue(registry.Render(), "archive_bytes_total");
  ASSERT_GT(bytes_after_success, 0.0);

  // 失败注入：用普通文件占住对象存储根目录 + 写入新的一代快照 → 下一次归档稳定失败。
  std::error_code ignored;
  fs::remove_all(object_root, ignored);
  WriteFile(object_root, "not a directory");
  WriteSnapshotGeneration(snapshot_dir, 12, 2);
  clock.AdvanceMs(30000);

  EXPECT_FALSE(coordinator.RunOnce(&error));
  EXPECT_FALSE(error.empty());

  const auto status = coordinator.Status();
  EXPECT_EQ(status.failures, 1U);
  EXPECT_EQ(status.retries, 2U);
  EXPECT_DOUBLE_EQ(status.lag_seconds, 30.0) << "断网期间 lag 必须随失败采样继续增长";
  EXPECT_EQ(status.last_snapshot_index, 9) << "失败不得推进 last_snapshot_index";
  // SnapshotStore 默认 keep_generations=2：Save(12) 发布新代时清理了 snap-5，
  // 因此本地完整代 = {9, 12}（与远端归档成功与否无关）。
  EXPECT_EQ(status.snapshot_count, 2);

  const auto rendered = registry.Render();
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_failures_total"), 1.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_retries_total"), 2.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_lag_seconds"), 30.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_snapshot_index"), 9.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "snapshot_count"), 2.0);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_bytes_total"), bytes_after_success);
  EXPECT_DOUBLE_EQ(MetricValue(rendered, "archive_last_success_timestamp_seconds"),
                   static_cast<double>(kFakeEpochMs) / 1000.0)
      << "失败不得刷新成功时间戳";

  // 恢复对象存储后重试成功：failures/retries 是单调计数器，成功不清零；last_* 前进。
  fs::remove(object_root, ignored);
  fs::create_directories(object_root, ignored);
  ASSERT_TRUE(coordinator.RunOnce(&error)) << error;
  const auto recovered = registry.Render();
  EXPECT_DOUBLE_EQ(MetricValue(recovered, "archive_last_snapshot_index"), 12.0);
  EXPECT_DOUBLE_EQ(MetricValue(recovered, "archive_failures_total"), 1.0);
  EXPECT_DOUBLE_EQ(MetricValue(recovered, "archive_retries_total"), 2.0);
  EXPECT_GT(MetricValue(recovered, "archive_bytes_total"), bytes_after_success);

  coordinator.Stop(true);
}

//===----------------------------------------------------------------------===//
// 4. Stop 后不更新：后台 worker 停止后指标冻结（lag 不随墙钟增长）
//===----------------------------------------------------------------------===//

TEST(ArchiveMetricsTest, BackgroundWorkerStopsUpdatingMetricsAfterStop) {
  const auto case_dir = TempDir("stop-freeze");
  const auto snapshot_dir = BuildSnapshotFixture("stop-freeze-snapshot");
  auto store = MakeLocalStore(PathJoin(case_dir, "object-store"));
  ASSERT_NE(store, nullptr);

  FakeClock clock(kFakeEpochMs);
  ReplicaArchiveService service(MakeArchiveOptions(snapshot_dir, ""), store.get());
  ArchiveCoordinator coordinator(MakeCoordinatorOptions(PathJoin(case_dir, "state"), 60000), &service);
  coordinator.SetEpochMillisClockForTesting(clock.Function());

  replication::MetricsRegistry registry;
  coordinator.RegisterMetrics(&registry);

  std::string error;
  ASSERT_TRUE(coordinator.Start(&error)) << error;
  ASSERT_TRUE(WaitUntil([&coordinator] { return coordinator.Status().last_snapshot_index == 9; }, 5000))
      << coordinator.Status().last_error;

  // Stop(flush) 的最后一轮扫描在返回前完成 → 之后 worker 已 join。
  clock.AdvanceMs(7000);
  coordinator.Stop(true);
  EXPECT_FALSE(coordinator.Running());
  const auto after_stop = registry.Render();
  EXPECT_DOUBLE_EQ(MetricValue(after_stop, "archive_lag_seconds"), 7.0) << "Stop 前最后一轮扫描按 fake clock 采样 lag";
  const auto last_success = MetricValue(after_stop, "archive_last_success_timestamp_seconds");
  const auto failures = MetricValue(after_stop, "archive_failures_total");
  const auto bytes = MetricValue(after_stop, "archive_bytes_total");

  // 把 fake clock 推进很久 + 给"泄漏线程"留出窗口：指标必须逐字节不变。
  clock.AdvanceMs(3600000);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  const auto after_wait = registry.Render();
  EXPECT_EQ(after_wait, after_stop) << "Stop 后指标不得再更新：\n" << after_wait << "\n--- before ---\n" << after_stop;
  EXPECT_DOUBLE_EQ(MetricValue(after_wait, "archive_lag_seconds"), 7.0);
  EXPECT_DOUBLE_EQ(MetricValue(after_wait, "archive_last_success_timestamp_seconds"), last_success);
  EXPECT_DOUBLE_EQ(MetricValue(after_wait, "archive_failures_total"), failures);
  EXPECT_DOUBLE_EQ(MetricValue(after_wait, "archive_bytes_total"), bytes);

  // 一次性生命周期：Stop 后 RunOnce 被拒绝，不会产生新的归档动作/计数。
  EXPECT_FALSE(coordinator.RunOnce(&error));
  EXPECT_NE(error.find("Stop"), std::string::npos) << error;
  EXPECT_EQ(registry.Render(), after_stop);
}

//===----------------------------------------------------------------------===//
// 5. ReplicaApp 启动时注册：Start 之前不可见，Start 后每个指标恰好一行
//===----------------------------------------------------------------------===//

TEST(ArchiveMetricsTest, ReplicaAppStartRegistersArchiveMetricsExactlyOnce) {
  const int port = [] {
    for (int candidate = 29100; candidate < 29140; candidate++) {
      replication::ReplicaServer probe{0, candidate};
      if (probe.Start()) {
        return candidate;
      }
    }
    return -1;
  }();
  ASSERT_GT(port, 0);

  const auto root = TempDir("app-register");
  const auto snapshot_dir = PathJoin(root, "snap");
  const auto data_dir = PathJoin(root, "raft");
  std::error_code ignored;
  fs::create_directories(snapshot_dir, ignored);
  fs::create_directories(data_dir, ignored);

  test::ReplicaTestEnv env{0, port};
  env.Config().object_store_uri = PathToFileUri(PathJoin(root, "object-store"));
  env.Config().snapshot_dir = snapshot_dir;
  env.Config().data_dir = data_dir;
  ASSERT_TRUE(env.Build()) << env.Error();
  ASSERT_TRUE(env.App().HasCoordinator()) << "object_store_uri + 本地目录应创建归档调度器";

  auto *metrics = env.App().Metrics();
  ASSERT_NE(metrics, nullptr);
  const auto before_start = metrics->Render();
  for (const auto &name : kArchiveMetrics) {
    EXPECT_EQ(CountSamples(before_start, name), 0) << "Start 之前不应注册归档指标: " << name;
  }

  std::string error;
  ASSERT_TRUE(env.App().Start(&error)) << error;
  ASSERT_EQ(env.App().State(), ReplicaAppState::kRunning);

  // /metrics 的同一个 registry：9 个指标各恰好一行（与 server.SetMetrics 的内部路径不冲突）。
  const auto rendered = metrics->Render();
  for (const auto &name : kArchiveMetrics) {
    EXPECT_EQ(CountSamples(rendered, name), 1) << "metric registered more than once: " << name << "\n" << rendered;
  }
  EXPECT_NE(rendered.find("# TYPE archive_failures_total counter"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("# TYPE archive_lag_seconds gauge"), std::string::npos) << rendered;

  env.App().Stop();
  EXPECT_EQ(env.App().State(), ReplicaAppState::kStopped);
  // 注意：App Stop 后 server 已 reset，registry 里的 server getter 不可再 Render
  // （replica_app.h 的 Metrics() 契约）；归档指标自身的冻结性由上面的 coordinator 用例覆盖。
}

}  // namespace

}  // namespace bustub::replica
