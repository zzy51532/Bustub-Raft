//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// object_store_test.cpp
//
// Identification: test/replica/object_store_test.cpp
//
// Phase 6 S1：ObjectStore Port + LocalObjectStore 的单元测试。
//
// 覆盖（与 docs/整合/25_Phase6实施计划.md §4.8 对齐）：
//   - URI 解析（file 绝对 / Windows 盘符 / 裸目录 / 空 / 相对 / 双斜杠 / query / `..` / s3）；
//   - key 拒绝分支（绝对路径 / `..` / 反斜杠 / 保留字符 / Windows 设备名 / 超长 / 非 ASCII）；
//   - Put/Get 二进制往返、空对象、覆盖写；
//   - PutFile/GetFile 2 MiB+ 多块流式 + size/CRC32 校验；
//   - Exists 三态语义、List 前缀/排序/嵌套/空命名空间、Delete 幂等；
//   - not-found 与真错误可区分；路径越界与符号链接逃逸被拒绝；
//   - 失败 Put 不破坏旧对象（原子发布契约）、staging 清理；
//   - CRC 不一致可检测（checksum 分类）；
//   - MakeObjectStore：file 落地 / s3 明确 unsupported；UnsupportedObjectStore 显式失败。
//   - 可选 S3 Adapter（Phase 6 S6 OPT / P3）：OFF（默认）时 MakeS3ObjectStore 明确
//     unsupported；ON 时返回真实网络后端（aws-sdk-cpp 或 libcurl+SigV4），构造不联网、
//     不读凭据；真实 I/O 的 e2e 在 s3_object_store_e2e_test（无 endpoint/凭据 GTEST_SKIP）。
//
//===----------------------------------------------------------------------===//

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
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
#include "replication/local_object_store.h"
#include "replication/object_store.h"
#include "replication/s3_object_store.h"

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

// 临时目录按进程隔离：同一二进制在 CI 里被并行/重复跑时避免互相 remove_all。
auto TempDir(const std::string &name) -> std::string {
  static const auto root =
      fs::temp_directory_path() / ("bustub_object_store_test_p" + std::to_string(ProcessId()));
  const auto dir = root / name;
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  fs::create_directories(dir, ignored);
  return dir.string();
}

/** 把绝对目录路径转成 file URI（Windows 盘符 → file:///C:/...）。 */
auto PathToFileUri(const std::string &path) -> std::string {
  const auto generic = fs::path(path).generic_string();
  if (generic.size() >= 2 && generic[1] == ':') {
    return "file:///" + generic;
  }
  return "file://" + generic;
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

auto FlipByteAt(const std::string &path, std::uint64_t offset) -> bool {
  std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
  if (!file) {
    return false;
  }
  file.seekg(static_cast<std::streamoff>(offset));
  char value = 0;
  if (!file.get(value)) {
    return false;
  }
  value = static_cast<char>(static_cast<unsigned char>(value) ^ 0xFFU);
  file.seekp(static_cast<std::streamoff>(offset));
  file.put(value);
  return static_cast<bool>(file);
}

auto MakeLocalStore(const std::string &root) -> std::unique_ptr<ObjectStore> {
  std::string error;
  auto store = MakeObjectStore(PathToFileUri(root), &error);
  EXPECT_NE(store, nullptr) << error;
  return store;
}

auto MakePattern(std::size_t size) -> std::string {
  std::string content(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    content[i] = static_cast<char>((i * 131U + 7U) & 0xFFU);
  }
  return content;
}

#if !defined(_WIN32)
/** 权限故障注入（POSIX 专属）：chmod 需要非 root，root 会绕过权限位。 */
auto ChmodPath(const std::string &path, mode_t mode) -> bool { return ::chmod(path.c_str(), mode) == 0; }

/** 相关用例在 root 下没有意义（chmod 不能制造 EACCES）；CI 以普通用户运行。 */
auto RunningAsRoot() -> bool { return ::geteuid() == 0; }
#endif

}  // namespace

// ───────────────────────────── URI 解析 ─────────────────────────────

TEST(ObjectStoreTest, ParseRejectsMalformedUris) {
  const std::vector<std::string> malformed = {
      "",
      "relative/path/file",
      "file:relative",
      "file://",
      "file://relative/path",
      "file:/abs/path",
      "file:///abs//root",
      "file:///abs/../root",
      "file:///abs/root?query=1",
      "file:///abs/root#fragment",
      "http://host/bucket",
      "s3://",
      "s3:///prefix",
  };
  for (const auto &uri : malformed) {
    ObjectStoreUri parsed;
    std::string error = "sentinel";
    EXPECT_FALSE(ParseObjectStoreUri(uri, &parsed, &error)) << "should reject: '" << uri << "'";
    EXPECT_FALSE(error.empty()) << "missing error for: '" << uri << "'";
    EXPECT_NE(error, "sentinel") << "error not written for: '" << uri << "'";
    EXPECT_FALSE(ParseObjectStoreUri(uri, nullptr, nullptr)) << "null-output path must not crash: '" << uri << "'";
  }
}

TEST(ObjectStoreTest, ParseFileUriAbsolutePath) {
  ObjectStoreUri parsed;
  std::string error;
  ASSERT_TRUE(ParseObjectStoreUri("file:///tmp/bustub-object-store/root", &parsed, &error)) << error;
  EXPECT_EQ(parsed.scheme, "file");
  EXPECT_TRUE(parsed.IsLocal());
  EXPECT_EQ(parsed.root, "/tmp/bustub-object-store/root");
  EXPECT_EQ(parsed.bucket, "");
  EXPECT_EQ(parsed.prefix, "");
  EXPECT_EQ(parsed.normalized, "file:///tmp/bustub-object-store/root");

  // 尾随 '/' 被归一化掉（同一个目录不应产生两个 URI 形态）。
  ASSERT_TRUE(ParseObjectStoreUri("file:///tmp/bustub-object-store/root/", &parsed, &error)) << error;
  EXPECT_EQ(parsed.root, "/tmp/bustub-object-store/root");
  EXPECT_EQ(parsed.normalized, "file:///tmp/bustub-object-store/root");
}

TEST(ObjectStoreTest, ParseWindowsDriveFileUri) {
  ObjectStoreUri parsed;
  std::string error;
  ASSERT_TRUE(ParseObjectStoreUri("file:///C:/bustub/store", &parsed, &error)) << error;
  EXPECT_EQ(parsed.scheme, "file");
  EXPECT_EQ(parsed.root, "C:/bustub/store");
  EXPECT_EQ(parsed.normalized, "file:///C:/bustub/store");

  ASSERT_TRUE(ParseObjectStoreUri("file:///d:/bustub/", &parsed, &error)) << error;
  EXPECT_EQ(parsed.root, "d:/bustub");
  EXPECT_EQ(parsed.normalized, "file:///d:/bustub");
}

TEST(ObjectStoreTest, ParsePlainAbsoluteDirectoryPath) {
  const auto dir = TempDir("uri-bare");
  ObjectStoreUri parsed;
  std::string error;
  ASSERT_TRUE(ParseObjectStoreUri(dir, &parsed, &error)) << error;
  EXPECT_EQ(parsed.scheme, "file");
  EXPECT_EQ(parsed.root, fs::path(dir).generic_string());
  EXPECT_EQ(parsed.normalized, PathToFileUri(dir));

  std::string factory_error;
  auto store = MakeObjectStore(dir, &factory_error);
  ASSERT_NE(store, nullptr) << factory_error;
  EXPECT_STREQ(store->Kind(), "local");
  EXPECT_EQ(store->Uri(), PathToFileUri(dir));
}

TEST(ObjectStoreTest, ParseS3Uri) {
  ObjectStoreUri parsed;
  std::string error;
  ASSERT_TRUE(ParseObjectStoreUri("s3://bucket-a/prefix/x", &parsed, &error)) << error;
  EXPECT_EQ(parsed.scheme, "s3");
  EXPECT_FALSE(parsed.IsLocal());
  EXPECT_EQ(parsed.bucket, "bucket-a");
  EXPECT_EQ(parsed.root, "");
  EXPECT_EQ(parsed.prefix, "prefix/x");
  EXPECT_EQ(parsed.normalized, "s3://bucket-a/prefix/x");

  ASSERT_TRUE(ParseObjectStoreUri("s3://bucket-a", &parsed, &error)) << error;
  EXPECT_EQ(parsed.prefix, "");
  EXPECT_EQ(parsed.normalized, "s3://bucket-a");
}

// ───────────────────────────── key 校验 ─────────────────────────────

TEST(ObjectStoreTest, ValidateKeyAcceptsCanonicalNestedKeys) {
  const std::vector<std::string> valid = {
      "node-0/snapshots/snap-12/MANIFEST",
      "a.b/c-d_1/manifest",
      "archive/2026-11-28/T0",
      "single-file.bin",
  };
  for (const auto &key : valid) {
    std::string normalized;
    std::string error;
    ASSERT_TRUE(ValidateObjectKey(key, &normalized, &error)) << key << ": " << error;
    EXPECT_EQ(normalized, key);
  }
  EXPECT_TRUE(ValidateObjectKey("ok", nullptr, nullptr));
}

TEST(ObjectStoreTest, ValidateKeyRejectsUnsafeKeys) {
  std::string overlong_segment(256, 'x');
  std::string overlong_total;
  for (int i = 0; i < 5; ++i) {
    if (i != 0) {
      overlong_total.push_back('/');
    }
    overlong_total.append(250, static_cast<char>('a' + i));
  }
  std::string with_control = "abc";
  with_control.push_back('\x01');
  with_control += "def";

  const std::vector<std::string> rejected = {
      "",
      "/absolute",
      "trailing/",
      "a//b",
      "a/./b",
      "a/../b",
      "../a",
      "..",
      ".",
      "a\\b",
      "a:b",
      "a*b",
      "a?b",
      "a\"b",
      "a<b",
      "a>b",
      "a|b",
      "CON",
      "con.txt",
      "NUL",
      "COM1",
      "LPT9",
      ".bustub-object-store/obj",
      overlong_segment,
      overlong_total,
      with_control,
      "caf\xc3\xa9",
  };
  for (std::size_t i = 0; i < rejected.size(); ++i) {
    std::string normalized;
    std::string error;
    EXPECT_FALSE(ValidateObjectKey(rejected[i], &normalized, &error)) << "index " << i << " should be rejected";
    EXPECT_FALSE(error.empty()) << "index " << i << " missing error";
  }
}

// ───────────────────────────── 读写语义 ─────────────────────────────

TEST(ObjectStoreTest, PutGetBinaryRoundTrip) {
  const auto root = TempDir("roundtrip");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  auto payload = MakePattern(4096);
  payload[0] = '\0';
  payload[1] = static_cast<char>(0xFF);
  ASSERT_TRUE(store->Put("objects/bin.bin", payload.data(), payload.size(), &error)) << error;

  bool exists = false;
  ASSERT_TRUE(store->Exists("objects/bin.bin", &exists, &error)) << error;
  EXPECT_TRUE(exists);

  std::string data;
  ASSERT_TRUE(store->Get("objects/bin.bin", &data, &error)) << error;
  EXPECT_EQ(data, payload);

  // 空对象（0 字节）是合法对象；nullptr + size=0 也允许。
  ASSERT_TRUE(store->Put("objects/empty-a.bin", "", 0, &error)) << error;
  ASSERT_TRUE(store->Put("objects/empty-b.bin", nullptr, 0, &error)) << error;
  ASSERT_TRUE(store->Get("objects/empty-a.bin", &data, &error)) << error;
  EXPECT_TRUE(data.empty());
  ASSERT_TRUE(store->Get("objects/empty-b.bin", &data, &error)) << error;
  EXPECT_TRUE(data.empty());
}

TEST(ObjectStoreTest, PutOverwriteReplacesExistingObject) {
  const auto root = TempDir("overwrite");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  ASSERT_TRUE(store->Put("k", "first", 5, &error)) << error;
  ASSERT_TRUE(store->Put("k", "second-longer", 13, &error)) << error;

  std::string data;
  ASSERT_TRUE(store->Get("k", &data, &error)) << error;
  EXPECT_EQ(data, "second-longer");

  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(store->List("", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 1U);
  EXPECT_EQ(objects[0].key, "k");
  EXPECT_EQ(objects[0].size, 13U);
}

TEST(ObjectStoreTest, PutFileGetFileStreamsMultiChunkWithCrc) {
  const auto root = TempDir("stream-root");
  const auto source_dir = TempDir("stream-src");
  const auto destination_dir = TempDir("stream-dst");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  // > 2 MiB：跨越 1 MiB 流式块边界，覆盖多块 CRC 累加路径。
  const auto content = MakePattern(2 * 1024 * 1024 + 12345);
  const auto source = (fs::path(source_dir) / "state.bin").string();
  ASSERT_TRUE(WriteAll(source, content));

  ObjectFileInfo uploaded;
  ASSERT_TRUE(store->PutFile("snapshots/snap-7/state.bin", source, &uploaded, &error)) << error;
  EXPECT_EQ(uploaded.bytes, content.size());
  EXPECT_EQ(uploaded.crc32, Crc32(content.data(), content.size()));

  std::string roundtrip;
  ASSERT_TRUE(store->Get("snapshots/snap-7/state.bin", &roundtrip, &error)) << error;
  EXPECT_EQ(roundtrip, content);

  const auto destination = (fs::path(destination_dir) / "state.bin").string();
  ObjectFileInfo downloaded;
  ASSERT_TRUE(store->GetFile("snapshots/snap-7/state.bin", destination, &downloaded, &error)) << error;
  EXPECT_EQ(ReadAll(destination), content);
  EXPECT_EQ(downloaded.bytes, uploaded.bytes);
  EXPECT_EQ(downloaded.crc32, uploaded.crc32);
  EXPECT_TRUE(VerifyObjectFileInfo(downloaded, uploaded, &error)) << error;
  EXPECT_FALSE(fs::exists(destination + ".part")) << "原子发布后不应残留 .part";

  // GetFileVerified：内容一致时成功。
  const auto verified_path = (fs::path(destination_dir) / "state-verified.bin").string();
  auto *local = dynamic_cast<LocalObjectStore *>(store.get());
  ASSERT_NE(local, nullptr);
  ASSERT_TRUE(local->GetFileVerified("snapshots/snap-7/state.bin", verified_path, uploaded, nullptr, &error))
      << error;
  EXPECT_EQ(ReadAll(verified_path), content);
}

TEST(ObjectStoreTest, ExistsReportsQueryStatusAndPresence) {
  const auto root = TempDir("exists");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  bool exists = true;
  ASSERT_TRUE(store->Exists("missing/key", &exists, &error)) << error;
  EXPECT_FALSE(exists);

  ASSERT_TRUE(store->Put("dir/object.bin", "x", 1, &error)) << error;
  ASSERT_TRUE(store->Exists("dir/object.bin", &exists, &error)) << error;
  EXPECT_TRUE(exists);

  // 目录不是对象：查询成功但 exists=false（不返回错误）。
  ASSERT_TRUE(store->Exists("dir", &exists, &error)) << error;
  EXPECT_FALSE(exists);

  // 非法 key：查询失败（io），并且不把错误伪装成"不存在"。
  EXPECT_FALSE(store->Exists("bad//key", &exists, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(IsObjectNotFound(error));

  EXPECT_FALSE(store->Exists("dir/object.bin", nullptr, &error));
}

TEST(ObjectStoreTest, ListPrefixSortingAndNestedKeys) {
  const auto root = TempDir("list");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  ASSERT_TRUE(store->Put("b/2", "bb", 2, &error)) << error;
  ASSERT_TRUE(store->Put("a/1", "a", 1, &error)) << error;
  ASSERT_TRUE(store->Put("a/sub/3", "ccc", 3, &error)) << error;
  ASSERT_TRUE(store->Put("c", "c", 1, &error)) << error;
  ASSERT_TRUE(store->Put("b/1", "b", 1, &error)) << error;

  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(store->List("", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 5U);
  const std::vector<std::string> all_keys = {"a/1", "a/sub/3", "b/1", "b/2", "c"};
  for (std::size_t i = 0; i < all_keys.size(); ++i) {
    EXPECT_EQ(objects[i].key, all_keys[i]) << "List 必须按 key 升序";
    EXPECT_GT(objects[i].mtime_ms, 0) << "mtime_ms 应可用";
  }
  EXPECT_EQ(objects[0].size, 1U);
  EXPECT_EQ(objects[1].size, 3U);

  ASSERT_TRUE(store->List("a", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 2U);
  EXPECT_EQ(objects[0].key, "a/1");
  EXPECT_EQ(objects[1].key, "a/sub/3");

  ASSERT_TRUE(store->List("a/", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 2U);

  ASSERT_TRUE(store->List("b/", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 2U);
  EXPECT_EQ(objects[0].key, "b/1");
  EXPECT_EQ(objects[1].key, "b/2");

  ASSERT_TRUE(store->List("missing", &objects, &error)) << error;
  EXPECT_TRUE(objects.empty());

  // 内部 staging 目录不得出现在 List 里。
  for (const auto &object : objects) {
    EXPECT_EQ(object.key.find(LocalObjectStore::kInternalDirectoryName), std::string::npos);
  }
  EXPECT_FALSE(store->List("a//b", &objects, &error));
}

TEST(ObjectStoreTest, ListEmptyNamespaceAndMissingRoot) {
  const auto base = TempDir("list-empty");
  const auto root = (fs::path(base) / "not-created").string();
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(store->List("", &objects, &error)) << error;
  EXPECT_TRUE(objects.empty());
  ASSERT_TRUE(store->List("node-0", &objects, &error)) << error;
  EXPECT_TRUE(objects.empty());

  bool exists = true;
  ASSERT_TRUE(store->Exists("node-0/x", &exists, &error)) << error;
  EXPECT_FALSE(exists);
}

TEST(ObjectStoreTest, DeleteIsIdempotent) {
  const auto root = TempDir("delete");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  ASSERT_TRUE(store->Put("x/y", "payload", 7, &error)) << error;
  ASSERT_TRUE(store->Delete("x/y", &error)) << error;

  bool exists = true;
  ASSERT_TRUE(store->Exists("x/y", &exists, &error)) << error;
  EXPECT_FALSE(exists);

  // 幂等：不存在也成功。
  ASSERT_TRUE(store->Delete("x/y", &error)) << error;

  std::string data;
  EXPECT_FALSE(store->Get("x/y", &data, &error));
  EXPECT_TRUE(IsObjectNotFound(error));

  // 目录不是对象：Delete 报 io 错误（不递归删目录）。
  EXPECT_FALSE(store->Delete("x", &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo);
}

TEST(ObjectStoreTest, NotFoundIsDistinguishableFromIoError) {
  const auto root = TempDir("not-found");
  const auto destination_dir = TempDir("not-found-dst");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  std::string data;
  EXPECT_FALSE(store->Get("missing/key", &data, &error));
  EXPECT_TRUE(IsObjectNotFound(error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kNotFound);

  const auto destination = (fs::path(destination_dir) / "state.bin").string();
  EXPECT_FALSE(store->GetFile("missing/key", destination, nullptr, &error));
  EXPECT_TRUE(IsObjectNotFound(error));
  EXPECT_FALSE(fs::exists(destination));
  EXPECT_FALSE(fs::exists(destination + ".part"));

  bool exists = true;
  EXPECT_TRUE(store->Exists("missing/key", &exists, &error));
  EXPECT_FALSE(exists);

  EXPECT_TRUE(store->Delete("missing/key", &error));

  // 非法 key 是 io 错误，不是 not-found。
  EXPECT_FALSE(store->Get("../escape.bin", &data, &error));
  EXPECT_FALSE(IsObjectNotFound(error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo);
}

// ───────────────────────────── 安全与原子性 ─────────────────────────────

TEST(ObjectStoreTest, PathTraversalIsRejected) {
  const auto root = TempDir("traversal");
  const auto sibling = TempDir("traversal-sibling");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  EXPECT_FALSE(store->Put("../escape.bin", "x", 1, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(store->Put("/escape.bin", "x", 1, &error));
  EXPECT_FALSE(store->Put("a/../../escape.bin", "x", 1, &error));
  EXPECT_FALSE(store->Put("a\\..\\escape.bin", "x", 1, &error));
  EXPECT_FALSE(store->Delete("../victim", &error));
  EXPECT_FALSE(fs::exists(fs::path(sibling) / "escape.bin"));

  std::string data;
  EXPECT_FALSE(store->Get("../../etc/passwd", &data, &error));
  EXPECT_TRUE(data.empty());
}

TEST(ObjectStoreTest, SymlinkEscapeIsRejected) {
  const auto root = TempDir("symlink-root");
  const auto outside = TempDir("symlink-outside");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  std::error_code link_error;
  fs::create_directory_symlink(fs::path(outside), fs::path(root) / "link", link_error);
  if (link_error) {
    GTEST_SKIP() << "cannot create directory symlink: " << link_error.message();
  }

  EXPECT_FALSE(store->Put("link/escape.bin", "x", 1, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(fs::exists(fs::path(outside) / "escape.bin"));

  bool exists = true;
  EXPECT_FALSE(store->Exists("link/escape.bin", &exists, &error));
  EXPECT_FALSE(exists);

  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(store->List("", &objects, &error)) << error;
  for (const auto &object : objects) {
    EXPECT_EQ(object.key.find("link/"), std::string::npos) << "List 不得跟随符号链接";
  }
}

TEST(ObjectStoreTest, FailedPutKeepsExistingObjectIntact) {
  const auto root = TempDir("atomic");
  const auto missing_dir = TempDir("atomic-missing");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  ASSERT_TRUE(store->Put("keep/b.bin", "original", 8, &error)) << error;

  // 失败 1：data=nullptr 但 size>0（参数错误）。
  EXPECT_FALSE(store->Put("keep/b.bin", nullptr, 4, &error));
  EXPECT_FALSE(error.empty());

  // 失败 2：PutFile 源文件不存在。
  const auto missing_source = (fs::path(missing_dir) / "missing.bin").string();
  EXPECT_FALSE(store->PutFile("keep/b.bin", missing_source, nullptr, &error));

  // 失败 3：PutFile 源路径是目录（读失败）。
  EXPECT_FALSE(store->PutFile("keep/b.bin", root, nullptr, &error));

  // 旧对象必须保持完整（原子发布：失败只清理 staging，不碰 target）。
  std::string data;
  ASSERT_TRUE(store->Get("keep/b.bin", &data, &error)) << error;
  EXPECT_EQ(data, "original");

  // staging 目录已清理干净，且 List 只看到旧对象。
  const auto staging = fs::path(root) / LocalObjectStore::kInternalDirectoryName / "tmp";
  std::size_t leftovers = 0;
  if (fs::exists(staging)) {
    for (const auto &entry : fs::directory_iterator(staging)) {
      static_cast<void>(entry);
      ++leftovers;
    }
  }
  EXPECT_EQ(leftovers, 0U) << "失败写必须清理 staging 临时文件";

  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(store->List("", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 1U);
  EXPECT_EQ(objects[0].key, "keep/b.bin");
}

TEST(ObjectStoreTest, ChecksumMismatchIsDetectedAndVerified) {
  const auto root = TempDir("crc-root");
  const auto download_dir = TempDir("crc-download");
  const auto download_dir2 = TempDir("crc-download-2");
  const auto download_dir3 = TempDir("crc-download-3");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  const auto content = MakePattern(300 * 1024 + 7);
  ASSERT_TRUE(store->Put("objects/state.bin", content.data(), content.size(), &error)) << error;
  const ObjectFileInfo expected{content.size(), Crc32(content.data(), content.size())};

  const auto first = (fs::path(download_dir) / "state.bin").string();
  ObjectFileInfo downloaded;
  ASSERT_TRUE(store->GetFile("objects/state.bin", first, &downloaded, &error)) << error;
  EXPECT_EQ(downloaded.bytes, expected.bytes);
  EXPECT_EQ(downloaded.crc32, expected.crc32);
  EXPECT_TRUE(VerifyObjectFileInfo(downloaded, expected, &error)) << error;

  // 模拟 bit rot：直接篡改存储里的对象，再下载。
  const auto object_path = (fs::path(root) / "objects" / "state.bin").string();
  ASSERT_TRUE(FlipByteAt(object_path, content.size() / 2));
  const auto second = (fs::path(download_dir2) / "state.bin").string();
  ObjectFileInfo corrupted;
  ASSERT_TRUE(store->GetFile("objects/state.bin", second, &corrupted, &error)) << error;
  EXPECT_EQ(corrupted.bytes, expected.bytes);
  EXPECT_NE(corrupted.crc32, expected.crc32);
  EXPECT_FALSE(VerifyObjectFileInfo(corrupted, expected, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum);

  // LocalObjectStore 自带"下载 + 校验"：CRC 不一致 → false + checksum 分类。
  auto *local = dynamic_cast<LocalObjectStore *>(store.get());
  ASSERT_NE(local, nullptr);
  const auto third = (fs::path(download_dir3) / "state.bin").string();
  EXPECT_FALSE(local->GetFileVerified("objects/state.bin", third, expected, nullptr, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum);
  EXPECT_TRUE(fs::exists(third)) << "校验失败必须保留现场文件（由上层决定 .corrupt 隔离）";
}

TEST(ObjectStoreTest, PutFileOverwritesExistingObject) {
  const auto root = TempDir("putfile-overwrite");
  const auto source_dir = TempDir("putfile-overwrite-src");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  ASSERT_TRUE(store->Put("state.bin", "old", 3, &error)) << error;

  const auto content = MakePattern(70000);
  const auto source = (fs::path(source_dir) / "state.bin").string();
  ASSERT_TRUE(WriteAll(source, content));

  ObjectFileInfo info;
  ASSERT_TRUE(store->PutFile("state.bin", source, &info, &error)) << error;
  EXPECT_EQ(info.bytes, content.size());
  EXPECT_EQ(info.crc32, Crc32(content.data(), content.size()));

  std::string data;
  ASSERT_TRUE(store->Get("state.bin", &data, &error)) << error;
  EXPECT_EQ(data, content);
}

TEST(ObjectStoreTest, GetRejectsOversizedObject) {
  const auto root = TempDir("oversize");
  auto store = MakeLocalStore(root);
  ASSERT_NE(store, nullptr);
  std::string error;

  // 稀疏文件：快速制造 > 256 MiB 的对象，Get 必须拒绝而不是 OOM。
  const auto object_path = fs::path(root) / "big" / "state.bin";
  std::error_code path_error;
  fs::create_directories(object_path.parent_path(), path_error);
  ASSERT_FALSE(path_error);
  ASSERT_TRUE(WriteAll(object_path.string(), ""));
  fs::resize_file(object_path, LocalObjectStore::kMaxGetBytes + 1, path_error);
  ASSERT_FALSE(path_error);

  std::string data;
  EXPECT_FALSE(store->Get("big/state.bin", &data, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(IsObjectNotFound(error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo);
  EXPECT_TRUE(data.empty());

  std::error_code ignored;
  fs::remove(object_path, ignored);
  fs::remove(object_path.parent_path(), ignored);
}

// ───────────────────────────── 工厂 / unsupported ─────────────────────────────

TEST(ObjectStoreTest, MakeObjectStoreLocalAndUnsupported) {
  const auto root = TempDir("factory");
  std::string error;
  auto store = MakeObjectStore(PathToFileUri(root), &error);
  ASSERT_NE(store, nullptr) << error;
  EXPECT_STREQ(store->Kind(), "local");
  EXPECT_EQ(store->Uri(), PathToFileUri(root));

  ASSERT_TRUE(store->Put("a/b", "v", 1, &error)) << error;
  std::string data;
  ASSERT_TRUE(store->Get("a/b", &data, &error)) << error;
  EXPECT_EQ(data, "v");

  // s3：语法合法，但本 build 明确 unsupported（fail-fast，不伪造）。
  error.clear();
  const auto unsupported = MakeObjectStore("s3://bucket/prefix", &error);
  EXPECT_EQ(unsupported, nullptr);
  EXPECT_NE(error.find("s3 object store is not available in this build"), std::string::npos) << error;
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);
  EXPECT_FALSE(IsObjectNotFound(error));

  // 非法 URI：nullptr + error（error 为 nullptr 时也不能崩）。
  EXPECT_TRUE(MakeObjectStore("", nullptr) == nullptr);
  EXPECT_TRUE(MakeObjectStore("file://relative/path", nullptr) == nullptr);
  EXPECT_TRUE(MakeObjectStore("http://host/bucket", nullptr) == nullptr);
}

TEST(ObjectStoreTest, UnsupportedObjectStoreFailsEveryOperation) {
  const std::string uri = "s3://bucket/prefix";
  auto store = MakeUnsupportedObjectStore(uri, "s3 object store is not available in this build");
  ASSERT_NE(store, nullptr);
  EXPECT_STREQ(store->Kind(), "unsupported");
  EXPECT_EQ(store->Uri(), uri);

  std::string error;
  ObjectFileInfo info;
  bool exists = true;
  std::vector<ObjectInfo> objects = {{"pre-existing", 1, 0}};

  EXPECT_FALSE(store->Put("k", "v", 1, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);

  error.clear();
  EXPECT_FALSE(store->PutFile("k", "src", &info, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);

  error.clear();
  std::string data = "keep";
  EXPECT_FALSE(store->Get("k", &data, &error));
  EXPECT_TRUE(data.empty());
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);

  error.clear();
  EXPECT_FALSE(store->GetFile("k", "dest", &info, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);

  error.clear();
  EXPECT_FALSE(store->Exists("k", &exists, &error));
  EXPECT_FALSE(exists);
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);

  error.clear();
  EXPECT_FALSE(store->List("", &objects, &error));
  EXPECT_TRUE(objects.empty());
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);

  error.clear();
  EXPECT_FALSE(store->Delete("k", &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported);
}

// ─────────────────────── 可选 S3 Adapter（Phase 6 S6 OPT） ───────────────────────

TEST(ObjectStoreTest, OptionalS3AdapterIsExplicitlyUnsupportedOrPlaceholder) {
  // 名称沿用 Phase 6（门禁/历史证据按此名索引），P3 之后语义升级：
  // OFF（默认构建 BUSTUB_ENABLE_S3=0）：工厂明确 unsupported，绝不伪造成功/静默降级到本地；
  // ON（BUSTUB_ENABLE_S3=1）：返回真实网络后端（aws-sdk-cpp 或 libcurl + SigV4），
  // 构造只做配置校验，不联网、不读凭据；I/O 行为由 e2e 测试覆盖（无 endpoint/凭据则 SKIP）。
  // 用 IsS3AdapterCompiledIn()/S3AdapterBackendKind() 的运行时镜像保证两种构建下用例都成立。
  const bool compiled_in = IsS3AdapterCompiledIn();
  std::string error;
  auto store = MakeS3ObjectStore("s3://bucket-a/prefix/x", &error);
  if (!compiled_in) {
    EXPECT_EQ(S3AdapterBackendKind(), S3AdapterBackend::kDisabled);
    EXPECT_STREQ(S3AdapterBackendName(), "disabled");
    EXPECT_EQ(store, nullptr);
    EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported) << error;
    EXPECT_NE(error.find("BUSTUB_ENABLE_S3=0"), std::string::npos) << error;
    EXPECT_NE(error.find("external AWS SDK"), std::string::npos) << error;
    EXPECT_FALSE(IsObjectNotFound(error));
    return;
  }

  ASSERT_NE(store, nullptr) << error;
  EXPECT_STREQ(store->Kind(), "s3");
  EXPECT_EQ(store->Uri(), "s3://bucket-a/prefix/x");
  const auto backend = S3AdapterBackendKind();
  EXPECT_TRUE(backend == S3AdapterBackend::kAwsSdk || backend == S3AdapterBackend::kCurl);
  const std::string backend_name = S3AdapterBackendName();
  EXPECT_TRUE(backend_name == "aws-sdk" || backend_name == "curl") << backend_name;

  // 构造后在本地就能判定的输入错误（ValidateObjectKey 先于任何网络 I/O）：
  std::string op_error;
  EXPECT_FALSE(store->Put("", "v", 1, &op_error));
  EXPECT_EQ(ClassifyObjectStoreError(op_error), ObjectStoreError::kIo) << op_error;

  op_error.clear();
  std::string data = "keep";
  EXPECT_FALSE(store->Get("", &data, &op_error));
  EXPECT_TRUE(data.empty());
  EXPECT_EQ(ClassifyObjectStoreError(op_error), ObjectStoreError::kIo) << op_error;
}

TEST(ObjectStoreTest, OptionalS3AdapterBackendKindMatchesBuild) {
  // 编译期后端选择的运行时镜像：OFF = kDisabled；ON = kAwsSdk 或 kCurl（二者恰一）。
  const auto backend = S3AdapterBackendKind();
  const std::string name = S3AdapterBackendName();
  if (!IsS3AdapterCompiledIn()) {
    EXPECT_EQ(backend, S3AdapterBackend::kDisabled);
    EXPECT_EQ(name, "disabled");
  } else {
    EXPECT_NE(backend, S3AdapterBackend::kDisabled) << "BUSTUB_ENABLE_S3=1 must select a real backend";
    EXPECT_NE(name, "disabled");
    EXPECT_TRUE(name == "aws-sdk" || name == "curl") << name;
  }
}

TEST(ObjectStoreTest, OptionalS3AdapterRejectsNonS3Uris) {
  // 非 s3 URI 一律按调用错误拒绝（与编译开关无关），且不抛异常。
  std::string error;
  EXPECT_EQ(MakeS3ObjectStore("file:///tmp/bustub-s3-adapter", &error), nullptr);
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kUnsupported) << error;
  EXPECT_NE(error.find("not an s3 object store URI"), std::string::npos) << error;

  error.clear();
  EXPECT_EQ(MakeS3ObjectStore("", &error), nullptr);
  EXPECT_FALSE(error.empty());

  EXPECT_NO_THROW(MakeS3ObjectStore("s3://bucket/x", nullptr));
}

TEST(ObjectStoreTest, ErrorClassificationHelpers) {
  EXPECT_EQ(ClassifyObjectStoreError(""), ObjectStoreError::kNone);

  EXPECT_TRUE(IsObjectNotFound("not found: node-0/snap-1/MANIFEST"));
  EXPECT_EQ(ClassifyObjectStoreError("not found: node-0/snap-1/MANIFEST"), ObjectStoreError::kNotFound);

  EXPECT_FALSE(IsObjectNotFound("unsupported: s3 object store is not available in this build"));
  EXPECT_EQ(ClassifyObjectStoreError("unsupported: s3 object store is not available in this build"),
            ObjectStoreError::kUnsupported);

  EXPECT_EQ(ClassifyObjectStoreError("io error: object store local put a/b: disk full"), ObjectStoreError::kIo);
  EXPECT_EQ(ClassifyObjectStoreError("checksum mismatch: object size mismatch: expected 1 bytes, got 2 bytes"),
            ObjectStoreError::kChecksum);
  // 无前缀的失败按 io 兜底（调用方可以安全重试/告警）。
  EXPECT_EQ(ClassifyObjectStoreError("some random failure"), ObjectStoreError::kIo);
  EXPECT_FALSE(IsObjectNotFound("some random failure"));

  EXPECT_TRUE(VerifyObjectFileInfo(ObjectFileInfo{10, 0x1234U}, ObjectFileInfo{10, 0x1234U}, nullptr));
  std::string error;
  EXPECT_FALSE(VerifyObjectFileInfo(ObjectFileInfo{10, 0x1234U}, ObjectFileInfo{10, 0x9999U}, &error));
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum);
}

// ───────────────────── P4c：LocalObjectStore 真实错误路径（参数/形状/权限/发布） ─────────────────────

TEST(ObjectStoreTest, LocalStoreDerivesUriWhenNormalizedUriIsEmpty) {
  const auto root = TempDir("uri-fallback");
  LocalObjectStore store(root, "");
  EXPECT_EQ(store.Root(), root);
  EXPECT_FALSE(store.Uri().empty());
#if !defined(_WIN32)
  // POSIX 绝对路径 → "file://" + "/abs/root"。
  EXPECT_EQ(store.Uri(), PathToFileUri(root));
#endif
}

TEST(ObjectStoreTest, LocalStoreRejectsUnusableRoot) {
  const auto base = TempDir("unusable-root");
  const auto root_file = (fs::path(base) / "root.bin").string();
  ASSERT_TRUE(WriteAll(root_file, "x"));
  LocalObjectStore store(root_file, PathToFileUri(root_file));
  std::string error;

  // root 本身是普通文件：staging 目录无法创建（ENOTDIR）。
  EXPECT_FALSE(store.Put("a/b", "v", 1, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kIo);

  // List：root 存在但不是目录。
  std::vector<ObjectInfo> objects;
  EXPECT_FALSE(store.List("", &objects, &error));
  EXPECT_NE(error.find("not a directory"), std::string::npos) << error;

  // Get/Exists/Delete：目标路径的 stat 在非目录 root 下失败。
  // 平台差异（P0-3）：POSIX 报 ENOTDIR（io error，不是 not-found）；Windows 的 Win32 错误
  // 模型把"路径中间一级是普通文件"报成 ERROR_PATH_NOT_FOUND（映射到
  // errc::no_such_file_or_directory），所以 Windows 上这三个调用按 not-found 语义收口：
  // Get=not found、Exists=成功且 *exists=false、Delete=幂等成功。这里只按平台断言**真实**
  // 语义，不放宽 POSIX 断言，也不为这个角落改产品的 stat 分类逻辑。
  std::string data;
  bool exists = true;
#if defined(_WIN32)
  EXPECT_FALSE(store.Get("a", &data, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << "Windows: ENOTDIR 等价错误是 not-found, got: " << error;
  EXPECT_TRUE(store.Exists("a", &exists, &error)) << error;
  EXPECT_FALSE(exists);
  EXPECT_TRUE(store.Delete("a", &error)) << "Windows: not-found 删除按幂等成功处理, got: " << error;
#else
  EXPECT_FALSE(store.Get("a", &data, &error));
  EXPECT_FALSE(IsObjectNotFound(error)) << error;
  EXPECT_FALSE(store.Exists("a", &exists, &error));
  EXPECT_FALSE(store.Delete("a", &error));
#endif
}

TEST(ObjectStoreTest, LocalStoreRejectsInvalidArgumentsAndObjectShapes) {
  const auto root = TempDir("shapes");
  LocalObjectStore store(root, PathToFileUri(root));
  std::string error;

  // 参数校验：null 输出/空路径一律显式失败，不崩溃。
  EXPECT_FALSE(store.Get("k", nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  bool exists = false;
  EXPECT_FALSE(store.Exists("k", nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  std::vector<ObjectInfo> objects;
  EXPECT_FALSE(store.List("", nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  EXPECT_FALSE(store.PutFile("k", "", nullptr, &error));
  EXPECT_NE(error.find("source path is empty"), std::string::npos) << error;
  EXPECT_FALSE(store.GetFile("k", "", nullptr, &error));
  EXPECT_NE(error.find("destination path is empty"), std::string::npos) << error;

  // 目录不是对象：Get=io error（not a regular file）、Exists=查询成功但 false、Delete=io error。
  const auto directory_object = (fs::path(root) / "objects" / "dir").string();
  std::error_code ignored;
  fs::create_directories(directory_object, ignored);
  std::string data;
  EXPECT_FALSE(store.Get("objects/dir", &data, &error));
  EXPECT_NE(error.find("not a regular file"), std::string::npos) << error;
  exists = true;
  EXPECT_TRUE(store.Exists("objects/dir", &exists, &error)) << error;
  EXPECT_FALSE(exists);
  EXPECT_FALSE(store.Delete("objects/dir", &error));
  EXPECT_NE(error.find("is a directory"), std::string::npos) << error;

  // GetFile 目标父目录不存在：part 文件无法创建（真实 fopen 失败路径）。
  const auto missing_parent = (fs::path(root) / "no-such-dir" / "state.bin").string();
  ASSERT_TRUE(store.Put("objects/state.bin", "abc", 3, &error)) << error;
  EXPECT_FALSE(store.GetFile("objects/state.bin", missing_parent, nullptr, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(fs::exists(missing_parent));
  EXPECT_FALSE(fs::exists(missing_parent + ".part"));

  // GetFileVerified 成功路径回填 info。
  ObjectFileInfo expected{3, Crc32("abc", 3)};
  ObjectFileInfo actual;
  const auto download = (fs::path(root) / "verified.bin").string();
  EXPECT_TRUE(store.GetFileVerified("objects/state.bin", download, expected, &actual, &error)) << error;
  EXPECT_EQ(actual.bytes, expected.bytes);
  EXPECT_EQ(actual.crc32, expected.crc32);
}

#if !defined(_WIN32)

TEST(ObjectStoreTest, LocalStoreRefusesSymlinkObject) {
  const auto root = TempDir("symlink-object");
  const auto outside = TempDir("symlink-object-outside");
  const auto target = (fs::path(outside) / "target.bin").string();
  ASSERT_TRUE(WriteAll(target, "outside"));
  std::error_code link_error;
  fs::create_symlink(fs::path(target), fs::path(root) / "link.bin", link_error);
  if (link_error) {
    GTEST_SKIP() << "cannot create symlink: " << link_error.message();
  }
  LocalObjectStore store(root, PathToFileUri(root));
  std::string error;
  std::string data;
  // ResolveExistingFile 对目标本身是符号链接时拒绝（不跟随）。
  EXPECT_FALSE(store.Get("link.bin", &data, &error));
  EXPECT_NE(error.find("symbolic link"), std::string::npos) << error;
  bool exists = true;
  EXPECT_FALSE(store.Exists("link.bin", &exists, &error));
  EXPECT_NE(error.find("symbolic link"), std::string::npos) << error;
  EXPECT_FALSE(store.Delete("link.bin", &error));
  EXPECT_NE(error.find("symbolic link"), std::string::npos) << error;
  EXPECT_TRUE(fs::exists(target)) << "拒绝跟随符号链接时不得删除目标";
}

TEST(ObjectStoreTest, LocalStoreReportsStagingFailures) {
  if (RunningAsRoot()) {
    GTEST_SKIP() << "chmod 故障注入在 root 下无效";
  }
  const auto root = TempDir("staging-fail");
  LocalObjectStore store(root, PathToFileUri(root));
  std::string error;
  const auto internal = fs::path(root) / LocalObjectStore::kInternalDirectoryName;

  // 1) 内部目录是普通文件 → staging 目录无法创建。
  ASSERT_TRUE(WriteAll(internal.string(), "not-a-directory"));
  EXPECT_FALSE(store.Put("a/b", "v", 1, &error));
  EXPECT_NE(error.find("cannot create staging directory"), std::string::npos) << error;

  // 2) staging 目录本身是符号链接 → 不是普通目录，拒绝写入。
  std::error_code ignored;
  fs::remove(internal, ignored);
  const auto outside = TempDir("staging-fail-outside");
  ASSERT_TRUE(fs::create_directories(internal, ignored));
  std::error_code link_error;
  fs::create_directory_symlink(fs::path(outside), internal / "tmp", link_error);
  if (!link_error) {
    EXPECT_FALSE(store.Put("a/b", "v", 1, &error));
    EXPECT_NE(error.find("not a plain directory"), std::string::npos) << error;
  }
  fs::remove(internal / "tmp", ignored);

  // 3) staging 目录不可写 → staged 文件创建失败；PutFile 的目标 staging 也失败。
  ASSERT_TRUE(fs::create_directories(internal / "tmp", ignored));
  ASSERT_TRUE(ChmodPath((internal / "tmp").string(), 0555));
  EXPECT_FALSE(store.Put("a/b", "v", 1, &error));
  EXPECT_NE(error.find("cannot create staged file"), std::string::npos) << error;
  const auto source = (fs::path(root) / "source.bin").string();
  ASSERT_TRUE(WriteAll(source, MakePattern(128)));
  EXPECT_FALSE(store.PutFile("a/b", source, nullptr, &error));
  EXPECT_NE(error.find("cannot create staged file"), std::string::npos) << error;
  ASSERT_TRUE(ChmodPath((internal / "tmp").string(), 0755));

  // 4) 目标父目录的一级是普通文件 → 建父目录失败（旧对象不受影响）。
  fs::remove_all(internal, ignored);
  const auto component_file = (fs::path(root) / "a").string();
  ASSERT_TRUE(WriteAll(component_file, "x"));
  EXPECT_FALSE(store.Put("a/b", "v", 1, &error));
  EXPECT_NE(error.find("cannot create parent directory"), std::string::npos) << error;
  EXPECT_FALSE(store.PutFile("a/b", source, nullptr, &error));
  fs::remove(component_file, ignored);
}

TEST(ObjectStoreTest, LocalStoreReportsPublishAndDeleteFailures) {
  if (RunningAsRoot()) {
    GTEST_SKIP() << "chmod 故障注入在 root 下无效";
  }
  const auto root = TempDir("publish-fail");
  const auto local = std::make_unique<LocalObjectStore>(root, PathToFileUri(root));
  std::string error;
  ASSERT_TRUE(local->Put("ro/first.bin", "old", 3, &error)) << error;
  const auto source = (fs::path(root) / "publish-source.bin").string();
  ASSERT_TRUE(WriteAll(source, MakePattern(64)));

  // 目标父目录只读 → rename 发布失败；只清理 staging，不破坏旧对象。
  const auto ro_dir = fs::path(root) / "ro";
  ASSERT_TRUE(ChmodPath(ro_dir.string(), 0555));
  EXPECT_FALSE(local->Put("ro/second.bin", "v", 1, &error));
  EXPECT_NE(error.find("publish failed"), std::string::npos) << error;
  EXPECT_FALSE(local->PutFile("ro/third.bin", source, nullptr, &error));
  EXPECT_NE(error.find("publish failed"), std::string::npos) << error;
  std::string data;
  EXPECT_TRUE(local->Get("ro/first.bin", &data, &error)) << error;
  EXPECT_EQ(data, "old");
  ASSERT_TRUE(ChmodPath(ro_dir.string(), 0755));

  // GetFile 发布到已存在的目录 → rename 失败（part 清理）。
  const auto directory_target = (fs::path(root) / "as-directory").string();
  std::error_code ignored;
  fs::create_directories(directory_target, ignored);
  EXPECT_FALSE(local->GetFile("ro/first.bin", directory_target, nullptr, &error));
  EXPECT_NE(error.find("publish failed"), std::string::npos) << error;
  EXPECT_FALSE(fs::exists(directory_target + ".part"));

  // Delete：父目录只读 → 删除失败。
  ASSERT_TRUE(local->Put("locked/victim.bin", "v", 1, &error)) << error;
  ASSERT_TRUE(ChmodPath((fs::path(root) / "locked").string(), 0555));
  EXPECT_FALSE(local->Delete("locked/victim.bin", &error));
  EXPECT_NE(error.find("cannot remove object"), std::string::npos) << error;
  ASSERT_TRUE(ChmodPath((fs::path(root) / "locked").string(), 0755));
  EXPECT_TRUE(local->Delete("locked/victim.bin", &error)) << error;
}

TEST(ObjectStoreTest, LocalStoreReportsPermissionDenied) {
  if (RunningAsRoot()) {
    GTEST_SKIP() << "chmod 故障注入在 root 下无效";
  }
  const auto root = TempDir("permission");
  LocalObjectStore store(root, PathToFileUri(root));
  std::string error;
  ASSERT_TRUE(store.Put("objects/locked.bin", "payload", 7, &error)) << error;
  ASSERT_TRUE(store.Put("protected/inside.bin", "x", 1, &error)) << error;
  const auto object_path = (fs::path(root) / "objects" / "locked.bin").string();

  // 1) 对象文件不可读 → fopen 失败（Get/GetFile 的真实 I/O 错误）。
  ASSERT_TRUE(ChmodPath(object_path, 0000));
  std::string data;
  EXPECT_FALSE(store.Get("objects/locked.bin", &data, &error));
  EXPECT_NE(error.find("cannot open object"), std::string::npos) << error;
  EXPECT_FALSE(store.GetFile("objects/locked.bin", (fs::path(root) / "dl.bin").string(), nullptr, &error));
  EXPECT_NE(error.find("cannot open object"), std::string::npos) << error;
  ASSERT_TRUE(ChmodPath(object_path, 0644));

  // 2) 中间目录不可搜索 → stat 失败（Exists/Delete 的 io error，不是 not-found）。
  const auto protected_dir = fs::path(root) / "protected";
  ASSERT_TRUE(ChmodPath(protected_dir.string(), 0000));
  bool exists = true;
  EXPECT_FALSE(store.Exists("protected/inside.bin", &exists, &error));
  EXPECT_FALSE(IsObjectNotFound(error)) << error;
  EXPECT_FALSE(store.Delete("protected/inside.bin", &error));
  EXPECT_FALSE(IsObjectNotFound(error)) << error;
  ASSERT_TRUE(ChmodPath(protected_dir.string(), 0755));
  EXPECT_TRUE(store.Delete("protected/inside.bin", &error)) << error;

  // 3) root 不可搜索 → canonicalize/写入失败（Put/Get 的 io error）。
  ASSERT_TRUE(ChmodPath(root, 0000));
  EXPECT_FALSE(store.Put("a/b", "v", 1, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(store.Get("objects/locked.bin", &data, &error));
  ASSERT_TRUE(ChmodPath(root, 0755));
  EXPECT_TRUE(store.Get("objects/locked.bin", &data, &error)) << error;
  EXPECT_EQ(data, "payload");
}

#endif  // !defined(_WIN32)

// ───────────────────── P4c：URI 解析 / 完整性校验的错误路径 ─────────────────────

TEST(ObjectStoreTest, ParseRejectsUnsafeUriShapes) {
  const std::vector<std::pair<std::string, std::string>> cases = {
      // file URI 形态
      {"file:///tmp/a\\b", "must use '/' separators"},
      {std::string("file:///tmp/a\x01b"), "control character"},
      {"file://relative/path", "file:///absolute/path"},
      {"file:///C:/bad", ""},  // 该形态在纯解析层是合法的 Windows 盘符形式，只验证不崩溃
      // s3 形态
      {std::string("s3://bucket/a\x01b"), "control character"},
      {"s3://bucket/a b", "invalid character"},
      {"s3://bucket/a?b", "invalid character"},
      {std::string("s3://") + std::string(300, 'a'), "too long"},
      {"s3://bucket!/prefix", "invalid character"},
      {"s3://bucket/a/../b", "'..' segments"},
      // scheme / 空 URI
      {"http://host/bucket", "unsupported scheme"},
      {"://missing-scheme", "malformed scheme"},
      {"", "URI is empty"},
  };
  for (std::size_t index = 0; index < cases.size(); ++index) {
    SCOPED_TRACE("case " + std::to_string(index) + ": " + cases[index].first);
    ObjectStoreUri parsed;
    std::string error;
    const bool ok = ParseObjectStoreUri(cases[index].first, &parsed, &error);
    if (cases[index].second.empty()) {
      EXPECT_TRUE(ok) << error;
      continue;
    }
    EXPECT_FALSE(ok);
    EXPECT_NE(error.find(cases[index].second), std::string::npos) << "got: " << error;
  }

  // `file:///C:/...`（三斜杠 + 盘符）解析成功且 root 规范化为 `C:/...`。
  ObjectStoreUri windows_unit;
  std::string error;
  EXPECT_TRUE(ParseObjectStoreUri("file:///C:/Users/x", &windows_unit, &error)) << error;
  EXPECT_EQ(windows_unit.scheme, "file");
  EXPECT_EQ(windows_unit.root, "C:/Users/x");

  // 输出指针为空：显式失败。
  EXPECT_FALSE(ParseObjectStoreUri("file:///tmp/x", nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;

  // file:///C:/... 的本地根合法性是平台相关的：
  //   - Windows：盘符绝对路径合法 → MakeObjectStore 必须能构造（P0-3）；
  //   - POSIX：`C:/...` 不以 '/' 开头，不是绝对路径 → 必须拒绝（不产生对象存储）。
  error.clear();
#if defined(_WIN32)
  EXPECT_NE(MakeObjectStore("file:///C:/Users/x", &error), nullptr) << error;
  EXPECT_TRUE(error.empty()) << error;
#else
  EXPECT_EQ(MakeObjectStore("file:///C:/Users/x", &error), nullptr);
  EXPECT_FALSE(error.empty());
#endif

  // VerifyObjectFileInfo：size 不一致与 crc 不一致分别报 checksum。
  error.clear();
  EXPECT_FALSE(VerifyObjectFileInfo(ObjectFileInfo{9, 0x1U}, ObjectFileInfo{10, 0x1U}, &error));
  EXPECT_NE(error.find("size mismatch"), std::string::npos) << error;
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kChecksum);
}

}  // namespace bustub::replication
