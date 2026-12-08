//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_archiver_test.cpp
//
// Identification: test/replica/snapshot_archiver_test.cpp
//
// Phase 6 S2：快照归档器单元测试（真实 SnapshotStore ⇄ 真实 LocalObjectStore）。
//
// 覆盖：
//   - 真实 SnapshotStore 生成 2 代 → ArchiveGeneration → ListArchived → FetchGeneration
//     到空目录 → SnapshotStore 加载 + 文件逐字节校验（含远端 MANIFEST/state.bin 逐字节复制）；
//   - 重复归档幂等（不重复上传、created_at 保留）且远端篡改后可重传修复；
//   - 缺对象（state.bin / MANIFEST / ARCHIVE_META / 本地代）→ not found 分类；
//   - CRC 篡改（state.bin bit rot / ARCHIVE_META 不一致）→ Fetch/Verify 报 checksum mismatch，
//     不落地半代；
//   - 路径越界（key_prefix 含 `..` / 绝对路径 / 反斜杠 / 重复分隔符）与非法 index 被拒绝；
//   - key_prefix 命名空间隔离 + Fetch 拒绝覆盖已存在目标。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "gtest/gtest.h"
#include "replication/crc32.h"
#include "replication/filesystem_retry.h"
#include "replication/object_store.h"
#include "replication/snapshot_archiver.h"
#include "replication/snapshot_store.h"

namespace bustub::replication {

namespace {

namespace fs = std::filesystem;

auto ProcessId() -> unsigned long {
#if defined(_WIN32)
  return static_cast<unsigned long>(::_getpid());
#else
  return static_cast<unsigned long>(::getpid());
#endif
}

/** 临时目录按进程隔离：同一二进制在 CI 里并行/重复跑时避免互相 remove_all。 */
auto TempDir(const std::string &name) -> std::string {
  static const auto root =
      fs::temp_directory_path() / ("bustub_snapshot_archiver_test_p" + std::to_string(ProcessId()));
  const auto dir = root / name;
  // Windows 上 remove_all 可能与 AV/索引器的瞬时目录句柄冲突；复用生产发布路径同一份
  // 有限重试 helper，避免残留旧一代让用例偶发失败（Linux 仍是单次调用语义）。
  std::error_code ignored;
  file::RemoveAllWithRetry(dir, &ignored);
  fs::create_directories(dir, ignored);
  return dir.string();
}

/**
 * 夹具构造用 Save 包装（Windows-only 有限重试）。
 *
 * snapshot_archiver_test 的夹具要先真实写两代 SnapshotStore；Windows 上 SnapshotStore::Save
 * 的目录发布 rename 会与 AV/索引器瞬时冲突（P6-R09），而 snapshot_store.cpp 属冻结的
 * disk 格式文件（只有 3×10ms 重试，不能改）。这里只在测试侧补一层 10–50ms 退避的有限重试：
 * Save 失败不会发布半代（发布是原子 rename），重试幂等；Linux 保持单次调用、不改被测量语义。
 */
auto SaveFixtureWithRetry(SnapshotStore *store, int last_index, int last_term, const std::vector<char> &state,
                          std::string *error) -> bool {
#if defined(_WIN32)
  constexpr int kAttempts = 6;
  for (int attempt = 1; attempt <= kAttempts; ++attempt) {
    std::string detail;
    if (store->Save(last_index, last_term, state, &detail)) {
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }
    if (error != nullptr) {
      *error = detail;
    }
    if (attempt < kAttempts) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10 * attempt));  // 10/20/30/40/50ms
    }
  }
  return false;
#else
  return store->Save(last_index, last_term, state, error);
#endif
}

/** 把绝对目录路径转成 file URI（Windows 盘符 → file:///C:/...）。 */
auto PathToFileUri(const std::string &path) -> std::string {
  const auto generic = fs::path(path).generic_string();
  if (generic.size() >= 2 && generic[1] == ':') {
    return "file:///" + generic;
  }
  return "file://" + generic;
}

auto MakeLocalStore(const std::string &root) -> std::unique_ptr<ObjectStore> {
  std::string error;
  auto store = MakeObjectStore(PathToFileUri(root), &error);
  EXPECT_NE(store, nullptr) << error;
  return store;
}

auto MakeBytes(std::size_t size, std::uint32_t seed) -> std::vector<char> {
  std::vector<char> content(size);
  for (std::size_t i = 0; i < size; ++i) {
    content[i] = static_cast<char>((i * 131U + seed * 31U + 7U) & 0xFFU);
  }
  return content;
}

auto AsString(const std::vector<char> &bytes) -> std::string { return {bytes.begin(), bytes.end()}; }

auto HexCrc(std::uint32_t crc) -> std::string {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "%08x", crc);
  return {buffer};
}

auto ReadAll(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

auto WriteAll(const std::string &path, const std::string &data) -> bool {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(data.data(), static_cast<std::streamsize>(data.size()));
  return static_cast<bool>(output);
}

auto GenerationFile(const std::string &snapshot_dir, int index, const char *name) -> std::string {
  return (fs::path(snapshot_dir) / ("snap-" + std::to_string(index)) / name).string();
}

auto ReadObject(ObjectStore *store, const std::string &key, std::string *data, std::string *error) -> bool {
  return store->Get(key, data, error);
}

auto PutObject(ObjectStore *store, const std::string &key, const std::string &data, std::string *error) -> bool {
  return store->Put(key, data.data(), data.size(), error);
}

/** 构造真实 SnapshotStore，并写入两代（5/term2、9/term4）。返回 state 字节用于逐字节校验。 */
void BuildTwoGenerations(const std::string &snapshot_dir, std::vector<char> *state5, std::vector<char> *state9) {
  SnapshotStore store(snapshot_dir);
  std::string error;
  *state5 = MakeBytes(3007, 5);
  *state9 = MakeBytes(9007, 9);
  ASSERT_TRUE(SaveFixtureWithRetry(&store, 5, 2, *state5, &error)) << error;
  ASSERT_TRUE(SaveFixtureWithRetry(&store, 9, 4, *state9, &error)) << error;
  ASSERT_EQ(store.GenerationCount(), 2U);
  int latest_index = 0;
  int latest_term = 0;
  std::vector<char> latest_state;
  ASSERT_TRUE(store.Load(&latest_index, &latest_term, &latest_state, &error)) << error;
  EXPECT_EQ(latest_index, 9);
  EXPECT_EQ(latest_term, 4);
}

}  // namespace

// ─────────────────────── 两代归档 → List → Fetch → 逐字节校验 ───────────────────────

TEST(SnapshotArchiverTest, ArchiveListFetchTwoGenerationsRoundTrip) {
  const auto root = TempDir("roundtrip");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  const auto object_root = (fs::path(root) / "objects").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));

  auto object_store = MakeLocalStore(object_root);
  ASSERT_NE(object_store, nullptr);
  std::string error;
  SnapshotArchiver archiver(snapshot_dir, object_store.get());
  EXPECT_EQ(archiver.ArchivedGenerationPrefix(5), "snapshots/snap-5");

  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  ASSERT_TRUE(archiver.ArchiveGeneration(9, &error)) << error;

  // 1) 远端对象 = 本地文件逐字节复制（MANIFEST/state.bin），且 ARCHIVE_META 字段齐全。
  for (const int index : {5, 9}) {
    const auto prefix = archiver.ArchivedGenerationPrefix(index);
    std::string remote_manifest;
    std::string remote_state;
    ASSERT_TRUE(ReadObject(object_store.get(), prefix + "/MANIFEST", &remote_manifest, &error)) << error;
    ASSERT_TRUE(ReadObject(object_store.get(), prefix + "/state.bin", &remote_state, &error)) << error;
    EXPECT_EQ(remote_manifest, ReadAll(GenerationFile(snapshot_dir, index, "MANIFEST")));
    EXPECT_EQ(remote_state, ReadAll(GenerationFile(snapshot_dir, index, "state.bin")));

    std::string meta_text;
    ASSERT_TRUE(ReadObject(object_store.get(), prefix + "/ARCHIVE_META", &meta_text, &error)) << error;
    const auto &state = index == 5 ? state5 : state9;
    EXPECT_NE(meta_text.find("version=1\n"), std::string::npos);
    EXPECT_NE(meta_text.find("index=" + std::to_string(index) + "\n"), std::string::npos);
    EXPECT_NE(meta_text.find("bytes=" + std::to_string(state.size()) + "\n"), std::string::npos);
    EXPECT_NE(meta_text.find("state_crc=" + HexCrc(Crc32(state.data(), state.size())) + "\n"), std::string::npos);
    EXPECT_NE(meta_text.find("created_at="), std::string::npos);
  }

  // 2) ListArchived：两代、升序、字段与本地 MANIFEST 一致。
  std::vector<SnapshotArchiveInfo> archived;
  ASSERT_TRUE(archiver.ListArchived(&archived, &error)) << error;
  ASSERT_EQ(archived.size(), 2U);
  EXPECT_EQ(archived[0].index, 5);
  EXPECT_EQ(archived[0].term, 2);
  EXPECT_EQ(archived[0].version, SnapshotArchiver::kArchiveFormatVersion);
  EXPECT_EQ(archived[0].state_bytes, state5.size());
  EXPECT_EQ(archived[0].state_crc, Crc32(state5.data(), state5.size()));
  EXPECT_GT(archived[0].created_at_ms, 0);
  EXPECT_GT(archived[0].object_bytes, 0U);
  EXPECT_EQ(archived[1].index, 9);
  EXPECT_EQ(archived[1].term, 4);
  EXPECT_EQ(archived[1].state_bytes, state9.size());
  EXPECT_EQ(archived[1].state_crc, Crc32(state9.data(), state9.size()));

  // 3) Verify / VerifyAll。
  ASSERT_TRUE(archiver.Verify(5, &error)) << error;
  ASSERT_TRUE(archiver.Verify(9, &error)) << error;
  ASSERT_TRUE(archiver.VerifyAll(&error)) << error;

  // 4) Fetch 到空目录 → SnapshotStore 布局 + 文件逐字节一致。
  const auto fetch_dir = TempDir("roundtrip-fetch");
  ASSERT_TRUE(archiver.FetchGeneration(5, fetch_dir, &error)) << error;
  ASSERT_TRUE(archiver.FetchGeneration(9, fetch_dir, &error)) << error;
  for (const int index : {5, 9}) {
    EXPECT_EQ(ReadAll(GenerationFile(fetch_dir, index, "MANIFEST")),
              ReadAll(GenerationFile(snapshot_dir, index, "MANIFEST")))
        << "snap-" << index << " MANIFEST 必须逐字节一致";
    EXPECT_EQ(ReadAll(GenerationFile(fetch_dir, index, "state.bin")),
              ReadAll(GenerationFile(snapshot_dir, index, "state.bin")))
        << "snap-" << index << " state.bin 必须逐字节一致";
  }
  SnapshotStore restored(fetch_dir);
  ASSERT_EQ(restored.GenerationCount(), 2U);
  int loaded_index = 0;
  int loaded_term = 0;
  std::vector<char> loaded_state;
  ASSERT_TRUE(restored.Load(&loaded_index, &loaded_term, &loaded_state, &error)) << error;
  EXPECT_EQ(loaded_index, 9);
  EXPECT_EQ(loaded_term, 4);
  EXPECT_EQ(loaded_state, state9);
  std::string latest_state_path;
  ASSERT_TRUE(restored.LatestStatePath(&loaded_index, &loaded_term, &latest_state_path, &error)) << error;
  EXPECT_EQ(loaded_index, 9);
  EXPECT_EQ(ReadAll(latest_state_path), AsString(state9));

  // 5) Fetch 拒绝覆盖已存在的一代；目标不是目录时也报错。
  EXPECT_FALSE(archiver.FetchGeneration(5, fetch_dir, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo);
  const auto not_a_directory = (fs::path(root) / "not-a-directory").string();
  ASSERT_TRUE(WriteAll(not_a_directory, "x"));
  EXPECT_FALSE(archiver.FetchGeneration(5, not_a_directory, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo);
}

// ───────────────────────────── 重复归档：幂等 + 修复 ─────────────────────────────

TEST(SnapshotArchiverTest, DuplicateArchiveIsIdempotentAndRepairsCorruption) {
  const auto root = TempDir("duplicate");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  const auto object_root = (fs::path(root) / "objects").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));

  auto object_store = MakeLocalStore(object_root);
  ASSERT_NE(object_store, nullptr);
  std::string error;
  SnapshotArchiver archiver(snapshot_dir, object_store.get());

  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  std::vector<SnapshotArchiveInfo> first_list;
  ASSERT_TRUE(archiver.ListArchived(&first_list, &error)) << error;
  ASSERT_EQ(first_list.size(), 1U);
  const auto first_created_at = first_list[0].created_at_ms;

  // 同代第二次归档：幂等成功，不重传（created_at 保留），对象数仍为 3。
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  std::vector<SnapshotArchiveInfo> second_list;
  ASSERT_TRUE(archiver.ListArchived(&second_list, &error)) << error;
  ASSERT_EQ(second_list.size(), 1U);
  EXPECT_EQ(second_list[0].created_at_ms, first_created_at);
  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(object_store->List(archiver.ArchivedGenerationPrefix(5), &objects, &error)) << error;
  EXPECT_EQ(objects.size(), 3U) << "重复归档不应产生重复对象";

  // 远端 state.bin 被篡改：Verify/Fetch 必须报 checksum；再次归档应重传修复。
  const auto state_key = archiver.ArchivedGenerationPrefix(5) + "/state.bin";
  std::string remote_state;
  ASSERT_TRUE(ReadObject(object_store.get(), state_key, &remote_state, &error)) << error;
  ASSERT_EQ(remote_state.size(), state5.size());
  remote_state[remote_state.size() / 2] = static_cast<char>(remote_state[remote_state.size() / 2] ^ 0x5A);
  ASSERT_TRUE(PutObject(object_store.get(), state_key, remote_state, &error)) << error;
  const auto fetch_dir = TempDir("duplicate-fetch");
  EXPECT_FALSE(archiver.Verify(5, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum);
  EXPECT_FALSE(archiver.FetchGeneration(5, fetch_dir, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum);
  EXPECT_FALSE(fs::exists(fs::path(fetch_dir) / "snap-5")) << "校验失败不得发布半代";

  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  ASSERT_TRUE(archiver.Verify(5, &error)) << error;
  std::vector<SnapshotArchiveInfo> repaired_list;
  ASSERT_TRUE(archiver.ListArchived(&repaired_list, &error)) << error;
  ASSERT_EQ(repaired_list.size(), 1U);
  EXPECT_EQ(repaired_list[0].state_crc, Crc32(state5.data(), state5.size()));
  const auto repaired_fetch_dir = TempDir("duplicate-fetch-repaired");
  ASSERT_TRUE(archiver.FetchGeneration(5, repaired_fetch_dir, &error)) << error;
  EXPECT_EQ(ReadAll(GenerationFile(repaired_fetch_dir, 5, "state.bin")), AsString(state5));
}

// ───────────────────────────── 缺对象 / 缺本地代 ─────────────────────────────

TEST(SnapshotArchiverTest, MissingObjectsAreReportedAsNotFound) {
  const auto root = TempDir("missing");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  const auto object_root = (fs::path(root) / "objects").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));

  auto object_store = MakeLocalStore(object_root);
  ASSERT_NE(object_store, nullptr);
  std::string error;
  SnapshotArchiver archiver(snapshot_dir, object_store.get());
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  const auto prefix = archiver.ArchivedGenerationPrefix(5);

  // 缺 state.bin：Fetch/Verify 都是 not found，且不落地任何一代。
  ASSERT_TRUE(object_store->Delete(prefix + "/state.bin", &error)) << error;
  EXPECT_FALSE(archiver.Verify(5, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  const auto fetch_dir = TempDir("missing-fetch");
  EXPECT_FALSE(archiver.FetchGeneration(5, fetch_dir, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  EXPECT_FALSE(fs::exists(fs::path(fetch_dir) / "snap-5"));
  EXPECT_TRUE(fs::is_empty(fetch_dir));

  // 重新归档可修复缺 state.bin。
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  ASSERT_TRUE(archiver.Verify(5, &error)) << error;

  // 缺 MANIFEST：not found；重新归档修复。
  ASSERT_TRUE(object_store->Delete(prefix + "/MANIFEST", &error)) << error;
  EXPECT_FALSE(archiver.Verify(5, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  ASSERT_TRUE(archiver.Verify(5, &error)) << error;

  // 缺 ARCHIVE_META：List 忽略、Verify/Fetch 都是 not found。
  ASSERT_TRUE(object_store->Delete(prefix + "/ARCHIVE_META", &error)) << error;
  std::vector<SnapshotArchiveInfo> archived;
  ASSERT_TRUE(archiver.ListArchived(&archived, &error)) << error;
  EXPECT_TRUE(archived.empty()) << "半截归档不应出现在 ListArchived";
  EXPECT_FALSE(archiver.Verify(5, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  const auto fetch_dir2 = TempDir("missing-fetch-2");
  EXPECT_FALSE(archiver.FetchGeneration(5, fetch_dir2, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  EXPECT_FALSE(fs::exists(fs::path(fetch_dir2) / "snap-5"));

  // 本地没有这一代：归档 = not found；远端也不应存在该代对象。
  const auto missing_fetch_dir = TempDir("missing-local-fetch");
  EXPECT_FALSE(archiver.ArchiveGeneration(42, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(object_store->List(archiver.ArchivedGenerationPrefix(42), &objects, &error)) << error;
  EXPECT_TRUE(objects.empty());
  EXPECT_FALSE(archiver.FetchGeneration(42, missing_fetch_dir, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
}

// ───────────────────────────── CRC / 元数据篡改 ─────────────────────────────

TEST(SnapshotArchiverTest, TamperedArchivesAreRejectedAndRepaired) {
  const auto root = TempDir("tamper");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  const auto object_root = (fs::path(root) / "objects").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));

  auto object_store = MakeLocalStore(object_root);
  ASSERT_NE(object_store, nullptr);
  std::string error;
  SnapshotArchiver archiver(snapshot_dir, object_store.get());
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  const auto prefix = archiver.ArchivedGenerationPrefix(5);

  // 1) state.bin bit rot：大小不变、CRC 变 → checksum mismatch，Fetch 不落地。
  const auto state_key = prefix + "/state.bin";
  std::string remote_state;
  ASSERT_TRUE(ReadObject(object_store.get(), state_key, &remote_state, &error)) << error;
  ASSERT_EQ(remote_state.size(), state5.size());
  remote_state.front() = static_cast<char>(remote_state.front() ^ 0xFF);
  ASSERT_TRUE(PutObject(object_store.get(), state_key, remote_state, &error)) << error;
  EXPECT_FALSE(archiver.Verify(5, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum) << error;
  EXPECT_FALSE(IsObjectNotFound(error));
  const auto fetch_dir = TempDir("tamper-fetch");
  EXPECT_FALSE(archiver.FetchGeneration(5, fetch_dir, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum) << error;
  EXPECT_FALSE(fs::exists(fs::path(fetch_dir) / "snap-5"));
  EXPECT_TRUE(fs::is_empty(fetch_dir)) << "失败后 staging 必须清理";

  // 2) 重传修复 state.bin 后，再篡改 ARCHIVE_META 的 bytes：元数据与 MANIFEST 不一致 = checksum。
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  ASSERT_TRUE(archiver.Verify(5, &error)) << error;
  std::vector<SnapshotArchiveInfo> archived;
  ASSERT_TRUE(archiver.ListArchived(&archived, &error)) << error;
  ASSERT_EQ(archived.size(), 1U);
  std::string meta_text;
  ASSERT_TRUE(ReadObject(object_store.get(), prefix + "/ARCHIVE_META", &meta_text, &error)) << error;
  const auto bytes_line = "bytes=" + std::to_string(state5.size()) + "\n";
  const auto bytes_position = meta_text.find(bytes_line);
  ASSERT_NE(bytes_position, std::string::npos) << meta_text;
  meta_text.replace(bytes_position, bytes_line.size(),
                    "bytes=" + std::to_string(state5.size() + 1) + "\n");
  ASSERT_TRUE(PutObject(object_store.get(), prefix + "/ARCHIVE_META", meta_text, &error)) << error;
  EXPECT_FALSE(archiver.Verify(5, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum) << error;
  const auto fetch_dir2 = TempDir("tamper-fetch-2");
  EXPECT_FALSE(archiver.FetchGeneration(5, fetch_dir2, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum) << error;
  EXPECT_FALSE(fs::exists(fs::path(fetch_dir2) / "snap-5"));

  // 3) 修复后逐字节可用。
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  ASSERT_TRUE(archiver.Verify(5, &error)) << error;
  const auto fetch_dir3 = TempDir("tamper-fetch-3");
  ASSERT_TRUE(archiver.FetchGeneration(5, fetch_dir3, &error)) << error;
  EXPECT_EQ(ReadAll(GenerationFile(fetch_dir3, 5, "MANIFEST")),
            ReadAll(GenerationFile(snapshot_dir, 5, "MANIFEST")));
  EXPECT_EQ(ReadAll(GenerationFile(fetch_dir3, 5, "state.bin")), AsString(state5));
}

// ─────────────────────── key_prefix 命名空间 / 路径越界 / 非法参数 ───────────────────────

TEST(SnapshotArchiverTest, KeyPrefixIsolationAndPathTraversalAreRejected) {
  const auto root = TempDir("prefix");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  const auto object_root = (fs::path(root) / "objects").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));

  auto object_store = MakeLocalStore(object_root);
  ASSERT_NE(object_store, nullptr);
  std::string error;

  // 合法前缀：布局 = <prefix>/snapshots/snap-<index>/...，默认实例看不到它。
  SnapshotArchiverOptions prefixed_options;
  prefixed_options.key_prefix = "node-0";
  SnapshotArchiver prefixed(snapshot_dir, object_store.get(), prefixed_options);
  ASSERT_TRUE(prefixed.ArchiveGeneration(5, &error)) << error;
  for (const char *name : {"MANIFEST", "state.bin", "ARCHIVE_META"}) {
    bool exists = false;
    ASSERT_TRUE(object_store->Exists("node-0/snapshots/snap-5/" + std::string(name), &exists, &error)) << error;
    EXPECT_TRUE(exists) << name;
  }
  std::vector<SnapshotArchiveInfo> prefixed_list;
  ASSERT_TRUE(prefixed.ListArchived(&prefixed_list, &error)) << error;
  ASSERT_EQ(prefixed_list.size(), 1U);
  EXPECT_EQ(prefixed_list[0].index, 5);
  const auto prefixed_fetch_dir = TempDir("prefix-fetch");
  ASSERT_TRUE(prefixed.FetchGeneration(5, prefixed_fetch_dir, &error)) << error;
  EXPECT_EQ(ReadAll(GenerationFile(prefixed_fetch_dir, 5, "state.bin")), AsString(state5));

  SnapshotArchiver plain(snapshot_dir, object_store.get());
  std::vector<SnapshotArchiveInfo> plain_list;
  ASSERT_TRUE(plain.ListArchived(&plain_list, &error)) << error;
  EXPECT_TRUE(plain_list.empty()) << "无前缀实例不得看到 node-0/ 下的归档";

  // 非法 index：所有带 index 的操作都必须拒绝（io error，而不是 not found）。
  for (const int bad_index : {0, -1, -7}) {
    const auto bad_fetch_dir = TempDir("bad-index-fetch");
    EXPECT_FALSE(plain.ArchiveGeneration(bad_index, &error));
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << error;
    EXPECT_FALSE(IsObjectNotFound(error));
    EXPECT_FALSE(plain.FetchGeneration(bad_index, bad_fetch_dir, &error));
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << error;
    EXPECT_FALSE(plain.Verify(bad_index, &error));
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << error;
  }

  // 路径越界：key_prefix 里的 `..` / 绝对路径 / 反斜杠 / 重复分隔符一律拒绝，
  // 且不得在对象存储根之外产生任何文件。
  const std::vector<std::string> invalid_prefixes = {
      "..", "../escape", "a/../b", "/absolute", "node-0\\windows", "a//b", "escape/../../out"};
  for (const auto &prefix : invalid_prefixes) {
    SnapshotArchiverOptions options;
    options.key_prefix = prefix;
    SnapshotArchiver bad(snapshot_dir, object_store.get(), options);
    std::vector<SnapshotArchiveInfo> bad_list;
    const auto bad_fetch_dir = TempDir("bad-prefix-fetch");
    EXPECT_FALSE(bad.ArchiveGeneration(5, &error)) << "prefix=" << prefix;
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << "prefix=" << prefix << ": " << error;
    EXPECT_FALSE(bad.ListArchived(&bad_list, &error)) << "prefix=" << prefix;
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << "prefix=" << prefix << ": " << error;
    EXPECT_FALSE(bad.FetchGeneration(5, bad_fetch_dir, &error)) << "prefix=" << prefix;
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << "prefix=" << prefix << ": " << error;
    EXPECT_FALSE(bad.Verify(5, &error)) << "prefix=" << prefix;
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << "prefix=" << prefix << ": " << error;
    EXPECT_FALSE(fs::exists(fs::path(bad_fetch_dir) / "snap-5"));
  }
  EXPECT_FALSE(fs::exists(fs::path(root) / "escape"));
  EXPECT_FALSE(fs::exists(fs::path(root) / "out"));
  EXPECT_FALSE(fs::exists(fs::path(object_root).parent_path() / "escape"));

  // 对象存储里只有合法前缀的 3 个对象与默认前缀断言（上面默认实例未归档任何代）。
  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(object_store->List("", &objects, &error)) << error;
  EXPECT_EQ(objects.size(), 3U);
  for (const auto &object : objects) {
    EXPECT_EQ(object.key.rfind("node-0/snapshots/snap-5/", 0), 0U) << object.key;
  }
}

// ─────────────────────── 不支持的对象存储：错误分类原样透传 ───────────────────────

TEST(SnapshotArchiverTest, UnsupportedObjectStoreIsClassified) {
  const auto root = TempDir("unsupported");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));

  auto unsupported = MakeUnsupportedObjectStore("s3://bucket/prefix", "s3 is not available in this build");
  ASSERT_NE(unsupported, nullptr);
  SnapshotArchiver archiver(snapshot_dir, unsupported.get());
  std::string error;
  std::vector<SnapshotArchiveInfo> archived;
  EXPECT_FALSE(archiver.ArchiveGeneration(5, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported) << error;
  EXPECT_FALSE(archiver.ListArchived(&archived, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported) << error;
  const auto fetch_dir = TempDir("unsupported-fetch");
  EXPECT_FALSE(archiver.FetchGeneration(5, fetch_dir, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported) << error;
  EXPECT_FALSE(archiver.Verify(5, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported) << error;
  EXPECT_TRUE(fs::is_empty(fetch_dir));
}

//===----------------------------------------------------------------------===//
// P4c：真实错误路径（缺依赖 / 本地与远端元数据损坏 / 列举过滤 / 下载失败）
//===----------------------------------------------------------------------===//

namespace {

/** 构造合法的 ARCHIVE_META 文本（与生产 FormatArchiveMeta 同字段顺序/语义）。 */
auto ValidMetaText(int index, int term, std::uint64_t bytes, std::uint32_t crc, std::int64_t created_at) -> std::string {
  return "version=1\nindex=" + std::to_string(index) + "\nterm=" + std::to_string(term) +
         "\nbytes=" + std::to_string(bytes) + "\nstate_crc=" + HexCrc(crc) +
         "\ncreated_at=" + std::to_string(created_at) + "\n";
}

/** 构造合法的本地 SnapshotStore v2 MANIFEST 文本。 */
auto ValidLocalManifest(int index, int term, std::uint64_t bytes, std::uint32_t crc) -> std::string {
  return "version=2\nlast_index=" + std::to_string(index) + "\nlast_term=" + std::to_string(term) +
         "\nstate_bytes=" + std::to_string(bytes) + "\nstate_crc=" + HexCrc(crc) + "\n";
}

#if !defined(_WIN32)
auto ChmodPath(const std::string &path, mode_t mode) -> bool { return ::chmod(path.c_str(), mode) == 0; }
auto RunningAsRoot() -> bool { return ::geteuid() == 0; }
#endif

}  // namespace

TEST(SnapshotArchiverTest, MissingDependenciesAndOutputsAreRejected) {
  const auto root = TempDir("missing-deps");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));
  const auto object_root = (fs::path(root) / "objects").string();
  auto store = MakeLocalStore(object_root);
  ASSERT_NE(store, nullptr);
  std::string error;
  const auto fetch_dir = TempDir("missing-deps-fetch");

  // 没有对象存储：所有 API 都返回 io error（不是 not-found，不 crash）。
  SnapshotArchiver no_store(snapshot_dir, nullptr);
  EXPECT_FALSE(no_store.ArchiveGeneration(5, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo) << error;
  std::vector<SnapshotArchiveInfo> archived;
  EXPECT_FALSE(no_store.ListArchived(&archived, &error));
  EXPECT_FALSE(no_store.FetchGeneration(5, fetch_dir, &error));
  EXPECT_FALSE(no_store.Verify(5, &error));
  EXPECT_TRUE(fs::is_empty(fetch_dir));

  // 没有本地快照目录：上传拒绝（io error），但远端列举/下载不需要本地目录。
  SnapshotArchiver no_local("", store.get());
  EXPECT_FALSE(no_local.ArchiveGeneration(5, &error));
  EXPECT_NE(error.find("snapshot store directory is empty"), std::string::npos) << error;
  archived.clear();
  EXPECT_TRUE(no_local.ListArchived(&archived, &error)) << error;
  EXPECT_TRUE(archived.empty());
  EXPECT_FALSE(no_local.FetchGeneration(5, fetch_dir, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;

  // 输出参数为空：显式失败。
  SnapshotArchiver archiver(snapshot_dir, store.get());
  EXPECT_FALSE(archiver.ListArchived(nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
}

TEST(SnapshotArchiverTest, ArchiveRejectsMalformedLocalGeneration) {
  const auto root = TempDir("local-malformed");
  const auto object_root = (fs::path(root) / "objects").string();
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  auto store = MakeLocalStore(object_root);
  ASSERT_NE(store, nullptr);
  SnapshotArchiver archiver(snapshot_dir, store.get());
  std::string error;

  struct Case {
    const char *name;
    const char *manifest;  // nullptr = 不写 MANIFEST 文件
    const char *state;     // nullptr = 不写 state.bin
    const char *expect;
    bool make_manifest_directory;
  };
  const std::vector<Case> cases = {
      {"missing_manifest", nullptr, "abc", "not found", false},
      {"manifest_is_directory", "", nullptr, "not a regular file", true},
      {"bad_version", "version=abc\nlast_index=5\nlast_term=1\nstate_bytes=3\nstate_crc=00000000\n", "abc",
       "invalid 'version' value", false},
      {"bad_last_index", "version=2\nlast_index=x\nlast_term=1\nstate_bytes=3\nstate_crc=00000000\n", "abc",
       "invalid 'last_index' value", false},
      {"bad_last_term", "version=2\nlast_index=5\nlast_term=x\nstate_bytes=3\nstate_crc=00000000\n", "abc",
       "invalid 'last_term' value", false},
      {"bad_state_bytes", "version=2\nlast_index=5\nlast_term=1\nstate_bytes=x\nstate_crc=00000000\n", "abc",
       "invalid 'state_bytes' value", false},
      {"bad_state_crc", "version=2\nlast_index=5\nlast_term=1\nstate_bytes=3\nstate_crc=zz\n", "abc",
       "invalid 'state_crc' value", false},
      {"missing_fields", "version=2\n", "abc", "missing required field", false},
      {"unsupported_version", "version=9\nlast_index=5\nlast_term=1\nstate_bytes=3\nstate_crc=00000000\n", "abc",
       "unsupported snapshot manifest version", false},
      {"index_mismatch", "version=2\nlast_index=6\nlast_term=1\nstate_bytes=3\nstate_crc=00000000\n", "abc",
       "does not match expected index", false},
      {"negative_term", "version=2\nlast_index=5\nlast_term=-1\nstate_bytes=3\nstate_crc=00000000\n", "abc",
       "last_term must not be negative", false},
      {"missing_state", "version=2\nlast_index=5\nlast_term=1\nstate_bytes=3\nstate_crc=00000000\n", nullptr,
       "not found", false},
      {"state_size_mismatch", "version=2\nlast_index=5\nlast_term=1\nstate_bytes=99\nstate_crc=00000000\n", "abc",
       "bytes but MANIFEST says", false},
  };

  for (const auto &test_case : cases) {
    SCOPED_TRACE(test_case.name);
    const auto generation_dir = (fs::path(snapshot_dir) / "snap-5").string();
    std::error_code ignored;
    fs::remove_all(generation_dir, ignored);
    fs::create_directories(generation_dir, ignored);
    if (test_case.make_manifest_directory) {
      fs::create_directories((fs::path(generation_dir) / "MANIFEST").string(), ignored);
    } else if (test_case.manifest != nullptr) {
      ASSERT_TRUE(WriteAll((fs::path(generation_dir) / "MANIFEST").string(), test_case.manifest));
    }
    if (test_case.state != nullptr) {
      ASSERT_TRUE(WriteAll((fs::path(generation_dir) / "state.bin").string(), test_case.state));
    }
    EXPECT_FALSE(archiver.ArchiveGeneration(5, &error));
    EXPECT_NE(error.find(test_case.expect), std::string::npos) << "got: " << error;
  }

  // 本地代的目录位置本身是普通文件（不是目录）。
  {
    std::error_code ignored;
    fs::remove_all(fs::path(snapshot_dir) / "snap-5", ignored);
    ASSERT_TRUE(WriteAll((fs::path(snapshot_dir) / "snap-5").string(), "not-a-dir"));
    EXPECT_FALSE(archiver.ArchiveGeneration(5, &error));
    EXPECT_NE(error.find("is not a directory"), std::string::npos) << error;
  }

  // 正向：MANIFEST 容忍 CRLF / 空行 / 无 '=' 行（与 SnapshotStore 读取口径一致）。
  {
    const std::string state = "abc";
    const auto generation_dir = (fs::path(snapshot_dir) / "snap-6").string();
    std::error_code ignored;
    fs::remove_all(generation_dir, ignored);
    fs::create_directories(generation_dir, ignored);
    const auto crc = Crc32(state.data(), state.size());
    const std::string manifest_text =
        "\r\nversion=2\r\nlast_index=6\r\nunknown-line-without-equals\r\n\r\nlast_term=3\r\nstate_bytes=3\r\n"
        "state_crc=" +
        HexCrc(crc) + "\r\n";
    ASSERT_TRUE(WriteAll((fs::path(generation_dir) / "MANIFEST").string(), manifest_text));
    ASSERT_TRUE(WriteAll((fs::path(generation_dir) / "state.bin").string(), state));
    EXPECT_TRUE(archiver.ArchiveGeneration(6, &error)) << error;
    EXPECT_TRUE(archiver.Verify(6, &error)) << error;
  }
}

TEST(SnapshotArchiverTest, RemoteMetaCorruptionIsRejectedWithIoErrors) {
  const auto root = TempDir("remote-meta");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));
  const auto object_root = (fs::path(root) / "objects").string();
  auto store = MakeLocalStore(object_root);
  ASSERT_NE(store, nullptr);
  SnapshotArchiver archiver(snapshot_dir, store.get());
  std::string error;
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  const auto prefix = archiver.ArchivedGenerationPrefix(5);
  const auto meta_key = prefix + "/ARCHIVE_META";
  const auto crc = Crc32(state5.data(), state5.size());

  struct Case {
    const char *name;
    std::string text;
    const char *expect;
  };
  const std::vector<Case> cases = {
      {"bad_version", "version=abc\n", "invalid 'version' value"},
      {"bad_index", "version=1\nindex=abc\n", "invalid 'index' value"},
      {"bad_term", "version=1\nindex=5\nterm=abc\n", "invalid 'term' value"},
      {"bad_bytes", "version=1\nindex=5\nterm=2\nbytes=abc\n", "invalid 'bytes' value"},
      {"bad_state_crc", "version=1\nindex=5\nterm=2\nbytes=5\nstate_crc=zz\n", "invalid 'state_crc' value"},
      {"bad_created_at", "version=1\nindex=5\nterm=2\nbytes=5\nstate_crc=00000000\ncreated_at=abc\n",
       "invalid 'created_at' value"},
      {"missing_fields", "version=1\nindex=5\n", "missing required field"},
      {"unsupported_version", "version=2\nindex=5\nterm=2\nbytes=5\nstate_crc=00000000\ncreated_at=1\n",
       "unsupported archive format version"},
      {"non_positive_index", "version=1\nindex=0\nterm=2\nbytes=5\nstate_crc=00000000\ncreated_at=1\n",
       "index must be positive"},
      {"negative_term", "version=1\nindex=5\nterm=-1\nbytes=5\nstate_crc=00000000\ncreated_at=1\n",
       "term must not be negative"},
      {"negative_created_at", "version=1\nindex=5\nterm=2\nbytes=5\nstate_crc=00000000\ncreated_at=-1\n",
       "created_at must not be negative"},
  };

  for (const auto &test_case : cases) {
    SCOPED_TRACE(test_case.name);
    // 每轮先修复（上一轮可能留下坏 meta），再写入本条坏 meta。
    ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
    ASSERT_TRUE(store->Put(meta_key, test_case.text.data(), test_case.text.size(), &error)) << error;
    EXPECT_FALSE(archiver.Verify(5, &error));
    EXPECT_NE(error.find(test_case.expect), std::string::npos) << "got: " << error;
  }

  // 正向：CRLF / 空行 / 无 '=' 行同样被容忍，且字段一致时 Verify 通过。
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;
  const std::string tolerant_meta = "\r\nversion=1\r\nindex=5\r\nunknown-line\r\n\r\nterm=2\r\nbytes=" +
                                    std::to_string(state5.size()) + "\r\nstate_crc=" + HexCrc(crc) +
                                    "\r\ncreated_at=123\r\n";
  ASSERT_TRUE(store->Put(meta_key, tolerant_meta.data(), tolerant_meta.size(), &error)) << error;
  EXPECT_TRUE(archiver.Verify(5, &error)) << error;

  // VerifyAll 失败路径：篡改 state.bin 后整体校验必须失败并给出具体原因。
  std::string remote_state;
  ASSERT_TRUE(ReadObject(store.get(), prefix + "/state.bin", &remote_state, &error)) << error;
  ASSERT_FALSE(remote_state.empty());
  remote_state[0] = static_cast<char>(remote_state[0] ^ 0x11);
  ASSERT_TRUE(PutObject(store.get(), prefix + "/state.bin", remote_state, &error)) << error;
  EXPECT_FALSE(archiver.VerifyAll(&error));
  EXPECT_FALSE(error.empty());
}

TEST(SnapshotArchiverTest, ListArchivedFiltersIncompleteAndMalformedGenerations) {
  const auto root = TempDir("list-filter");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  const auto object_root = (fs::path(root) / "objects").string();
  auto store = MakeLocalStore(object_root);
  ASSERT_NE(store, nullptr);
  SnapshotArchiver archiver(snapshot_dir, store.get());
  std::string error;

  // 用真实归档造出完整的一代 5。
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;

  auto put = [&](const std::string &key, const std::string &content) {
    ASSERT_TRUE(store->Put(key, content.data(), content.size(), &error)) << error;
  };
  const auto crc = Crc32(state5.data(), state5.size());
  // 过滤样本：无 '/' 的相对键、非法代名、半截代、更深层对象、未知文件、坏 meta、index 不一致 meta。
  put("snapshots/README", "no-slash");
  put("snapshots/not-a-generation/MANIFEST", "x");
  put("snapshots/snap-6/MANIFEST", "x");
  put("snapshots/snap-6/state.bin", "x");
  put("snapshots/snap-7/MANIFEST", "x");
  put("snapshots/snap-7/state.bin", "abc");
  put("snapshots/snap-7/ARCHIVE_META", ValidMetaText(7, 3, 3, Crc32("abc", 3), 7));
  put("snapshots/snap-7/unknown.txt", "ignored");
  put("snapshots/snap-7/sub/deeper.bin", "ignored");
  put("snapshots/snap-8/MANIFEST", "x");
  put("snapshots/snap-8/state.bin", "x");
  put("snapshots/snap-8/ARCHIVE_META", "version=not-a-number\n");
  put("snapshots/snap-9/MANIFEST", "x");
  put("snapshots/snap-9/state.bin", "abc");
  put("snapshots/snap-9/ARCHIVE_META", ValidMetaText(5, 2, 3, Crc32("abc", 3), 9));
  put("other/unrelated", "x");

  std::vector<SnapshotArchiveInfo> archived;
  ASSERT_TRUE(archiver.ListArchived(&archived, &error)) << error;
  std::vector<int> indices;
  for (const auto &info : archived) {
    indices.push_back(info.index);
  }
  EXPECT_EQ(indices, (std::vector<int>{5, 7})) << "只应列出完整且 meta 可解析、index 自洽的代";
  for (const auto &info : archived) {
    EXPECT_GT(info.object_bytes, 0U);
  }
  (void)crc;
}

TEST(SnapshotArchiverTest, FetchRejectsBadDestinations) {
  const auto root = TempDir("fetch-bad-dest");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));
  const auto object_root = (fs::path(root) / "objects").string();
  auto store = MakeLocalStore(object_root);
  ASSERT_NE(store, nullptr);
  SnapshotArchiver archiver(snapshot_dir, store.get());
  std::string error;
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;

  // 目标目录为空字符串。
  EXPECT_FALSE(archiver.FetchGeneration(5, "", &error));
  EXPECT_NE(error.find("destination directory is empty"), std::string::npos) << error;

  // 目标父路径的一级是普通文件（不是目录）。
  const auto file_parent = (fs::path(root) / "file-parent").string();
  ASSERT_TRUE(WriteAll(file_parent, "x"));
  EXPECT_FALSE(archiver.FetchGeneration(5, (fs::path(file_parent) / "sub").string(), &error));
  EXPECT_FALSE(error.empty());

#if !defined(_WIN32)
  // 父目录不可搜索 → stat 目标目录失败。
  if (!RunningAsRoot()) {
    const auto blocked = (fs::path(root) / "blocked").string();
    std::error_code ignored;
    fs::create_directories(blocked, ignored);
    ASSERT_TRUE(ChmodPath(blocked, 0000));
    EXPECT_FALSE(archiver.FetchGeneration(5, (fs::path(blocked) / "out").string(), &error));
    EXPECT_NE(error.find("cannot stat destination directory"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(blocked, 0755));
  }
#endif
}

#if !defined(_WIN32)

TEST(SnapshotArchiverTest, PosixPermissionFailuresAreReported) {
  if (RunningAsRoot()) {
    GTEST_SKIP() << "chmod 故障注入在 root 下无效";
  }
  const auto root = TempDir("posix-snapshot");
  const auto snapshot_dir = (fs::path(root) / "snapshots").string();
  std::vector<char> state5;
  std::vector<char> state9;
  ASSERT_NO_FATAL_FAILURE(BuildTwoGenerations(snapshot_dir, &state5, &state9));
  const auto object_root = (fs::path(root) / "objects").string();
  auto store = MakeLocalStore(object_root);
  ASSERT_NE(store, nullptr);
  SnapshotArchiver archiver(snapshot_dir, store.get());
  std::string error;
  ASSERT_TRUE(archiver.ArchiveGeneration(5, &error)) << error;

  // 本地快照目录不可搜索 → 读取本地代时 stat 失败。
  {
    const auto generation_dir = (fs::path(snapshot_dir) / "snap-9").string();
    ASSERT_TRUE(ChmodPath(snapshot_dir, 0000));
    EXPECT_FALSE(archiver.ArchiveGeneration(9, &error));
    EXPECT_NE(error.find("cannot stat local snapshot generation"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(snapshot_dir, 0755));
    ASSERT_TRUE(ChmodPath(generation_dir, 0755));
  }

  // 本地 MANIFEST 不可读 → ReadFileText 的 fopen 失败路径。
  {
    const auto manifest_path = (fs::path(snapshot_dir) / "snap-9" / "MANIFEST").string();
    ASSERT_TRUE(ChmodPath(manifest_path, 0000));
    EXPECT_FALSE(archiver.ArchiveGeneration(9, &error));
    EXPECT_NE(error.find("cannot open"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(manifest_path, 0644));
  }

  // Fetch 目标父目录可写但目标目录只读 → 创建 staging 失败。
  {
    const auto dest = (fs::path(root) / "readonly-dest").string();
    std::error_code ignored;
    fs::create_directories(dest, ignored);
    ASSERT_TRUE(ChmodPath(dest, 0555));
    EXPECT_FALSE(archiver.FetchGeneration(5, dest, &error));
    EXPECT_NE(error.find("cannot create staging directory"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(dest, 0755));
  }

  // Fetch 目标目录不可搜索 → 检查目标代时 stat 失败。
  {
    const auto dest = (fs::path(root) / "unreadable-dest").string();
    std::error_code ignored;
    fs::create_directories(dest, ignored);
    ASSERT_TRUE(ChmodPath(dest, 0000));
    EXPECT_FALSE(archiver.FetchGeneration(5, dest, &error));
    EXPECT_NE(error.find("cannot stat destination generation"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(dest, 0755));
  }
}

#endif  // !defined(_WIN32)

}  // namespace bustub::replication
