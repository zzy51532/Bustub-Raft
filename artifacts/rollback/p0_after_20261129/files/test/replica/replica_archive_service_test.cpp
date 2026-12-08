//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_archive_service_test.cpp
//
// Identification: test/replica/replica_archive_service_test.cpp
//
// Phase 6 S5：ReplicaArchiveService（快照/WAL 旁路归档门面）+ 对象存储配置的单元测试。
//
// 覆盖四类验收（与 docs/整合/25_Phase6实施计划.md S5 / §6 对齐）：
//   1. 配置：object_store_uri 从"非空即 error"改为"合法可选（file:///s3://）"，
//      archive_prefix 追加并只校验格式；旧 key 解析不回退；
//   2. 归档：ArchiveSnapshots() 枚举 SnapshotStore 完整代并逐代上传（幂等、
//      跳过半截代）；ArchiveWal() 用 wal_archive::CopyTo 上传整份 WAL 归档；
//   3. 列举：ListSnapshots()/ListWal()/List() 读远端 ARCHIVE_META / wal_archive.manifest；
//   4. 恢复：FetchSnapshot()/FetchWal() 往返，恢复结果可被 SnapshotStore / WalLog
//      的读取路径直接消费（字节级一致）。
//
// 测试边界：全部目录在临时目录下按进程隔离；不启动 Raft/网络；快照用真实
// `SnapshotStore` 写、WAL 用真实 `WalLog` + `TruncateBefore` 生产归档段
// （与 wal_archive_test 相同的"真实写路径"口径），不做 mock。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "bustub_replica/replica_archive_service.h"
#include "gtest/gtest.h"
#include "replication/config.h"
#include "replication/crc32.h"
#include "replication/local_object_store.h"
#include "replication/object_store.h"
#include "replication/snapshot_store.h"
#include "replication/startup.h"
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
      fs::temp_directory_path() / ("bustub_replica_archive_service_test_p" + std::to_string(ProcessId()));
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

auto ReadAllBytes(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

/** 8 位小写 hex（manifest 的 crc32 字段口径）。 */
auto Hex32(std::uint32_t value) -> std::string {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "%08x", value);
  return buffer;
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

auto HasError(const replication::ConfigCheck &check, const std::string &needle) -> bool {
  for (const auto &error : check.errors) {
    if (error.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

auto HasWarning(const replication::ConfigCheck &check, const std::string &needle) -> bool {
  for (const auto &warning : check.warnings) {
    if (warning.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

/** 三节点 kv 配置（目录全部落在临时目录；ValidateConfig 会探测可写性）。 */
auto MakeValidConfig(const std::string &dir) -> replication::ReplicaConfig {
  replication::ReplicaConfig config;
  config.node_id = 0;
  config.port = 7800;
  config.peers = {7800, 7801, 7802};
  config.peer_hosts = {"127.0.0.1", "127.0.0.1", "127.0.0.1"};
  config.auth_token = "shared-secret";
  config.data_dir = PathJoin(dir, "wal");
  config.snapshot_dir = PathJoin(dir, "snap");
  config.archive_dir = PathJoin(dir, "archive");
  config.hard_state_path = PathJoin(dir, "hs.bin");
  config.state_machine = "kv";
  return config;
}

//===----------------------------------------------------------------------===//
// 快照 / WAL 样本（真实写路径）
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

  // 半截代：只有 MANIFEST、缺 state.bin —— 不是"完整代"，归档必须跳过。
  const auto broken_dir = PathJoin(fixture.snapshot_dir, "snap-7");
  fs::create_directories(broken_dir, ignored);
  WriteFile(PathJoin(broken_dir, "MANIFEST"), "version=2\nlast_index=7\nlast_term=2\nstate_bytes=1\nstate_crc=00000000\n");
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
  /** 生产口径的时间线 sidecar（真实 `WalTimeline` 写出；与归档段 index 对齐）。 */
  std::string timeline_path;
  std::int64_t timeline_base_ms{1700000000000LL};
};

/** 时间线里 index 对应的 ts_ms（隔 1 秒一条；与 pitr_test 同口径）。 */
auto TimelineTs(std::int64_t base_ms, int index) -> std::int64_t {
  return base_ms + static_cast<std::int64_t>(index) * 1000;
}

/**
 * 用真实 `WalLog` 写 `count` 条记录（每段 `per_segment` 条），再 `TruncateBefore`
 * 把"整段都 <= truncate_index 的非活动段"复制到 `archive_dir`（生产归档路径）。
 * 同时用真实 `WalTimeline` 在 WAL 目录写 `wal_timeline.jsonl`（P0-2 的归档输入）。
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

  // 真实 WalTimeline 写出 sidecar（生产 `WalWriter` 追加的字节格式；index 1..count）。
  fixture.timeline_path = replication::WalTimeline::PathForWalDir(fixture.wal_dir);
  replication::WalTimeline timeline(fixture.timeline_path, false);
  if (!timeline.Open(&error)) {
    ADD_FAILURE() << "WalTimeline::Open failed: " << error;
    return fixture;
  }
  for (int index = 1; index <= count; index++) {
    if (!timeline.Append(index, TermFor(index), TimelineTs(fixture.timeline_base_ms, index), &error)) {
      ADD_FAILURE() << "WalTimeline::Append(" << index << ") failed: " << error;
      return fixture;
    }
  }
  return fixture;
}

/** service + 它所借用的 ObjectStore（声明顺序：store 先、service 后 → service 先析构）。 */
struct ServiceFixture {
  std::unique_ptr<replication::ObjectStore> store;
  std::unique_ptr<ReplicaArchiveService> service;
};

auto MakeService(const std::string &object_root, ReplicaArchiveOptions options) -> ServiceFixture {
  ServiceFixture fixture;
  fixture.store = MakeLocalStore(object_root);
  if (fixture.store != nullptr) {
    fixture.service = std::make_unique<ReplicaArchiveService>(std::move(options), fixture.store.get());
  }
  return fixture;
}

auto MakeOptions(const std::string &snapshot_dir, const std::string &wal_archive_dir, const std::string &prefix)
    -> ReplicaArchiveOptions {
  ReplicaArchiveOptions options;
  options.snapshot_dir = snapshot_dir;
  options.wal_archive_dir = wal_archive_dir;
  options.archive_prefix = prefix;
  options.verify_remote = true;
  return options;
}

/** 同 `MakeOptions`，额外配置 WAL 时间线 sidecar（P0-2 归档集合的一部分）。 */
auto MakeOptionsWithTimeline(const std::string &snapshot_dir, const std::string &wal_archive_dir,
                             const std::string &timeline_path, const std::string &prefix) -> ReplicaArchiveOptions {
  auto options = MakeOptions(snapshot_dir, wal_archive_dir, prefix);
  options.wal_timeline_path = timeline_path;
  return options;
}

/**
 * 测试用 `ObjectStore` 装饰器：委托真实 `LocalObjectStore`，并
 *   - 记录成功写操作顺序（验证"段 → timeline → manifest（最后）"的发布顺序）；
 *   - 可按 key 后缀注入 `Put`/`PutFile` 失败（模拟断网/半上传）。
 */
class HookedObjectStore final : public replication::ObjectStore {
 public:
  explicit HookedObjectStore(std::unique_ptr<replication::ObjectStore> inner) : inner_(std::move(inner)) {}

  auto Kind() const -> const char * override { return inner_->Kind(); }
  auto Uri() const -> const std::string & override { return inner_->Uri(); }

  auto Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool override {
    if (ShouldFail(key)) {
      Inject(error, "put", key);
      return false;
    }
    if (!inner_->Put(key, data, size, error)) {
      return false;
    }
    events_.push_back("put:" + key);
    return true;
  }

  auto PutFile(const std::string &key, const std::string &local_path, replication::ObjectFileInfo *info,
               std::string *error) -> bool override {
    if (ShouldFail(key)) {
      Inject(error, "putfile", key);
      return false;
    }
    if (!inner_->PutFile(key, local_path, info, error)) {
      return false;
    }
    events_.push_back("putfile:" + key);
    return true;
  }

  auto Get(const std::string &key, std::string *data, std::string *error) const -> bool override {
    return inner_->Get(key, data, error);
  }
  auto GetFile(const std::string &key, const std::string &local_path, replication::ObjectFileInfo *info,
               std::string *error) const -> bool override {
    return inner_->GetFile(key, local_path, info, error);
  }
  auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool override {
    return inner_->Exists(key, exists, error);
  }
  auto List(const std::string &prefix, std::vector<replication::ObjectInfo> *objects, std::string *error) const
      -> bool override {
    return inner_->List(prefix, objects, error);
  }
  auto Delete(const std::string &key, std::string *error) -> bool override { return inner_->Delete(key, error); }

  /** 让所有 key 以 `suffix` 结尾的写操作失败（空串 = 清除注入）。 */
  void FailPutsEndingWith(std::string suffix) { fail_suffix_ = std::move(suffix); }
  void ClearFailures() { fail_suffix_.clear(); }
  auto Events() const -> const std::vector<std::string> & { return events_; }

 private:
  auto ShouldFail(const std::string &key) const -> bool {
    if (fail_suffix_.empty() || key.size() < fail_suffix_.size()) {
      return false;
    }
    return key.compare(key.size() - fail_suffix_.size(), fail_suffix_.size(), fail_suffix_) == 0;
  }
  static void Inject(std::string *error, const char *operation, const std::string &key) {
    if (error != nullptr) {
      *error = std::string("io error: injected ") + operation + " failure: " + key;
    }
  }

  std::unique_ptr<replication::ObjectStore> inner_;
  std::string fail_suffix_;
  std::vector<std::string> events_;
};

/** 带写操作钩子的 service 夹具；`*hooked` 回填装饰器指针（与 service 同生命周期）。 */
auto MakeHookedService(const std::string &object_root, ReplicaArchiveOptions options, HookedObjectStore **hooked)
    -> ServiceFixture {
  ServiceFixture fixture;
  auto inner = MakeLocalStore(object_root);
  if (inner == nullptr) {
    return fixture;
  }
  auto wrapper = std::make_unique<HookedObjectStore>(std::move(inner));
  *hooked = wrapper.get();
  fixture.store = std::move(wrapper);
  fixture.service = std::make_unique<ReplicaArchiveService>(std::move(options), fixture.store.get());
  return fixture;
}


//===----------------------------------------------------------------------===//
// 1. 配置：object_store_uri 可选 + archive_prefix 追加（只校验格式）
//===----------------------------------------------------------------------===//

TEST(ReplicaArchiveConfigTest, DefaultsAreDisabledAndPrefixIsEmpty) {
  const replication::ReplicaConfig config;
  EXPECT_TRUE(config.object_store_uri.empty());
  EXPECT_TRUE(config.archive_prefix.empty());
}

TEST(ReplicaArchiveConfigTest, LoadFromFileParsesObjectStoreKeysAndLegacyKeys) {
  const auto dir = TempDir("config-keys");
  const auto path = PathJoin(dir, "replication.conf");
  const auto store_uri = PathToFileUri(PathJoin(dir, "object-store"));
  WriteFile(path, "# Phase 6 keys + legacy keys\n"
                  "node_id = 2\n"
                  "port = 7802\n"
                  "peers = 0:7800,1:7801,2:7802\n"
                  "state_machine = kv\n"
                  "object_store_uri = " +
                      store_uri + "\n"
                                  "archive_prefix = cluster-a/node-2\n");

  replication::ReplicaConfig config;
  std::string error;
  ASSERT_TRUE(config.LoadFromFile(path, &error)) << error;
  // 旧 key 不回退。
  EXPECT_EQ(config.node_id, 2);
  EXPECT_EQ(config.port, 7802);
  ASSERT_EQ(config.peers.size(), 3U);
  EXPECT_EQ(config.state_machine, "kv");
  // Phase 6 key。
  EXPECT_EQ(config.object_store_uri, store_uri);
  EXPECT_EQ(config.archive_prefix, "cluster-a/node-2");
}

TEST(ReplicaArchiveConfigTest, ValidateConfigAcceptsWellFormedObjectStoreUris) {
  const auto dir = TempDir("config-valid-uri");
  auto config = MakeValidConfig(dir);

  // 空 URI = 关闭（Phase 5 行为）。
  auto check = replication::ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << replication::FormatConfigCheck(check);
  EXPECT_FALSE(HasWarning(check, "object_store_uri"));

  // file:// 合法。
  config.object_store_uri = PathToFileUri(PathJoin(dir, "object-store"));
  config.archive_prefix = "cluster-a/node-0";
  check = replication::ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << replication::FormatConfigCheck(check);
  EXPECT_FALSE(HasError(check, "object_store_uri"));
  EXPECT_FALSE(HasError(check, "archive_prefix"));

  // s3:// 语法合法（ValidateConfig 只校验格式；本 build 的工厂在 Builder 阶段报 unsupported）。
  config.object_store_uri = "s3://bucket/prefix";
  config.archive_prefix.clear();
  check = replication::ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << replication::FormatConfigCheck(check);
}

TEST(ReplicaArchiveConfigTest, ValidateConfigRejectsMalformedObjectStoreUris) {
  const auto dir = TempDir("config-bad-uri");
  const std::vector<std::string> bad_uris = {
      "file://relative/path",  // 相对路径
      "file:/absolute/path",   // 必须三斜杠
      "file://",               // 空路径
      "ftp://host/root",       // 未知 scheme
      "file:///abs/root?x=1",  // query
      "file:///abs/../root",   // '..' 穿越
  };
  for (const auto &uri : bad_uris) {
    auto config = MakeValidConfig(dir);
    config.object_store_uri = uri;
    const auto check = replication::ValidateConfig(config);
    EXPECT_FALSE(check.Ok()) << "URI should be rejected: " << uri << "\n" << replication::FormatConfigCheck(check);
    EXPECT_TRUE(HasError(check, "object_store_uri is invalid")) << uri << "\n" << replication::FormatConfigCheck(check);
  }
}

TEST(ReplicaArchiveConfigTest, ValidateConfigOnlyChecksArchivePrefixFormat) {
  const auto dir = TempDir("config-prefix");
  auto config = MakeValidConfig(dir);
  config.object_store_uri = PathToFileUri(PathJoin(dir, "object-store"));

  for (const auto &prefix : {std::string("a/../b"), std::string("node-0/"), std::string("a//b"),
                             std::string("a\\b"), std::string(".bustub-object-store")}) {
    config.archive_prefix = prefix;
    const auto check = replication::ValidateConfig(config);
    EXPECT_FALSE(check.Ok()) << "prefix should be rejected: " << prefix << "\n"
                             << replication::FormatConfigCheck(check);
    EXPECT_TRUE(HasError(check, "archive_prefix is invalid")) << prefix;
  }

  config.archive_prefix = "cluster-a/node-0";
  auto check = replication::ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << replication::FormatConfigCheck(check);

  // prefix 格式合法但没有 URI：被忽略 + warning（不阻塞）。
  config.object_store_uri.clear();
  check = replication::ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << replication::FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "archive_prefix is ignored without object_store_uri"))
      << replication::FormatConfigCheck(check);
}

//===----------------------------------------------------------------------===//
// 2. 归档：快照完整代 + WAL 归档目录
//===----------------------------------------------------------------------===//

TEST(ReplicaArchiveServiceTest, ReportsKindAndPrefixHelpers) {
  const auto root = TempDir("helpers");
  auto fixture = MakeService(root, MakeOptions("", "", ""));
  ASSERT_NE(fixture.service, nullptr);
  EXPECT_TRUE(fixture.service->Enabled());
  EXPECT_STREQ(fixture.service->ObjectStoreKind(), "local");
  EXPECT_EQ(fixture.service->ArchivedSnapshotPrefix(3), "snapshots/snap-3");
  EXPECT_EQ(fixture.service->WalKeyPrefix(), "wal");

  auto prefixed = MakeService(root, MakeOptions("", "", "cluster-a/node-0"));
  ASSERT_NE(prefixed.service, nullptr);
  EXPECT_EQ(prefixed.service->ArchivedSnapshotPrefix(3), "cluster-a/node-0/snapshots/snap-3");
  EXPECT_EQ(prefixed.service->WalKeyPrefix(), "cluster-a/node-0/wal");
}

TEST(ReplicaArchiveServiceTest, FailsExplicitlyWithoutObjectStore) {
  ReplicaArchiveService service(MakeOptions("", "", ""), nullptr);
  EXPECT_FALSE(service.Enabled());
  EXPECT_STREQ(service.ObjectStoreKind(), "none");
  std::string error;
  std::vector<replication::SnapshotArchiveInfo> archived;
  EXPECT_FALSE(service.ArchiveSnapshots(&archived, &error));
  EXPECT_NE(error.find("no object store"), std::string::npos) << error;
  EXPECT_FALSE(service.ArchiveWal(&error));
  EXPECT_NE(error.find("no object store"), std::string::npos) << error;
  EXPECT_FALSE(service.ArchiveNow(&error));
  EXPECT_FALSE(service.ListSnapshots(&archived, &error));
  replication::wal_archive::Manifest manifest;
  bool manifest_exists = true;
  EXPECT_FALSE(service.ListWal(&manifest, &manifest_exists, &error));
  EXPECT_FALSE(service.FetchSnapshot(1, TempDir("no-store-fetch"), &error));
  EXPECT_FALSE(service.FetchWal(TempDir("no-store-fetch-wal"), &error));
}

TEST(ReplicaArchiveServiceTest, ArchiveSnapshotsUploadsCompleteGenerationsIdempotently) {
  const auto case_dir = TempDir("archive-snapshots");
  const auto snapshot = BuildSnapshotFixture("archive-snapshots-local");
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions(snapshot.snapshot_dir, "", "cluster/node-0"));
  ASSERT_NE(fixture.service, nullptr);

  std::string error;
  std::vector<replication::SnapshotArchiveInfo> archived;
  ASSERT_TRUE(fixture.service->ArchiveSnapshots(&archived, &error)) << error;
  ASSERT_EQ(archived.size(), 2U) << "半截代 snap-7 不应被归档";
  EXPECT_EQ(archived[0].index, 5);
  EXPECT_EQ(archived[0].term, 2);
  EXPECT_EQ(archived[0].state_bytes, snapshot.state5.size());
  EXPECT_EQ(archived[1].index, 9);
  EXPECT_EQ(archived[1].term, 3);

  // 远端对象 = SnapshotArchiver 布局（MANIFEST / state.bin / ARCHIVE_META 三件齐全）。
  for (const int index : {5, 9}) {
    const auto prefix = fixture.service->ArchivedSnapshotPrefix(index);
    EXPECT_EQ(prefix, "cluster/node-0/snapshots/snap-" + std::to_string(index));
    for (const char *name : {"MANIFEST", "state.bin", "ARCHIVE_META"}) {
      bool exists = false;
      ASSERT_TRUE(fixture.store->Exists(prefix + "/" + name, &exists, &error)) << error;
      EXPECT_TRUE(exists) << prefix << "/" << name;
    }
  }
  // 本地半截代从未被当成一代上传。
  const std::string broken_prefix = "cluster/node-0/snapshots/snap-7";
  bool exists = true;
  ASSERT_TRUE(fixture.store->Exists(broken_prefix + "/MANIFEST", &exists, &error)) << error;
  EXPECT_FALSE(exists);

  // 幂等：重复归档成功，不重复新增。
  archived.clear();
  ASSERT_TRUE(fixture.service->ArchiveSnapshots(&archived, &error)) << error;
  EXPECT_EQ(archived.size(), 2U);

  // 本地没有任何完整代 = true + 空列表（不是错误）。
  const auto empty_dir = TempDir("archive-snapshots-empty");
  auto empty = MakeService(PathJoin(case_dir, "object-store-empty"), MakeOptions(empty_dir, "", ""));
  ASSERT_NE(empty.service, nullptr);
  archived = {replication::SnapshotArchiveInfo{}};
  ASSERT_TRUE(empty.service->ArchiveSnapshots(&archived, &error)) << error;
  EXPECT_TRUE(archived.empty());
}

TEST(ReplicaArchiveServiceTest, ArchiveSnapshotsRequiresSnapshotDirectory) {
  const auto case_dir = TempDir("snapshot-not-configured");
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions("", "", ""));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;
  EXPECT_FALSE(fixture.service->ArchiveSnapshots(nullptr, &error));
  EXPECT_NE(error.find("snapshot archiving is not configured"), std::string::npos) << error;
}

TEST(ReplicaArchiveServiceTest, ArchiveWalUploadsCompleteArchive) {
  const auto case_dir = TempDir("archive-wal");
  const auto wal = BuildWalFixture("archive-wal-local", 5, 2, 4);  // 归档段：wal-000000001 / wal-000000003
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions("", wal.archive_dir, "cluster/node-0"));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;

  ASSERT_TRUE(fixture.service->ArchiveWal(&error)) << error;

  // 远端段 + manifest 存在；manifest 最后写（存在 = 整份归档完整）。
  bool exists = false;
  ASSERT_TRUE(fixture.store->Exists("cluster/node-0/wal/wal-000000001.log", &exists, &error)) << error;
  EXPECT_TRUE(exists);
  ASSERT_TRUE(fixture.store->Exists("cluster/node-0/wal/wal-000000003.log", &exists, &error)) << error;
  EXPECT_TRUE(exists);
  ASSERT_TRUE(fixture.store->Exists("cluster/node-0/wal/wal_archive.manifest", &exists, &error)) << error;
  EXPECT_TRUE(exists);

  // 重复归档幂等（同一份归档再次 CopyTo 成功）。
  ASSERT_TRUE(fixture.service->ArchiveWal(&error)) << error;

  // 空归档目录 = 显式失败（"empty"，而不是静默成功）。
  const auto empty_archive = TempDir("archive-wal-empty");
  auto empty = MakeService(PathJoin(case_dir, "object-store-empty"), MakeOptions("", empty_archive, ""));
  ASSERT_NE(empty.service, nullptr);
  EXPECT_FALSE(empty.service->ArchiveWal(&error));
  EXPECT_NE(error.find("empty"), std::string::npos) << error;
}

TEST(ReplicaArchiveServiceTest, ArchiveWalRequiresArchiveDirectory) {
  const auto case_dir = TempDir("wal-not-configured");
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions("", "", ""));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;
  EXPECT_FALSE(fixture.service->ArchiveWal(&error));
  EXPECT_NE(error.find("wal archiving is not configured"), std::string::npos) << error;
}

TEST(ReplicaArchiveServiceTest, ArchiveNowRunsConfiguredSubsystems) {
  const auto case_dir = TempDir("archive-now");
  const auto snapshot = BuildSnapshotFixture("archive-now-local");
  const auto wal = BuildWalFixture("archive-now-wal", 5, 2, 4);
  auto fixture = MakeService(PathJoin(case_dir, "object-store"),
                             MakeOptions(snapshot.snapshot_dir, wal.archive_dir, "cluster/node-1"));
  ASSERT_NE(fixture.service, nullptr);

  std::string error;
  ASSERT_TRUE(fixture.service->ArchiveNow(&error)) << error;

  ReplicaArchiveInventory inventory;
  ASSERT_TRUE(fixture.service->List(&inventory, &error)) << error;
  ASSERT_EQ(inventory.snapshots.size(), 2U);
  EXPECT_EQ(inventory.snapshots[0].index, 5);
  EXPECT_EQ(inventory.snapshots[1].index, 9);
  EXPECT_TRUE(inventory.wal_manifest_exists);
  ASSERT_EQ(inventory.wal.segments.size(), 2U);
  EXPECT_EQ(inventory.wal.first_index, 1);
  EXPECT_EQ(inventory.wal.last_index, 4);

  // 两个目录都未配置 = 显式失败。
  auto unconfigured = MakeService(PathJoin(case_dir, "object-store-empty"), MakeOptions("", "", ""));
  ASSERT_NE(unconfigured.service, nullptr);
  EXPECT_FALSE(unconfigured.service->ArchiveNow(&error));
  EXPECT_NE(error.find("not configured"), std::string::npos) << error;
}

//===----------------------------------------------------------------------===//
// 3. 列举：远端快照 ARCHIVE_META / WAL manifest
//===----------------------------------------------------------------------===//

TEST(ReplicaArchiveServiceTest, ListSnapshotsAndWalBeforeAnyArchiveIsEmpty) {
  const auto case_dir = TempDir("list-empty");
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions("", "", "node-0"));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;

  std::vector<replication::SnapshotArchiveInfo> snapshots;
  ASSERT_TRUE(fixture.service->ListSnapshots(&snapshots, &error)) << error;
  EXPECT_TRUE(snapshots.empty());

  replication::wal_archive::Manifest manifest;
  bool manifest_exists = true;
  ASSERT_TRUE(fixture.service->ListWal(&manifest, &manifest_exists, &error)) << error;
  EXPECT_FALSE(manifest_exists);
  EXPECT_TRUE(manifest.segments.empty());

  ReplicaArchiveInventory inventory;
  ASSERT_TRUE(fixture.service->List(&inventory, &error)) << error;
  EXPECT_TRUE(inventory.snapshots.empty());
  EXPECT_FALSE(inventory.wal_manifest_exists);
}

TEST(ReplicaArchiveServiceTest, ListSnapshotsSeesArchivedGenerationsOnly) {
  const auto case_dir = TempDir("list-snapshots");
  const auto snapshot = BuildSnapshotFixture("list-snapshots-local");
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions(snapshot.snapshot_dir, "", "node-0"));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;
  ASSERT_TRUE(fixture.service->ArchiveSnapshots(nullptr, &error)) << error;

  std::vector<replication::SnapshotArchiveInfo> snapshots;
  ASSERT_TRUE(fixture.service->ListSnapshots(&snapshots, &error)) << error;
  ASSERT_EQ(snapshots.size(), 2U);
  EXPECT_EQ(snapshots[0].index, 5);
  EXPECT_EQ(snapshots[1].index, 9);
  EXPECT_GT(snapshots[0].created_at_ms, 0);
  EXPECT_GT(snapshots[0].object_bytes, 0U);
}

//===----------------------------------------------------------------------===//
// 4. 恢复：快照 / WAL 往返
//===----------------------------------------------------------------------===//

TEST(ReplicaArchiveServiceTest, FetchSnapshotRestoresUsableSnapshotStoreGeneration) {
  const auto case_dir = TempDir("fetch-snapshot");
  const auto snapshot = BuildSnapshotFixture("fetch-snapshot-local");
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions(snapshot.snapshot_dir, "", "node-0"));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;
  ASSERT_TRUE(fixture.service->ArchiveSnapshots(nullptr, &error)) << error;

  const auto dest = TempDir("fetch-snapshot-dest");
  ASSERT_TRUE(fixture.service->FetchSnapshot(9, dest, &error)) << error;
  EXPECT_TRUE(fs::exists(fs::path(dest) / "snap-9" / "MANIFEST"));

  // 恢复出来的目录直接被 SnapshotStore 消费（disk 格式一致）。
  replication::SnapshotStore restored(dest);
  int index = 0;
  int term = 0;
  std::vector<char> state;
  ASSERT_TRUE(restored.Load(&index, &term, &state, &error)) << error;
  EXPECT_EQ(index, 9);
  EXPECT_EQ(term, 3);
  EXPECT_EQ(state, snapshot.state9);

  // 已存在的目标代拒绝覆盖（不静默改盘）。
  EXPECT_FALSE(fixture.service->FetchSnapshot(9, dest, &error));
  EXPECT_NE(error.find("already exists"), std::string::npos) << error;

  // 未归档的 index = not found（可区分"真错误"与"不存在"）。
  const auto missing_dest = TempDir("fetch-snapshot-missing");
  EXPECT_FALSE(fixture.service->FetchSnapshot(42, missing_dest, &error));
  EXPECT_TRUE(replication::IsObjectNotFound(error)) << error;
  EXPECT_FALSE(fs::exists(fs::path(missing_dest) / "snap-42"));
}

TEST(ReplicaArchiveServiceTest, FetchWalRestoresVerifiableArchiveDirectory) {
  const auto case_dir = TempDir("fetch-wal");
  const auto wal = BuildWalFixture("fetch-wal-local", 5, 2, 4);
  auto fixture = MakeService(PathJoin(case_dir, "object-store"), MakeOptions("", wal.archive_dir, "node-0"));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;
  ASSERT_TRUE(fixture.service->ArchiveWal(&error)) << error;

  const auto dest = TempDir("fetch-wal-dest");
  ASSERT_TRUE(fixture.service->FetchWal(dest, &error)) << error;

  // 下载结果与本地归档逐字节一致，且 manifest 可被本地 Verify 复核。
  replication::wal_archive::Manifest manifest;
  ASSERT_TRUE(replication::wal_archive::Verify(dest, &manifest, &error)) << error;
  ASSERT_EQ(manifest.segments.size(), 2U);
  EXPECT_EQ(manifest.first_index, 1);
  EXPECT_EQ(manifest.last_index, 4);
  EXPECT_EQ(ReadAllBytes(PathJoin(dest, manifest.segments[0].file)),
            ReadAllBytes(PathJoin(wal.archive_dir, manifest.segments[0].file)));

  // 记录内容逐条一致（PITR 读取入口）。
  std::vector<replication::wal_archive::RecordInfo> records;
  ASSERT_TRUE(replication::wal_archive::ScanRecords(dest, 1, 4, &records, &error)) << error;
  ASSERT_EQ(records.size(), 4U);
  for (std::size_t i = 0; i < records.size(); i++) {
    EXPECT_EQ(records[i].index, static_cast<int>(i) + 1);
    EXPECT_EQ(records[i].payload, PayloadFor(static_cast<int>(i) + 1));
  }

  // 目标非空 = 拒绝（避免与旧归档混合）。
  EXPECT_FALSE(fixture.service->FetchWal(dest, &error));
  EXPECT_NE(error.find("must be empty"), std::string::npos) << error;
}

//===----------------------------------------------------------------------===//
// P4c：参数 / 配置 / 目录扫描 / 远端清单的错误路径
//===----------------------------------------------------------------------===//

namespace {

#if !defined(_WIN32)
auto ChmodPath(const std::string &path, mode_t mode) -> bool { return ::chmod(path.c_str(), mode) == 0; }
auto RunningAsRoot() -> bool { return ::geteuid() == 0; }
#endif

}  // namespace

TEST(ReplicaArchiveServiceTest, RejectsNullOutputsAndInvalidPrefix) {
  const auto case_dir = TempDir("p4c-service-args");
  auto fixture = MakeService(PathJoin(case_dir, "objects"), MakeOptions("", "", ""));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;

  // 空输出指针：显式失败，不崩溃。
  EXPECT_FALSE(fixture.service->ListSnapshots(nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  replication::wal_archive::Manifest manifest;
  EXPECT_FALSE(fixture.service->ListWal(nullptr, nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  EXPECT_FALSE(fixture.service->List(nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;

  // 非法规格前缀：所有需要前缀的操作都在参数校验阶段失败。
  auto bad_fixture = MakeService(PathJoin(case_dir, "objects-bad"), MakeOptions("", "", "../escape"));
  ASSERT_NE(bad_fixture.service, nullptr);
  std::vector<replication::SnapshotArchiveInfo> snapshots;
  EXPECT_FALSE(bad_fixture.service->ArchiveSnapshots(&snapshots, &error));
  EXPECT_NE(error.find("invalid archive_prefix"), std::string::npos) << error;
  EXPECT_FALSE(bad_fixture.service->ArchiveWal(&error));
  EXPECT_NE(error.find("invalid archive_prefix"), std::string::npos) << error;
  ReplicaArchiveInventory inventory;
  EXPECT_FALSE(bad_fixture.service->List(&inventory, &error));
  EXPECT_NE(error.find("invalid archive_prefix"), std::string::npos) << error;

  // 没有对象存储：Enabled()=false，归档/列举/恢复都明确失败。
  ReplicaArchiveService no_store(MakeOptions("", "", ""), nullptr);
  EXPECT_FALSE(no_store.Enabled());
  EXPECT_EQ(std::string(no_store.ObjectStoreKind()), "none");
  EXPECT_FALSE(no_store.ListSnapshots(&snapshots, &error));
  EXPECT_NE(error.find("no object store"), std::string::npos) << error;
  EXPECT_FALSE(no_store.ListWal(&manifest, nullptr, &error));
  const auto dest = TempDir("p4c-service-no-store-dest");
  EXPECT_FALSE(no_store.FetchSnapshot(5, dest, &error));
  EXPECT_FALSE(no_store.FetchWal(dest, &error));
}

TEST(ReplicaArchiveServiceTest, IgnoresNonCanonicalGenerationDirectories) {
  const auto case_dir = TempDir("p4c-service-generations");
  const auto snapshot_dir = PathJoin(case_dir, "snap");
  std::error_code ignored;
  fs::create_directories(snapshot_dir, ignored);

  // 真实写一代合法快照（5）。
  replication::SnapshotStore store(snapshot_dir);
  const std::vector<char> state5 = {'s', 't', 'a', 't', 'e'};
  std::string error;
  ASSERT_TRUE(store.Save(5, 2, state5, &error)) << error;

  // 各种非 canonical / 越界代名目录：即便 MANIFEST+state.bin 齐全也必须被忽略。
  const std::vector<std::string> bogus_names = {"snap-0",      "snap-01",        "snap-x",   "snap-",
                                                "snap-2147483648", "snap--1",  "not-snap", "snap-000000005"};
  for (const auto &name : bogus_names) {
    const auto dir = PathJoin(snapshot_dir, name);
    fs::create_directories(dir, ignored);
    WriteFile(PathJoin(dir, "MANIFEST"), "version=2\nlast_index=1\nlast_term=1\nstate_bytes=1\nstate_crc=00000000\n");
    WriteFile(PathJoin(dir, "state.bin"), "x");
  }

  auto fixture = MakeService(PathJoin(case_dir, "objects"), MakeOptions(snapshot_dir, "", ""));
  ASSERT_NE(fixture.service, nullptr);
  std::vector<replication::SnapshotArchiveInfo> archived;
  ASSERT_TRUE(fixture.service->ArchiveSnapshots(&archived, &error)) << error;
  ASSERT_EQ(archived.size(), 1U);
  EXPECT_EQ(archived[0].index, 5);

  // 快照目录是普通文件（不是目录）：扫描报错而不是静默当空。
  const auto snapshot_file = PathJoin(case_dir, "snap-is-file");
  WriteFile(snapshot_file, "x");
  auto file_fixture = MakeService(PathJoin(case_dir, "objects-file"), MakeOptions(snapshot_file, "", ""));
  ASSERT_NE(file_fixture.service, nullptr);
  archived.clear();
  EXPECT_FALSE(file_fixture.service->ArchiveSnapshots(&archived, &error));
  EXPECT_NE(error.find("not a directory"), std::string::npos) << error;
}

TEST(ReplicaArchiveServiceTest, ListWalRejectsMalformedRemoteManifest) {
  const auto case_dir = TempDir("p4c-service-list-wal");
  auto fixture = MakeService(PathJoin(case_dir, "objects"), MakeOptions("", "", ""));
  ASSERT_NE(fixture.service, nullptr);
  ASSERT_NE(fixture.store, nullptr);
  std::string error;
  const std::string manifest_key = "wal/wal_archive.manifest";

  ASSERT_TRUE(fixture.store->Put(manifest_key, "garbage", 7, &error)) << error;
  ReplicaArchiveInventory inventory;
  EXPECT_FALSE(fixture.service->List(&inventory, &error));
  EXPECT_NE(error.find("remote wal manifest"), std::string::npos) << error;

  // 合法的空清单：List 成功但 manifest_exists=true 且没有任何段。
  const std::string empty_manifest = "format=1\nsegment_count=0\nfirst_index=0\nlast_index=0\ntotal_bytes=0\n";
  ASSERT_TRUE(fixture.store->Put(manifest_key, empty_manifest.data(), empty_manifest.size(), &error)) << error;
  inventory = ReplicaArchiveInventory{};
  EXPECT_TRUE(fixture.service->List(&inventory, &error)) << error;
  EXPECT_TRUE(inventory.wal_manifest_exists);
  EXPECT_TRUE(inventory.wal.segments.empty());
}

//===----------------------------------------------------------------------===//
// P0-2：归档 timeline 与快照/WAL 的一致性集合
//
// 覆盖：
//   1. ArchiveWal 同时上传 wal_timeline.jsonl；manifest 记录 timeline 的
//      文件名/size/crc/index_range/sha256；上传顺序 = 段 → timeline → manifest；
//   2. 归档集合没有 timeline 时 manifest 保持旧格式（兼容），target-index 仍可恢复；
//   3. timeline 损坏 → ArchiveWal 直接失败，一个对象都不发布；
//   4. 半上传（manifest 写失败）→ 远端没有 manifest，Fetch 拒绝（不算完整归档）；
//      修复后重复 ArchiveWal 幂等补齐。
//===----------------------------------------------------------------------===//

TEST(ReplicaArchiveServiceTest, ArchiveWalUploadsTimelineAndManifestRecordsIt) {
  const auto case_dir = TempDir("p0-2-timeline-upload");
  const auto wal = BuildWalFixture("p0-2-timeline-upload-local", 5, 2, 4);
  HookedObjectStore *hooked = nullptr;
  auto fixture = MakeHookedService(
      PathJoin(case_dir, "object-store"),
      MakeOptionsWithTimeline("", wal.archive_dir, wal.timeline_path, "cluster/node-0"), &hooked);
  ASSERT_NE(fixture.service, nullptr);
  ASSERT_NE(hooked, nullptr);
  std::string error;

  ASSERT_TRUE(fixture.service->ArchiveWal(&error)) << error;

  // 1) timeline 对象已上传且逐字节一致。
  const std::string timeline_key = "cluster/node-0/wal/wal_timeline.jsonl";
  bool exists = false;
  ASSERT_TRUE(fixture.store->Exists(timeline_key, &exists, &error)) << error;
  ASSERT_TRUE(exists);
  std::string remote_timeline;
  ASSERT_TRUE(fixture.store->Get(timeline_key, &remote_timeline, &error)) << error;
  const auto local_timeline = ReadAllBytes(wal.timeline_path);
  ASSERT_FALSE(local_timeline.empty());
  EXPECT_EQ(remote_timeline, local_timeline);

  // 2) manifest 记录 timeline 指纹（文件名/bytes/crc32/records/index_range/sha256）。
  std::string manifest_text;
  ASSERT_TRUE(fixture.store->Get("cluster/node-0/wal/wal_archive.manifest", &manifest_text, &error)) << error;
  const auto expected_crc = replication::Crc32(local_timeline.data(), local_timeline.size());
  const auto expected_sha = replication::wal_archive::Sha256Hex(local_timeline.data(), local_timeline.size());
  EXPECT_NE(manifest_text.find("timeline=wal_timeline.jsonl bytes=" + std::to_string(local_timeline.size()) +
                               " crc32=" + Hex32(expected_crc) + " records=5 first_index=1 last_index=5 sha256=" +
                               expected_sha),
            std::string::npos)
      << manifest_text;

  replication::wal_archive::Manifest manifest;
  ASSERT_TRUE(replication::wal_archive::ParseManifest(manifest_text, &manifest, &error)) << error;
  ASSERT_TRUE(manifest.has_timeline);
  EXPECT_EQ(manifest.timeline.file, "wal_timeline.jsonl");
  EXPECT_EQ(manifest.timeline.bytes, static_cast<std::uint64_t>(local_timeline.size()));
  EXPECT_EQ(manifest.timeline.crc32, expected_crc);
  EXPECT_EQ(manifest.timeline.sha256, expected_sha);
  EXPECT_EQ(manifest.timeline.records, 5U);
  EXPECT_EQ(manifest.timeline.first_index, 1);
  EXPECT_EQ(manifest.timeline.last_index, 5);

  // ListWal 暴露同一份指纹（PITR 的只读清单入口）。
  replication::wal_archive::Manifest listed;
  bool manifest_exists = false;
  ASSERT_TRUE(fixture.service->ListWal(&listed, &manifest_exists, &error)) << error;
  ASSERT_TRUE(manifest_exists);
  ASSERT_TRUE(listed.has_timeline);
  EXPECT_EQ(listed.timeline.last_index, 5);

  // 3) 上传顺序：段 → timeline → manifest（manifest 最后发布）。
  const auto &events = hooked->Events();
  ASSERT_EQ(events.size(), 4U);
  EXPECT_EQ(events[0], "putfile:cluster/node-0/wal/wal-000000001.log");
  EXPECT_EQ(events[1], "putfile:cluster/node-0/wal/wal-000000003.log");
  EXPECT_EQ(events[2], "putfile:" + timeline_key);
  EXPECT_EQ(events[3], "put:cluster/node-0/wal/wal_archive.manifest");

  // 4) FetchWal 下载段 + timeline；字节一致且 Verify 通过（清单 == 磁盘集合）。
  const auto fetched = TempDir("p0-2-timeline-fetched");
  ASSERT_TRUE(fixture.service->FetchWal(fetched, &error)) << error;
  EXPECT_EQ(ReadAllBytes(PathJoin(fetched, "wal_timeline.jsonl")), local_timeline);
  replication::wal_archive::Manifest verified;
  ASSERT_TRUE(replication::wal_archive::Verify(fetched, &verified, &error)) << error;
  ASSERT_TRUE(verified.has_timeline);
  EXPECT_EQ(verified.timeline.records, 5U);
  EXPECT_EQ(verified.timeline.last_index, 5);

  // 5) 远端 timeline 被篡改 → FetchWal 以 timeline checksum 错误拒绝（不静默降级）。
  const std::string tampered = local_timeline + "{\"index\":99,\"term\":9,\"ts_ms\":1}\n";
  ASSERT_TRUE(fixture.store->Put(timeline_key, tampered.data(), tampered.size(), &error)) << error;
  const auto fetched_tampered = TempDir("p0-2-timeline-fetched-tampered");
  EXPECT_FALSE(fixture.service->FetchWal(fetched_tampered, &error));
  EXPECT_NE(error.find("timeline"), std::string::npos) << error;
  EXPECT_NE(error.find("checksum mismatch"), std::string::npos) << error;
}

TEST(ReplicaArchiveServiceTest, ArchiveWalWithoutTimelineKeepsManifestCompatible) {
  const auto case_dir = TempDir("p0-2-no-timeline");
  const auto wal = BuildWalFixture("p0-2-no-timeline-local", 5, 2, 4);
  auto fixture =
      MakeService(PathJoin(case_dir, "object-store"), MakeOptions("", wal.archive_dir, "cluster/node-1"));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;

  ASSERT_TRUE(fixture.service->ArchiveWal(&error)) << error;

  // 没有配置 timeline = 归档集合仍是旧格式（manifest 无 timeline= 行），保持兼容。
  std::string manifest_text;
  ASSERT_TRUE(fixture.store->Get("cluster/node-1/wal/wal_archive.manifest", &manifest_text, &error)) << error;
  EXPECT_EQ(manifest_text.find("timeline="), std::string::npos) << manifest_text;
  replication::wal_archive::Manifest manifest;
  ASSERT_TRUE(replication::wal_archive::ParseManifest(manifest_text, &manifest, &error)) << error;
  EXPECT_FALSE(manifest.has_timeline);

  replication::wal_archive::Manifest listed;
  bool manifest_exists = false;
  ASSERT_TRUE(fixture.service->ListWal(&listed, &manifest_exists, &error)) << error;
  EXPECT_TRUE(manifest_exists);
  EXPECT_FALSE(listed.has_timeline);

  // target-index 恢复不受影响：FetchWal 成功且不落地 timeline 文件。
  const auto fetched = TempDir("p0-2-no-timeline-fetched");
  ASSERT_TRUE(fixture.service->FetchWal(fetched, &error)) << error;
  EXPECT_FALSE(fs::exists(PathJoin(fetched, "wal_timeline.jsonl")));
  std::vector<replication::wal_archive::RecordInfo> records;
  ASSERT_TRUE(replication::wal_archive::ScanRecords(fetched, 1, 4, &records, &error)) << error;
  EXPECT_EQ(records.size(), 4U);
}

TEST(ReplicaArchiveServiceTest, ArchiveWalRejectsCorruptTimelineWithoutPublishing) {
  const auto case_dir = TempDir("p0-2-bad-timeline");
  const auto wal = BuildWalFixture("p0-2-bad-timeline-local", 5, 2, 4);
  {
    std::ofstream append(wal.timeline_path, std::ios::binary | std::ios::app);
    append << "this-is-not-a-timeline-record\n";
  }
  HookedObjectStore *hooked = nullptr;
  auto fixture = MakeHookedService(
      PathJoin(case_dir, "object-store"),
      MakeOptionsWithTimeline("", wal.archive_dir, wal.timeline_path, "cluster/node-2"), &hooked);
  ASSERT_NE(fixture.service, nullptr);
  ASSERT_NE(hooked, nullptr);
  std::string error;

  EXPECT_FALSE(fixture.service->ArchiveWal(&error));
  EXPECT_NE(error.find("corrupt wal timeline"), std::string::npos) << error;

  // 一个对象都没上传（manifest 不会发布；不存在"半套归档"）。
  EXPECT_TRUE(hooked->Events().empty());
  bool exists = false;
  ASSERT_TRUE(fixture.store->Exists("cluster/node-2/wal/wal_archive.manifest", &exists, &error)) << error;
  EXPECT_FALSE(exists);
  ASSERT_TRUE(fixture.store->Exists("cluster/node-2/wal/wal-000000001.log", &exists, &error)) << error;
  EXPECT_FALSE(exists);
  ASSERT_TRUE(fixture.store->Exists("cluster/node-2/wal/wal_timeline.jsonl", &exists, &error)) << error;
  EXPECT_FALSE(exists);
}

TEST(ReplicaArchiveServiceTest, ArchiveWalHalfUploadKeepsManifestUnpublished) {
  const auto case_dir = TempDir("p0-2-half-upload");
  const auto wal = BuildWalFixture("p0-2-half-upload-local", 5, 2, 4);
  HookedObjectStore *hooked = nullptr;
  auto fixture = MakeHookedService(
      PathJoin(case_dir, "object-store"),
      MakeOptionsWithTimeline("", wal.archive_dir, wal.timeline_path, "cluster/node-3"), &hooked);
  ASSERT_NE(fixture.service, nullptr);
  ASSERT_NE(hooked, nullptr);
  const std::string prefix = "cluster/node-3/wal";
  std::string error;

  // 模拟"断网/半上传"：段与 timeline 都传成功，manifest 的 Put 失败。
  hooked->FailPutsEndingWith("/wal_archive.manifest");
  EXPECT_FALSE(fixture.service->ArchiveWal(&error));
  EXPECT_NE(error.find("manifest"), std::string::npos) << error;

  // 段 + timeline 已在远端，但 manifest 不存在 = 归档集合未发布。
  bool exists = false;
  ASSERT_TRUE(fixture.store->Exists(prefix + "/wal-000000001.log", &exists, &error)) << error;
  EXPECT_TRUE(exists);
  ASSERT_TRUE(fixture.store->Exists(prefix + "/wal_timeline.jsonl", &exists, &error)) << error;
  EXPECT_TRUE(exists);
  ASSERT_TRUE(fixture.store->Exists(prefix + "/wal_archive.manifest", &exists, &error)) << error;
  EXPECT_FALSE(exists);

  replication::wal_archive::Manifest manifest;
  bool manifest_exists = true;
  ASSERT_TRUE(fixture.service->ListWal(&manifest, &manifest_exists, &error)) << error;
  EXPECT_FALSE(manifest_exists);
  EXPECT_FALSE(manifest.has_timeline);

  // Fetch 只认已发布的 manifest：半上传集合被拒绝。
  const auto fetched_half = TempDir("p0-2-half-upload-fetched");
  EXPECT_FALSE(replication::wal_archive::FetchFrom(fixture.store.get(), prefix, fetched_half, &error));
  EXPECT_NE(error.find("not found"), std::string::npos) << error;

  // 注入解除后重试：幂等补齐，归档集合完整可恢复（含 timeline）。
  hooked->ClearFailures();
  ASSERT_TRUE(fixture.service->ArchiveWal(&error)) << error;
  const auto fetched = TempDir("p0-2-half-upload-repaired");
  ASSERT_TRUE(fixture.service->FetchWal(fetched, &error)) << error;
  EXPECT_EQ(ReadAllBytes(PathJoin(fetched, "wal_timeline.jsonl")), ReadAllBytes(wal.timeline_path));
  replication::wal_archive::Manifest verified;
  ASSERT_TRUE(replication::wal_archive::Verify(fetched, &verified, &error)) << error;
  ASSERT_TRUE(verified.has_timeline);
}

TEST(ReplicaArchiveServiceTest, FetchWalRejectsMissingTimelineObject) {
  const auto case_dir = TempDir("p0-2-missing-timeline");
  const auto wal = BuildWalFixture("p0-2-missing-timeline-local", 5, 2, 4);
  auto fixture = MakeService(
      PathJoin(case_dir, "object-store"),
      MakeOptionsWithTimeline("", wal.archive_dir, wal.timeline_path, "cluster/node-4"));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;

  ASSERT_TRUE(fixture.service->ArchiveWal(&error)) << error;
  ASSERT_TRUE(fixture.store->Delete("cluster/node-4/wal/wal_timeline.jsonl", &error)) << error;

  // manifest 记录了 timeline，但对象缺失 = 归档集合不完整 → 明确报错（PITR 归 3）。
  const auto fetched = TempDir("p0-2-missing-timeline-fetched");
  EXPECT_FALSE(fixture.service->FetchWal(fetched, &error));
  EXPECT_NE(error.find("timeline"), std::string::npos) << error;
  EXPECT_NE(error.find("missing"), std::string::npos) << error;
}

#if !defined(_WIN32)

TEST(ReplicaArchiveServiceTest, PosixSnapshotDirectoryFailures) {
  if (RunningAsRoot()) {
    GTEST_SKIP() << "chmod 故障注入在 root 下无效";
  }
  const auto case_dir = TempDir("p4c-service-posix");
  const auto snapshot_dir = PathJoin(case_dir, "snap");
  std::error_code ignored;
  fs::create_directories(snapshot_dir, ignored);
  auto fixture = MakeService(PathJoin(case_dir, "objects"), MakeOptions(snapshot_dir, "", ""));
  ASSERT_NE(fixture.service, nullptr);
  std::string error;

  // 目录不可读：directory_iterator 打不开。
  ASSERT_TRUE(ChmodPath(snapshot_dir, 0000));
  std::vector<replication::SnapshotArchiveInfo> archived;
  EXPECT_FALSE(fixture.service->ArchiveSnapshots(&archived, &error));
  EXPECT_NE(error.find("cannot read snapshot directory"), std::string::npos) << error;
  ASSERT_TRUE(ChmodPath(snapshot_dir, 0755));

  // 父目录不可搜索：stat 快照目录失败。
  const auto nested_parent = PathJoin(case_dir, "nested");
  fs::create_directories(nested_parent, ignored);
  auto nested = MakeService(PathJoin(case_dir, "objects-nested"), MakeOptions(PathJoin(nested_parent, "snap"), "", ""));
  ASSERT_NE(nested.service, nullptr);
  ASSERT_TRUE(ChmodPath(nested_parent, 0000));
  archived.clear();
  EXPECT_FALSE(nested.service->ArchiveSnapshots(&archived, &error));
  EXPECT_NE(error.find("cannot stat snapshot directory"), std::string::npos) << error;
  ASSERT_TRUE(ChmodPath(nested_parent, 0755));
}

#endif  // !defined(_WIN32)

}  // namespace

}  // namespace bustub::replica
