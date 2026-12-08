//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// archive_coordinator_test.cpp
//
// Identification: test/replica/archive_coordinator_test.cpp
//
// Phase 7 P1：ArchiveCoordinator（后台单线程归档调度器）契约测试。
//
// 覆盖五类验收（与 P1 任务书对齐）：
//   1. 周期归档：按 interval_ms 扫描 SnapshotStore 完整代 + WAL 归档段并上传对象存储
//      （半截代不上传；周期持续工作）；
//   2. 失败重试：对象存储不可写时按次数重试 + 指数退避，状态记录 last_error / retries，
//      恢复后重试成功（不阻塞数据面）；
//   3. 状态持久化 / 重启续传：archive_state.json 落盘 last_snapshot_index / last_wal_index /
//      last_error / updated_at；新实例从同一 data_dir 恢复后跳过已归档内容，只续传新增代；
//   4. Stop(flush)：排队项 + 最后一轮扫描在 Stop 返回前完成，状态文件落盘；
//   5. 无对象存储时禁用：Enabled()==false、Start()/Enqueue*/RunOnce 全部拒绝、不产生状态文件。
//
// 额外覆盖：RunOnce（CLI `--archive-now` 的同步路径）幂等；未启动时入队拒绝。
//
// 测试边界：全部目录在临时目录下按进程隔离；快照用真实 `SnapshotStore` 写、WAL 用真实
// `WalLog` + `TruncateBefore` 生产归档段（与 replica_archive_service_test 同一"真实写路径"
// 口径），对象存储用 `file://` LocalObjectStore，不做 mock。失败注入 = 用普通文件占住
// 对象存储根目录（LocalObjectStore 无法在其下建目录 → 上传稳定失败），恢复后重试成功。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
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
#include "bustub_replica/replica_archive_service.h"
#include "gtest/gtest.h"
#include "replication/local_object_store.h"
#include "replication/object_store.h"
#include "replication/snapshot_store.h"
#include "replication/wal_archive.h"
#include "replication/wal_log.h"
#include "replication/wal_record.h"
#include "replication/wal_timeline.h"

namespace bustub::replica {

namespace {

namespace fs = std::filesystem;

auto ProcessId() -> unsigned long {
#if defined(_WIN32)
  return static_cast<unsigned long>(::_getpid());
#else
  return static_cast<unsigned long>(::getpid());
#endif
}

// 临时目录按进程隔离：同一二进制在 CI 里被并行/重复跑时避免互相 remove_all。
auto TempRoot() -> const fs::path & {
  static const auto root =
      fs::temp_directory_path() / ("bustub_replica_archive_coordinator_test_p" + std::to_string(ProcessId()));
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

auto ReadAllText(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

void WriteFile(const std::string &path, const std::string &content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
}

/** 把绝对目录路径转成 file URI（Windows 盘符 → file:///C:/...；POSIX → file:///tmp/...）。 */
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

/** 轮询等待条件成立（避免死等固定时长导致 CI 抖动/挂起）。 */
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
// 快照 / WAL 样本（真实写路径，与 replica_archive_service_test 同口径）
//===----------------------------------------------------------------------===//

struct SnapshotFixture {
  std::string snapshot_dir;
  std::vector<char> state5;
  std::vector<char> state9;
};

/** 用真实 SnapshotStore 写两代（5、9），再放一个"半截代" snap-7（只有 MANIFEST）。 */
auto BuildSnapshotFixture(const std::string &name) -> SnapshotFixture {
  SnapshotFixture fixture;
  const auto case_dir = TempDir(name);
  fixture.snapshot_dir = PathJoin(case_dir, "snap");
  std::error_code ignored;
  fs::create_directories(fixture.snapshot_dir, ignored);

  replication::SnapshotStore store(fixture.snapshot_dir);
  fixture.state5 = {'s', 't', 'a', 't', 'e', '-', '5'};
  fixture.state9 = {'s', 't', 'a', 't', 'e', '-', '9', '!', '!'};
  std::string error;
  if (!store.Save(5, 2, fixture.state5, &error)) {
    ADD_FAILURE() << "SnapshotStore::Save(5) failed: " << error;
  }
  if (!store.Save(9, 3, fixture.state9, &error)) {
    ADD_FAILURE() << "SnapshotStore::Save(9) failed: " << error;
  }

  // 半截代：只有 MANIFEST、缺 state.bin —— 不是"完整代"，调度器必须跳过。
  const auto broken_dir = PathJoin(fixture.snapshot_dir, "snap-7");
  fs::create_directories(broken_dir, ignored);
  WriteFile(PathJoin(broken_dir, "MANIFEST"),
            "version=2\nlast_index=7\nlast_term=2\nstate_bytes=1\nstate_crc=00000000\n");
  return fixture;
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
  if (!log.Open(&error)) {
    ADD_FAILURE() << "WalLog::Open failed: " << error;
    return fixture;
  }
  if (!log.AppendBatch(MakeEntries(count), &error)) {
    ADD_FAILURE() << "WalLog::AppendBatch failed: " << error;
    return fixture;
  }
  if (!log.TruncateBefore(truncate_index, &error)) {
    ADD_FAILURE() << "WalLog::TruncateBefore failed: " << error;
    return fixture;
  }
  return fixture;
}

//===----------------------------------------------------------------------===//
// 协调器夹具：store → service → coordinator（声明/构造顺序 = 借用生命周期顺序）
//===----------------------------------------------------------------------===//

struct CoordinatorFixture {
  std::unique_ptr<replication::ObjectStore> store;
  std::unique_ptr<ReplicaArchiveService> service;
  std::unique_ptr<ArchiveCoordinator> coordinator;
};

auto MakeOptions(const std::string &snapshot_dir, const std::string &wal_archive_dir, const std::string &prefix)
    -> ReplicaArchiveOptions {
  ReplicaArchiveOptions options;
  options.snapshot_dir = snapshot_dir;
  options.wal_archive_dir = wal_archive_dir;
  options.archive_prefix = prefix;
  options.verify_remote = true;
  return options;
}

auto MakeCoordinatorOptions(const std::string &data_dir, int interval_ms) -> ArchiveCoordinatorOptions {
  ArchiveCoordinatorOptions options;
  options.data_dir = data_dir;
  options.interval_ms = interval_ms;
  options.max_queue = 16;
  options.max_retries = 2;
  options.retry_backoff_ms = 10;
  return options;
}

auto MakeCoordinator(const std::string &object_root, ReplicaArchiveOptions archive_options,
                     ArchiveCoordinatorOptions coordinator_options) -> CoordinatorFixture {
  CoordinatorFixture fixture;
  fixture.store = MakeLocalStore(object_root);
  if (fixture.store == nullptr) {
    return fixture;
  }
  fixture.service = std::make_unique<ReplicaArchiveService>(std::move(archive_options), fixture.store.get());
  fixture.coordinator =
      std::make_unique<ArchiveCoordinator>(std::move(coordinator_options), fixture.service.get());
  return fixture;
}

//===----------------------------------------------------------------------===//
// 5. 无对象存储时禁用（先写，作为后续用例的前提）
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, DisabledWithoutObjectStoreNeverStarts) {
  const auto data_dir = TempDir("disabled-data");
  auto options = ArchiveCoordinatorOptions{};
  options.data_dir = data_dir;
  options.interval_ms = 50;

  ReplicaArchiveService no_store_service(MakeOptions("", "", ""), nullptr);
  ArchiveCoordinator null_service(options, nullptr);
  ArchiveCoordinator null_store(options, &no_store_service);

  for (ArchiveCoordinator *coordinator : {&null_service, &null_store}) {
    EXPECT_FALSE(coordinator->Enabled());
    EXPECT_FALSE(coordinator->Running());
    EXPECT_STREQ(coordinator->StateName(), "DISABLED");

    auto status = coordinator->Status();
    EXPECT_FALSE(status.enabled);
    EXPECT_FALSE(status.running);
    EXPECT_EQ(status.state, "DISABLED");

    std::string error;
    EXPECT_FALSE(coordinator->Start(&error));
    EXPECT_NE(error.find("disabled"), std::string::npos) << error;
    EXPECT_FALSE(coordinator->Running());
    EXPECT_FALSE(coordinator->EnqueueSnapshot(1));
    EXPECT_FALSE(coordinator->EnqueueWal(1));
    EXPECT_FALSE(coordinator->RunOnce(&error));
    EXPECT_NE(error.find("disabled"), std::string::npos) << error;

    coordinator->Stop(true);  // 未启动时安全
    EXPECT_EQ(coordinator->Status().queue_depth, 0);
  }

  // 禁用状态不产生状态文件（不假装归档成功）。
  EXPECT_FALSE(fs::exists(PathJoin(data_dir, "archive_state.json")));
}

//===----------------------------------------------------------------------===//
// 1. 周期归档：快照完整代 + WAL 归档段
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, PeriodicallyArchivesSnapshotsAndWal) {
  const auto snapshot = BuildSnapshotFixture("periodic-snapshot");
  const auto wal = BuildWalFixture("periodic-wal", 5, 2, 4);  // 归档段：wal-1（1-2）/ wal-3（3-4）
  const auto case_dir = TempDir("periodic");
  const auto object_root = PathJoin(case_dir, "object-store");

  auto fixture = MakeCoordinator(object_root, MakeOptions(snapshot.snapshot_dir, wal.archive_dir, "cluster/node-0"),
                                 MakeCoordinatorOptions(PathJoin(case_dir, "state"), 50));
  ASSERT_NE(fixture.coordinator, nullptr);
  ASSERT_TRUE(fixture.coordinator->Enabled());
  EXPECT_STREQ(fixture.coordinator->StateName(), "NEW");

  std::string error;
  ASSERT_TRUE(fixture.coordinator->Start(&error)) << error;
  EXPECT_TRUE(fixture.coordinator->Running());
  EXPECT_STREQ(fixture.coordinator->StateName(), "RUNNING");

  // 周期扫描自动归档：等两代快照 + WAL manifest 都推进到位。
  const bool archived = WaitUntil(
      [&fixture] {
        const auto status = fixture.coordinator->Status();
        return status.last_snapshot_index == 9 && status.last_wal_index == 4;
      },
      5000);
  ASSERT_TRUE(archived) << "periodic archiving did not converge: "
                        << fixture.coordinator->Status().last_error;
  auto status = fixture.coordinator->Status();
  EXPECT_GE(status.cycles, 1U);
  EXPECT_GE(status.snapshot_archives, 1U);
  EXPECT_GE(status.wal_archives, 1U);
  EXPECT_TRUE(status.last_error.empty()) << status.last_error;

  // 远端清单：两代快照 + WAL manifest；半截代 snap-7 从未上传。
  ReplicaArchiveInventory inventory;
  ASSERT_TRUE(fixture.service->List(&inventory, &error)) << error;
  ASSERT_EQ(inventory.snapshots.size(), 2U) << "只应归档完整代（snap-7 是半截代）";
  EXPECT_EQ(inventory.snapshots[0].index, 5);
  EXPECT_EQ(inventory.snapshots[1].index, 9);
  EXPECT_TRUE(inventory.wal_manifest_exists);
  ASSERT_EQ(inventory.wal.segments.size(), 2U);
  EXPECT_EQ(inventory.wal.first_index, 1);
  EXPECT_EQ(inventory.wal.last_index, 4);
  bool broken_exists = true;
  ASSERT_TRUE(fixture.store->Exists("cluster/node-0/snapshots/snap-7/MANIFEST", &broken_exists, &error)) << error;
  EXPECT_FALSE(broken_exists);

  fixture.coordinator->Stop(true);
  EXPECT_FALSE(fixture.coordinator->Running());
  EXPECT_STREQ(fixture.coordinator->StateName(), "STOPPED");
  // 状态文件落盘（last_* + updated_at）。
  const auto state_text = ReadAllText(fixture.coordinator->StatePath());
  EXPECT_NE(state_text.find("\"last_snapshot_index\": 9"), std::string::npos) << state_text;
  EXPECT_NE(state_text.find("\"last_wal_index\": 4"), std::string::npos) << state_text;
  EXPECT_NE(state_text.find("\"updated_at\""), std::string::npos) << state_text;
}

//===----------------------------------------------------------------------===//
// 2. 失败重试：退避 + 状态记录 + 恢复后成功
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, FailureRetriesWithBackoffThenRecovers) {
  const auto snapshot = BuildSnapshotFixture("retry-snapshot");
  const auto case_dir = TempDir("retry");
  const auto blocked_root = PathJoin(case_dir, "blocked-object-store");
  // 失败注入：用普通文件占住对象存储根目录 → LocalObjectStore 无法在其下建 staging 目录，
  // 上传稳定失败（不依赖权限/平台差异）。
  WriteFile(blocked_root, "not a directory");

  auto store = MakeLocalStore(blocked_root);
  ASSERT_NE(store, nullptr);
  ReplicaArchiveService service(MakeOptions(snapshot.snapshot_dir, "", ""), store.get());

  ArchiveCoordinatorOptions coordinator_options;
  coordinator_options.data_dir = PathJoin(case_dir, "state");
  coordinator_options.interval_ms = 60000;  // 只靠启动首扫 + 显式入队，避免周期干扰
  coordinator_options.max_retries = 3;
  coordinator_options.retry_backoff_ms = 10;
  ArchiveCoordinator coordinator(coordinator_options, &service);

  std::string error;
  ASSERT_TRUE(coordinator.Start(&error)) << error;
  // 启动首扫 → 3 次尝试（1 + 2 次重试）全部失败。
  ASSERT_TRUE(WaitUntil(
      [&coordinator] {
        const auto status = coordinator.Status();
        return status.failures >= 1 && status.retries >= 2;
      },
      5000))
      << "failure/retry counters did not increase";
  auto status = coordinator.Status();
  EXPECT_EQ(status.last_snapshot_index, 0);
  EXPECT_EQ(status.snapshot_archives, 0U);
  EXPECT_FALSE(status.last_error.empty());
  EXPECT_NE(status.last_error.find("io error"), std::string::npos) << status.last_error;

  // 恢复对象存储（普通文件 → 目录），显式入队触发重试成功的闭环。
  // 注意：一次快照归档会覆盖"全部完整代"（5 与 9），因此 last_snapshot_index 会推进到 9。
  std::error_code ignored;
  fs::remove(blocked_root, ignored);
  fs::create_directories(blocked_root, ignored);
  ASSERT_TRUE(coordinator.EnqueueSnapshot(5));
  ASSERT_TRUE(WaitUntil([&coordinator] { return coordinator.Status().last_snapshot_index >= 5; }, 5000))
      << "retry did not recover after object store became writable: " << coordinator.Status().last_error;

  status = coordinator.Status();
  EXPECT_GE(status.snapshot_archives, 1U);
  EXPECT_TRUE(status.last_error.empty()) << status.last_error;
  bool exists = false;
  ASSERT_TRUE(store->Exists("snapshots/snap-5/ARCHIVE_META", &exists, &error)) << error;
  EXPECT_TRUE(exists);

  coordinator.Stop(true);
}

//===----------------------------------------------------------------------===//
// 3. 状态持久化 / 重启续传
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, StatePersistsAcrossRestartAndResumes) {
  const auto case_dir = TempDir("restart");
  auto snapshot = BuildSnapshotFixture("restart-snapshot");
  auto wal = BuildWalFixture("restart-wal", 5, 2, 4);
  const auto object_root = PathJoin(case_dir, "object-store");
  const auto state_dir = PathJoin(case_dir, "state");
  const auto archive_options = MakeOptions(snapshot.snapshot_dir, wal.archive_dir, "node-0");

  // 第一轮：完整归档两代快照 + WAL，Stop(flush) 落盘状态。
  {
    auto first = MakeCoordinator(object_root, archive_options, MakeCoordinatorOptions(state_dir, 50));
    ASSERT_NE(first.coordinator, nullptr);
    std::string error;
    ASSERT_TRUE(first.coordinator->Start(&error)) << error;
    ASSERT_TRUE(WaitUntil(
        [&first] {
          const auto status = first.coordinator->Status();
          return status.last_snapshot_index == 9 && status.last_wal_index == 4;
        },
        5000))
        << first.coordinator->Status().last_error;
    first.coordinator->Stop(true);
    EXPECT_FALSE(first.coordinator->Running());
  }

  const auto state_path = PathJoin(state_dir, "archive_state.json");
  ASSERT_TRUE(fs::exists(state_path)) << state_path;
  const auto state_text = ReadAllText(state_path);
  EXPECT_NE(state_text.find("\"last_snapshot_index\": 9"), std::string::npos) << state_text;
  EXPECT_NE(state_text.find("\"last_wal_index\": 4"), std::string::npos) << state_text;
  EXPECT_NE(state_text.find("\"last_error\": \"\""), std::string::npos) << state_text;
  EXPECT_NE(state_text.find("\"updated_at\""), std::string::npos) << state_text;

  // 第二轮：同一 data_dir 重新启动 → 从状态续传，已归档内容不重复上传。
  auto second = MakeCoordinator(object_root, archive_options, MakeCoordinatorOptions(state_dir, 50));
  ASSERT_NE(second.coordinator, nullptr);
  std::string error;
  ASSERT_TRUE(second.coordinator->Start(&error)) << error;
  EXPECT_EQ(second.coordinator->Status().last_snapshot_index, 9) << "重启后应立刻从 archive_state.json 续传";
  EXPECT_EQ(second.coordinator->Status().last_wal_index, 4);
  ASSERT_TRUE(WaitUntil([&second] { return second.coordinator->Status().skipped >= 1; }, 5000));
  auto status = second.coordinator->Status();
  EXPECT_EQ(status.last_snapshot_index, 9);
  EXPECT_EQ(status.last_wal_index, 4);
  EXPECT_EQ(status.snapshot_archives, 0U) << "已归档的完整代不应重复上传";
  EXPECT_EQ(status.wal_archives, 0U) << "已归档的 WAL 不应重复上传";
  EXPECT_TRUE(status.last_error.empty()) << status.last_error;
  ReplicaArchiveInventory inventory;
  ASSERT_TRUE(second.service->List(&inventory, &error)) << error;
  EXPECT_EQ(inventory.snapshots.size(), 2U);

  // 运行中新增一代（12）→ 下一轮周期扫描只续传新代。
  replication::SnapshotStore store(snapshot.snapshot_dir);
  const std::vector<char> state12 = {'s', 't', 'a', 't', 'e', '-', '1', '2'};
  ASSERT_TRUE(store.Save(12, 4, state12, &error)) << error;
  ASSERT_TRUE(WaitUntil([&second] { return second.coordinator->Status().last_snapshot_index == 12; }, 5000))
      << second.coordinator->Status().last_error;
  status = second.coordinator->Status();
  EXPECT_GE(status.snapshot_archives, 1U);
  ASSERT_TRUE(second.service->ListSnapshots(&inventory.snapshots, &error)) << error;
  ASSERT_EQ(inventory.snapshots.size(), 3U);
  EXPECT_EQ(inventory.snapshots.back().index, 12);
  second.coordinator->Stop(true);
}

//===----------------------------------------------------------------------===//
// 4. Stop(flush)：排队项 + 最后一轮扫描在 Stop 返回前完成
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, StopFlushDrainsQueuedWorkAndPersistsState) {
  const auto case_dir = TempDir("stop-flush");
  const auto snapshot_dir = PathJoin(case_dir, "snap");
  const auto object_root = PathJoin(case_dir, "object-store");
  std::error_code ignored;
  fs::create_directories(snapshot_dir, ignored);

  auto coordinator_options = MakeCoordinatorOptions(PathJoin(case_dir, "state"), 60000);
  auto fixture = MakeCoordinator(object_root, MakeOptions(snapshot_dir, "", ""), coordinator_options);
  ASSERT_NE(fixture.coordinator, nullptr);

  std::string error;
  ASSERT_TRUE(fixture.coordinator->Start(&error)) << error;
  // 启动后再造一代快照 + 入队，然后立即 flush 停机：Stop 必须把这批工作做完再返回。
  replication::SnapshotStore store(snapshot_dir);
  const std::vector<char> state5 = {'s', 't', 'a', 't', 'e', '-', '5'};
  ASSERT_TRUE(store.Save(5, 2, state5, &error)) << error;
  ASSERT_TRUE(fixture.coordinator->EnqueueSnapshot(5));

  fixture.coordinator->Stop(true);
  EXPECT_FALSE(fixture.coordinator->Running());
  auto status = fixture.coordinator->Status();
  EXPECT_STREQ(status.state.c_str(), "STOPPED");
  EXPECT_EQ(status.queue_depth, 0);
  EXPECT_EQ(status.last_snapshot_index, 5);
  EXPECT_GE(status.snapshot_archives, 1U);
  EXPECT_TRUE(status.last_error.empty()) << status.last_error;

  // 远端确实有这一代（flush 不是"只清队列不上传"）。
  bool exists = false;
  ASSERT_TRUE(fixture.store->Exists("snapshots/snap-5/ARCHIVE_META", &exists, &error)) << error;
  EXPECT_TRUE(exists);
  // Stop 时状态落盘。
  const auto state_text = ReadAllText(fixture.coordinator->StatePath());
  EXPECT_NE(state_text.find("\"last_snapshot_index\": 5"), std::string::npos) << state_text;

  // Stop 之后：入队 / Start 一律拒绝（一次性生命周期）。
  EXPECT_FALSE(fixture.coordinator->EnqueueSnapshot(6));
  EXPECT_FALSE(fixture.coordinator->EnqueueWal(6));
  EXPECT_FALSE(fixture.coordinator->Start(&error));
  EXPECT_NE(error.find("one-shot"), std::string::npos) << error;
}

//===----------------------------------------------------------------------===//
// 额外：RunOnce（CLI --archive-now 的同步路径）
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, RunOnceArchivesAndPersistsWithoutWorker) {
  const auto snapshot = BuildSnapshotFixture("run-once-snapshot");
  const auto case_dir = TempDir("run-once");
  auto fixture = MakeCoordinator(PathJoin(case_dir, "object-store"), MakeOptions(snapshot.snapshot_dir, "", "node-0"),
                                 MakeCoordinatorOptions(PathJoin(case_dir, "state"), 5000));
  ASSERT_NE(fixture.coordinator, nullptr);

  // 未启动 worker 时 Enqueue* 拒绝（入队需要运行中的 worker）。
  EXPECT_FALSE(fixture.coordinator->EnqueueSnapshot(5));
  EXPECT_FALSE(fixture.coordinator->EnqueueWal(5));

  std::string error;
  ASSERT_TRUE(fixture.coordinator->RunOnce(&error)) << error;
  EXPECT_FALSE(fixture.coordinator->Running());
  auto status = fixture.coordinator->Status();
  EXPECT_EQ(status.last_snapshot_index, 9);
  EXPECT_GE(status.snapshot_archives, 1U);
  EXPECT_TRUE(fs::exists(fixture.coordinator->StatePath()));

  // 第二次 RunOnce 幂等：没有新代 → 跳过、不重复上传。
  ASSERT_TRUE(fixture.coordinator->RunOnce(&error)) << error;
  status = fixture.coordinator->Status();
  EXPECT_EQ(status.last_snapshot_index, 9);
  EXPECT_GE(status.skipped, 1U);
  EXPECT_EQ(status.snapshot_archives, 1U);

  fixture.coordinator->Stop(true);
  EXPECT_FALSE(fixture.coordinator->Start(&error));  // Stop 后一次性
}

TEST(ArchiveCoordinatorTest, RunOnceArchivesWalTimelineIntoArchiveCollection) {
  // P0-2：协调器归档 WAL 时，把节点 WAL 目录里的 timeline 一起严格校验上传，
  // manifest 记录其指纹（target-time PITR 的闭环入口）。
  const auto wal = BuildWalFixture("run-once-timeline-wal", 5, 2, 4);  // 归档段：1-2 / 3-4
  const auto case_dir = TempDir("run-once-timeline");
  std::string error;
  const auto timeline_path = replication::WalTimeline::PathForWalDir(wal.wal_dir);
  {
    // 真实 WalTimeline 写出 sidecar（index 1..5，ts_ms 递增）。
    replication::WalTimeline timeline(timeline_path, false);
    ASSERT_TRUE(timeline.Open(&error)) << error;
    for (int index = 1; index <= 5; index++) {
      ASSERT_TRUE(timeline.Append(index, 1, 1700000000000LL + static_cast<std::int64_t>(index) * 1000, &error))
          << error;
    }
  }

  auto options = MakeOptions("", wal.archive_dir, "node-timeline");
  options.wal_timeline_path = timeline_path;
  auto fixture =
      MakeCoordinator(PathJoin(case_dir, "object-store"), options, MakeCoordinatorOptions(PathJoin(case_dir, "state"), 5000));
  ASSERT_NE(fixture.coordinator, nullptr);
  ASSERT_NE(fixture.service, nullptr);
  ASSERT_TRUE(fixture.coordinator->RunOnce(&error)) << error;

  // 远端 timeline 对象存在；manifest 记录了 timeline 指纹。
  bool exists = false;
  ASSERT_TRUE(fixture.store->Exists("node-timeline/wal/wal_timeline.jsonl", &exists, &error)) << error;
  EXPECT_TRUE(exists);
  replication::wal_archive::Manifest manifest;
  bool manifest_exists = false;
  ASSERT_TRUE(fixture.service->ListWal(&manifest, &manifest_exists, &error)) << error;
  ASSERT_TRUE(manifest_exists);
  ASSERT_TRUE(manifest.has_timeline);
  EXPECT_EQ(manifest.timeline.file, "wal_timeline.jsonl");
  EXPECT_EQ(manifest.timeline.records, 5U);
  EXPECT_EQ(manifest.timeline.first_index, 1);
  EXPECT_EQ(manifest.timeline.last_index, 5);
  EXPECT_EQ(manifest.timeline.bytes, fs::file_size(timeline_path));

  // 下载侧把 timeline 一起恢复（PITR target-time 读的就是这份集合）。
  const auto fetched = TempDir("run-once-timeline-fetched");
  ASSERT_TRUE(fixture.service->FetchWal(fetched, &error)) << error;
  EXPECT_TRUE(fs::exists(PathJoin(fetched, "wal_timeline.jsonl")));
  replication::wal_archive::Manifest verified;
  ASSERT_TRUE(replication::wal_archive::Verify(fetched, &verified, &error)) << error;
  ASSERT_TRUE(verified.has_timeline);
  EXPECT_EQ(verified.timeline.last_index, 5);
}

//===----------------------------------------------------------------------===//
// 额外：有对象存储但没有本地归档目录 = 可用但每轮 no-op（不是失败/假告警）
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, EnabledWithoutLocalArchiveDirsIsInertNoOp) {
  const auto case_dir = TempDir("no-local-dirs");
  auto fixture = MakeCoordinator(PathJoin(case_dir, "object-store"), MakeOptions("", "", ""),
                                 MakeCoordinatorOptions(PathJoin(case_dir, "state"), 50));
  ASSERT_NE(fixture.coordinator, nullptr);
  // "禁用"只由无对象存储决定；没有本地目录时 Enabled 仍为 true，只是每轮扫描无事可做。
  EXPECT_TRUE(fixture.coordinator->Enabled());

  std::string error;
  ASSERT_TRUE(fixture.coordinator->RunOnce(&error)) << error;
  auto status = fixture.coordinator->Status();
  EXPECT_TRUE(status.enabled);
  EXPECT_GE(status.skipped, 1U);
  EXPECT_TRUE(status.last_error.empty()) << status.last_error;

  ASSERT_TRUE(fixture.coordinator->Start(&error)) << error;
  EXPECT_TRUE(fixture.coordinator->Running());
  // 没有本地目录：显式入队也会被拒绝（而不是入队后每轮做无意义的重试）。
  EXPECT_FALSE(fixture.coordinator->EnqueueSnapshot(1));
  EXPECT_FALSE(fixture.coordinator->EnqueueWal(1));
  ASSERT_TRUE(WaitUntil([&fixture] { return fixture.coordinator->Status().cycles >= 1; }, 5000));
  fixture.coordinator->Stop(true);
  EXPECT_FALSE(fixture.coordinator->Running());
  EXPECT_EQ(fixture.coordinator->Status().failures, 0U);
}

//===----------------------------------------------------------------------===//
// P4c：生命周期 / 选项夹紧 / 状态文件损坏 / 扫描与持久化错误路径
//===----------------------------------------------------------------------===//

TEST(ArchiveCoordinatorTest, OptionsAreClampedAndStatePathIsDerived) {
  std::string error;

  // 无对象存储（service=nullptr）：DISABLED，Start/RunOnce 都明确拒绝。
  ArchiveCoordinator disabled(nullptr);
  EXPECT_FALSE(disabled.Enabled());
  EXPECT_STREQ(disabled.StateName(), "DISABLED");
  EXPECT_EQ(disabled.StatePath(), "");
  EXPECT_FALSE(disabled.Start(&error));
  EXPECT_NE(error.find("disabled"), std::string::npos) << error;
  EXPECT_FALSE(disabled.RunOnce(&error));

  // 选项夹紧（0 / 负数 → 最小合法值），StatePath 由 data_dir 派生。
  const auto snapshots = BuildSnapshotFixture("p4c_clamp_snap");
  const auto wal = BuildWalFixture("p4c_clamp_wal", 4, 2, 2);
  const auto data_dir = TempDir("p4c_clamp_state");
  ArchiveCoordinatorOptions options;
  options.data_dir = data_dir;
  options.interval_ms = 0;
  options.max_queue = 0;
  options.max_retries = 0;
  options.retry_backoff_ms = -7;
  auto fixture = MakeCoordinator(TempDir("p4c_clamp_objects"), MakeOptions(snapshots.snapshot_dir, wal.archive_dir, ""),
                                 options);
  ASSERT_NE(fixture.coordinator, nullptr);
  EXPECT_TRUE(fixture.coordinator->Enabled());
  EXPECT_EQ(fixture.coordinator->Options().interval_ms, 1);
  EXPECT_EQ(fixture.coordinator->Options().max_queue, 1);
  EXPECT_EQ(fixture.coordinator->Options().max_retries, 1);
  EXPECT_EQ(fixture.coordinator->Options().retry_backoff_ms, 0);
  EXPECT_EQ(fixture.coordinator->StatePath(), PathJoin(data_dir, "archive_state.json"));
  const auto status = fixture.coordinator->Status();
  EXPECT_EQ(status.interval_ms, 1);
  EXPECT_EQ(status.queue_capacity, 1);
  EXPECT_EQ(status.state, "NEW");
  EXPECT_FALSE(status.running);

  // 便捷构造（默认选项 + data_dir 空 → 不持久化，StatePath 为空）。
  ArchiveCoordinator convenience(fixture.service.get());
  EXPECT_TRUE(convenience.Enabled());
  EXPECT_EQ(convenience.StatePath(), "");
  EXPECT_STREQ(convenience.StateName(), "NEW");

  // 未启动时入队拒绝（背压语义）。
  EXPECT_FALSE(convenience.EnqueueSnapshot(9));
  EXPECT_FALSE(convenience.EnqueueWal(3));
}

TEST(ArchiveCoordinatorTest, LifecycleAndEnqueueEdges) {
  const auto snapshots = BuildSnapshotFixture("p4c_lifecycle_snap");
  const auto wal = BuildWalFixture("p4c_lifecycle_wal", 4, 2, 2);
  auto options = MakeCoordinatorOptions(TempDir("p4c_lifecycle_state"), 20);
  auto fixture = MakeCoordinator(TempDir("p4c_lifecycle_objects"),
                                 MakeOptions(snapshots.snapshot_dir, wal.archive_dir, ""), options);
  ASSERT_NE(fixture.coordinator, nullptr);
  auto *coordinator = fixture.coordinator.get();
  std::string error;

  EXPECT_FALSE(coordinator->EnqueueSnapshot(9));
  ASSERT_TRUE(coordinator->Start(&error)) << error;
  EXPECT_TRUE(coordinator->Running());
  EXPECT_STREQ(coordinator->StateName(), "RUNNING");
  EXPECT_TRUE(coordinator->Start(&error)) << "重复 Start 必须幂等";

  // 后台 worker 运行时 RunOnce 必须拒绝（避免并发归档）。
  EXPECT_FALSE(coordinator->RunOnce(&error));
  EXPECT_NE(error.find("cannot run while the background worker is running"), std::string::npos) << error;

  // 入队两类工作项（覆盖 ProcessItemWithRetries 的 kSnapshot/kWal 分支）。
  EXPECT_TRUE(coordinator->EnqueueSnapshot(9));
  EXPECT_TRUE(coordinator->EnqueueWal(2));
  EXPECT_TRUE(WaitUntil([&] { return coordinator->Status().processed >= 1; }, 5000));
  EXPECT_TRUE(WaitUntil([&] { return coordinator->Status().queue_depth == 0; }, 5000));

  coordinator->Stop(false);  // 不 flush：丢弃剩余排队项
  EXPECT_FALSE(coordinator->Running());
  EXPECT_STREQ(coordinator->StateName(), "STOPPED");
  EXPECT_FALSE(coordinator->Start(&error));
  EXPECT_NE(error.find("one-shot"), std::string::npos) << error;
  EXPECT_FALSE(coordinator->RunOnce(&error));
  EXPECT_NE(error.find("one-shot"), std::string::npos) << error;
  coordinator->Stop();  // 幂等 Stop
  EXPECT_FALSE(coordinator->EnqueueSnapshot(9));

  // 从未 Start 的实例析构走 Stop(true) 的 NEW 分支（不 join、不崩溃）。
  {
    auto idle = MakeCoordinator(TempDir("p4c_idle_objects"), MakeOptions(snapshots.snapshot_dir, "", ""),
                                MakeCoordinatorOptions(TempDir("p4c_idle_state"), 1000));
    ASSERT_NE(idle.coordinator, nullptr);
    EXPECT_STREQ(idle.coordinator->StateName(), "NEW");
  }
}

TEST(ArchiveCoordinatorTest, StopDuringRetryBackoffAbandonsWork) {
  const auto snapshots = BuildSnapshotFixture("p4c_backoff_snap");
  // 对象存储根是普通文件 → 归档上传稳定失败，worker 进入重试退避。
  const auto blocked_root = PathJoin(TempDir("p4c_backoff_objects"), "blocked-object-root");
  WriteFile(blocked_root, "x");
  auto options = MakeCoordinatorOptions(TempDir("p4c_backoff_state"), 1000);
  options.retry_backoff_ms = 400;
  options.max_retries = 4;
  auto fixture = MakeCoordinator(blocked_root, MakeOptions(snapshots.snapshot_dir, "", ""), options);
  ASSERT_NE(fixture.coordinator, nullptr);
  auto *coordinator = fixture.coordinator.get();
  std::string error;
  ASSERT_TRUE(coordinator->Start(&error)) << error;
  ASSERT_TRUE(WaitUntil([&] { return coordinator->Status().retries >= 1; }, 5000))
      << "应至少进入一次重试/退避";

  const auto start = std::chrono::steady_clock::now();
  coordinator->Stop(false);  // 退避期间收到"不 flush 停机" → 立即放弃工作项
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
  EXPECT_LT(elapsed.count(), 1000) << "Stop(false) 不应等完退避";
  EXPECT_FALSE(coordinator->Running());
}

TEST(ArchiveCoordinatorTest, CorruptAndEscapedStateFiles) {
  const auto snapshots = BuildSnapshotFixture("p4c_state_snap");
  std::string error;

  // 1) 损坏 JSON：启动必须继续（从零重扫），状态取默认值。
  {
    const auto data_dir = TempDir("p4c_state_corrupt");
    WriteFile(PathJoin(data_dir, "archive_state.json"), "{ this is not json ");
    auto fixture = MakeCoordinator(TempDir("p4c_state_corrupt_objects"),
                                   MakeOptions(snapshots.snapshot_dir, "", ""),
                                   MakeCoordinatorOptions(data_dir, 100000));
    ASSERT_NE(fixture.coordinator, nullptr);
    ASSERT_TRUE(fixture.coordinator->Start(&error)) << error;
    const auto status = fixture.coordinator->Status();
    EXPECT_EQ(status.last_snapshot_index, 0);
    EXPECT_EQ(status.last_wal_index, 0);
    EXPECT_TRUE(status.last_error.empty()) << "损坏状态不应被当成真实归档进度";
    fixture.coordinator->Stop(true);
  }

  // 2) 合法 JSON + 全部转义（引号/反斜杠/换行/制表/退格/换页/斜杠/\\uXXXX）：
  //    Load 必须接受；索引进度经 Stop 持久化后再读仍是 11/22（若解析失败会回落 0）。
  const auto data_dir = TempDir("p4c_state_escaped");
  const std::string escaped_json =
      "{\"last_snapshot_index\":11,\"last_wal_index\":22,"
      "\"last_error\":\"a\\\"b\\\\c\\nd\\re\\tf\\bg\\fh\\/i\\u0041\\u00e9\\u4e2d\",\"updated_at\":123}";
  WriteFile(PathJoin(data_dir, "archive_state.json"), escaped_json);
  auto fixture = MakeCoordinator(TempDir("p4c_state_escaped_objects"), MakeOptions(snapshots.snapshot_dir, "", ""),
                                 MakeCoordinatorOptions(data_dir, 100000));
  ASSERT_NE(fixture.coordinator, nullptr);
  ASSERT_TRUE(fixture.coordinator->Start(&error)) << error;
  fixture.coordinator->Stop(true);
  {
    const auto persisted = ReadAllText(PathJoin(data_dir, "archive_state.json"));
    EXPECT_NE(persisted.find("\"last_snapshot_index\": 11"), std::string::npos) << persisted;
    EXPECT_NE(persisted.find("\"last_wal_index\": 22"), std::string::npos) << persisted;
  }

#if !defined(_WIN32)
  // 2b) JsonEscape 写路径：让失败原因里带上引号/制表符（快照目录名），
  //     状态文件必须写成合法 JSON（转义引号与 \\t），再次加载不失败。
  {
    const auto escape_dir = TempDir("p4c_state_escape_write");
    const auto weird_snapshot_dir = PathJoin(escape_dir, "snap\"quote\ttab");
    WriteFile(weird_snapshot_dir, "x");
    auto escaping = MakeCoordinator(TempDir("p4c_state_escape_objects"),
                                    MakeOptions(weird_snapshot_dir, "", ""),
                                    MakeCoordinatorOptions(PathJoin(escape_dir, "state"), 100000));
    ASSERT_NE(escaping.coordinator, nullptr);
    ASSERT_TRUE(escaping.coordinator->Start(&error)) << error;
    ASSERT_TRUE(WaitUntil([&] { return escaping.coordinator->Status().failures >= 1; }, 5000));
    escaping.coordinator->Stop(true);
    const auto state_text = ReadAllText(PathJoin(PathJoin(escape_dir, "state"), "archive_state.json"));
    EXPECT_NE(state_text.find("\\\""), std::string::npos) << state_text;
    EXPECT_NE(state_text.find("\\t"), std::string::npos) << state_text;
    // 重新加载：转义回写后的状态文件仍必须可解析（损坏会回落默认值并打 warn）。
    auto reload_escape = MakeCoordinator(TempDir("p4c_state_escape_objects_2"),
                                         MakeOptions(weird_snapshot_dir, "", ""),
                                         MakeCoordinatorOptions(PathJoin(escape_dir, "state"), 100000));
    ASSERT_NE(reload_escape.coordinator, nullptr);
    ASSERT_TRUE(reload_escape.coordinator->Start(&error)) << error;
    reload_escape.coordinator->Stop(true);
  }
#endif

  // 3) JSON 字符串转义非法（截断的 \\u / 非法 hex / 未知转义）：按损坏处理并回落默认值。
  const std::vector<std::string> broken_jsons = {
      "{\"last_error\":\"\\u12\",\"updated_at\":1}",
      "{\"last_error\":\"\\uZZZZ\",\"updated_at\":1}",
      "{\"last_error\":\"\\q\",\"updated_at\":1}",
      "{\"last_error\":\"unterminated, \"updated_at\":1}",
      "{\"last_snapshot_index\":not-a-number}",
  };
  for (std::size_t index = 0; index < broken_jsons.size(); ++index) {
    SCOPED_TRACE("broken json " + std::to_string(index));
    const auto broken_dir = TempDir("p4c_state_broken_" + std::to_string(index));
    WriteFile(PathJoin(broken_dir, "archive_state.json"), broken_jsons[index]);
    auto broken = MakeCoordinator(TempDir("p4c_state_broken_obj_" + std::to_string(index)),
                                  MakeOptions(snapshots.snapshot_dir, "", ""),
                                  MakeCoordinatorOptions(broken_dir, 100000));
    ASSERT_NE(broken.coordinator, nullptr);
    ASSERT_TRUE(broken.coordinator->Start(&error)) << error;
    EXPECT_EQ(broken.coordinator->Status().last_snapshot_index, 0);
    broken.coordinator->Stop(true);
  }
}

TEST(ArchiveCoordinatorTest, ScanAndPersistFailuresAreReported) {
  const auto snapshots = BuildSnapshotFixture("p4c_scan_snap");
  const auto wal = BuildWalFixture("p4c_scan_wal", 4, 2, 2);
  const auto case_dir = TempDir("p4c_scan_cases");

  // 1) 快照目录是普通文件：ProcessScan 的首个错误被记录（另一个子系统照常尝试）。
  {
    const auto snapshot_file = PathJoin(case_dir, "snapshot-is-file");
    WriteFile(snapshot_file, "x");
    auto fixture = MakeCoordinator(TempDir("p4c_scan_objects_1"), MakeOptions(snapshot_file, wal.archive_dir, ""),
                                   MakeCoordinatorOptions(TempDir("p4c_scan_state_1"), 100000));
    ASSERT_NE(fixture.coordinator, nullptr);
    std::string error;
    EXPECT_FALSE(fixture.coordinator->RunOnce(&error));
    EXPECT_NE(error.find("snapshot directory is not a directory"), std::string::npos) << error;
    EXPECT_FALSE(fixture.coordinator->Status().last_error.empty());
    EXPECT_GE(fixture.coordinator->Status().failures, 1U);
  }

  // 2) WAL 归档目录是普通文件：ProcessWal 扫描失败。
  {
    const auto wal_file = PathJoin(case_dir, "wal-is-file");
    WriteFile(wal_file, "x");
    auto fixture = MakeCoordinator(TempDir("p4c_scan_objects_2"), MakeOptions(snapshots.snapshot_dir, wal_file, ""),
                                   MakeCoordinatorOptions(TempDir("p4c_scan_state_2"), 100000));
    ASSERT_NE(fixture.coordinator, nullptr);
    std::string error;
    EXPECT_FALSE(fixture.coordinator->RunOnce(&error));
    EXPECT_NE(error.find("WAL archive directory is not a directory"), std::string::npos) << error;
  }

  // 3) 归档上传稳定失败（对象存储根不可用）：ProcessSnapshot 的归档错误透传。
  {
    const auto blocked_root = PathJoin(case_dir, "blocked-root");
    WriteFile(blocked_root, "x");
    auto fixture = MakeCoordinator(blocked_root, MakeOptions(snapshots.snapshot_dir, wal.archive_dir, ""),
                                   MakeCoordinatorOptions(TempDir("p4c_scan_state_3"), 100000));
    ASSERT_NE(fixture.coordinator, nullptr);
    std::string error;
    EXPECT_FALSE(fixture.coordinator->RunOnce(&error));
    EXPECT_FALSE(error.empty());
  }

  // 4) 两个本地目录都没有内容：扫描是"跳过"而不是失败。
  {
    const auto empty_snap = TempDir("p4c_scan_empty_snap");
    const auto empty_wal = TempDir("p4c_scan_empty_wal");
    auto fixture = MakeCoordinator(TempDir("p4c_scan_objects_4"), MakeOptions(empty_snap, empty_wal, ""),
                                   MakeCoordinatorOptions(TempDir("p4c_scan_state_4"), 100000));
    ASSERT_NE(fixture.coordinator, nullptr);
    std::string error;
    EXPECT_TRUE(fixture.coordinator->RunOnce(&error)) << error;
    EXPECT_GE(fixture.coordinator->Status().skipped, 1U);
  }

  // 5) 状态持久化失败（data_dir 是普通文件）：归档成功但 last_error 记录落盘失败。
  {
    const auto blocked_state = PathJoin(case_dir, "state-is-file");
    WriteFile(blocked_state, "x");
    auto fixture = MakeCoordinator(TempDir("p4c_scan_objects_5"),
                                   MakeOptions(snapshots.snapshot_dir, wal.archive_dir, ""),
                                   MakeCoordinatorOptions(blocked_state, 100000));
    ASSERT_NE(fixture.coordinator, nullptr);
    std::string error;
    EXPECT_TRUE(fixture.coordinator->RunOnce(&error)) << error;
    EXPECT_NE(fixture.coordinator->Status().last_error.find("cannot create archive state directory"),
              std::string::npos)
        << fixture.coordinator->Status().last_error;
  }
}

}  // namespace

}  // namespace bustub::replica
