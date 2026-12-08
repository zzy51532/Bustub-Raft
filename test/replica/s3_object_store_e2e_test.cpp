//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_object_store_e2e_test.cpp
//
// Identification: test/replica/s3_object_store_e2e_test.cpp
//
// P3：S3 Adapter 的 **end-to-end** 测试（真实网络 I/O，跑 MinIO / S3 兼容服务）。
//
// 运行前置（全部通过环境变量提供；缺任何一项 => GTEST_SKIP，**不伪造通过**）：
//   - 构建：`cmake -S . -B build-linux -DBUSTUB_ENABLE_S3=ON`（OFF 构建恒 SKIP）；
//   - `BUSTUB_S3_E2E_ENDPOINT`（或 `BUSTUB_S3_ENDPOINT` / `AWS_ENDPOINT_URL`）：
//     S3 兼容服务地址，如 `http://127.0.0.1:19000`；
//   - `BUSTUB_S3_E2E_BUCKET`：已存在的 bucket（脚本会先创建）；
//   - 凭据：`AWS_ACCESS_KEY_ID` + `AWS_SECRET_ACCESS_KEY`（或 shared credentials 文件）；
//   - 可选 `BUSTUB_S3_E2E_REGION`（默认 `us-east-1`）。
//
// 一键脚本：`scripts/linux/run_s3_e2e_minio.sh`（docker 起 MinIO → 建 bucket → 跑本测试）；
// 没有 docker/endpoint/凭据时脚本输出 SKIP、本测试 GTEST_SKIP，而不是"绿着通过"。
//
// 覆盖：Put/Get/Exists/Delete 往返（含覆盖写、幂等删除、not-found 分类）、List 前缀
// 过滤与 continuation-token 分页（强制 page size=2）、PutFile/GetFile 流式往返
// （size+CRC 回填）、空对象、含空格/加号/等号等需要 URL 编码的 key。
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "replication/crc32.h"
#include "replication/object_store.h"
#include "replication/s3_object_store.h"

namespace bustub::replication {
namespace {

namespace fs = std::filesystem;

std::atomic<int> g_temp_counter{0};

void SetEnvValue(const char *name, const char *value) {
#if defined(_WIN32)
  ::_putenv_s(name, value);
#else
  ::setenv(name, value, 1);
#endif
}

auto EnvOr(const char *name, const std::string &fallback) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? fallback : std::string(value);
}

auto HasEnv(const char *name) -> bool { return std::getenv(name) != nullptr && std::getenv(name)[0] != '\0'; }

auto ProcessId() -> long {
#if defined(_WIN32)
  return static_cast<long>(::_getpid());
#else
  return static_cast<long>(::getpid());
#endif
}

auto TempFilePath(const std::string &suffix) -> std::string {
  const auto name = "bustub-s3-e2e-" + std::to_string(ProcessId()) + "-" +
                    std::to_string(g_temp_counter.fetch_add(1)) + suffix;
  return (fs::temp_directory_path() / name).string();
}

auto ReadFileContent(const std::string &path) -> std::string {
  std::ifstream stream(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
}

auto WriteFileContent(const std::string &path, const std::string &content) -> bool {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  if (!stream.is_open()) {
    return false;
  }
  stream.write(content.data(), static_cast<std::streamsize>(content.size()));
  return stream.good();
}

auto RemoveQuietly(const std::string &path) -> void {
  std::error_code ignored;
  fs::remove(fs::path(path), ignored);
}

/** 是否有可用于 e2e 的凭据（只检查"存在性"，不读取/打印值）。 */
auto HasAmbientCredentials() -> bool {
  if (HasEnv("AWS_ACCESS_KEY_ID") && HasEnv("AWS_SECRET_ACCESS_KEY")) {
    return true;
  }
  if (HasEnv("AWS_PROFILE") || HasEnv("AWS_DEFAULT_PROFILE") || HasEnv("AWS_SHARED_CREDENTIALS_FILE")) {
    return true;
  }
  const auto home = EnvOr("HOME", EnvOr("USERPROFILE", ""));
  return !home.empty() && fs::exists(fs::path(home) / ".aws" / "credentials");
}

struct E2EConfig {
  bool enabled{false};
  std::string uri;
  std::string bucket;
  std::string endpoint;
  std::string region;
  std::string run_prefix;
};

/**
 * 读取 e2e 配置；不满足前置条件时返回 enabled=false + 明确 skip 原因
 * （原因只包含环境变量名，不包含任何凭据值）。
 */
auto LoadE2EConfig(std::string *skip_reason) -> E2EConfig {
  E2EConfig config;
  if (!IsS3AdapterCompiledIn()) {
    *skip_reason =
        "BUSTUB_ENABLE_S3=OFF: configure with -DBUSTUB_ENABLE_S3=ON (requires aws-sdk-cpp or libcurl) to run S3 e2e";
    return config;
  }
  config.endpoint = EnvOr("BUSTUB_S3_E2E_ENDPOINT", EnvOr("BUSTUB_S3_ENDPOINT", EnvOr("AWS_ENDPOINT_URL", "")));
  if (config.endpoint.empty()) {
    *skip_reason = "no endpoint: set BUSTUB_S3_E2E_ENDPOINT (e.g. http://127.0.0.1:19000 for MinIO)";
    return config;
  }
  config.bucket = EnvOr("BUSTUB_S3_E2E_BUCKET", "");
  if (config.bucket.empty()) {
    *skip_reason = "no bucket: set BUSTUB_S3_E2E_BUCKET to an existing bucket";
    return config;
  }
  if (!HasAmbientCredentials()) {
    *skip_reason =
        "no credentials: set AWS_ACCESS_KEY_ID/AWS_SECRET_ACCESS_KEY (or provide a shared credentials profile)";
    return config;
  }
  config.region = EnvOr("BUSTUB_S3_E2E_REGION", EnvOr("AWS_REGION", EnvOr("AWS_DEFAULT_REGION", "us-east-1")));

  const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  config.run_prefix = "bustub-e2e/" + std::to_string(ProcessId()) + "-" + std::to_string(epoch_ms);
  config.uri = "s3://" + config.bucket + "/" + config.run_prefix;

  // 让被测 Adapter 使用与脚本一致的环境变量（不覆盖用户显式设置的值）。
  SetEnvValue("BUSTUB_S3_ENDPOINT", config.endpoint.c_str());
  SetEnvValue("AWS_REGION", config.region.c_str());
  if (!HasEnv("BUSTUB_S3_PATH_STYLE")) {
    SetEnvValue("BUSTUB_S3_PATH_STYLE", "1");  // MinIO/S3 兼容服务默认 path-style
  }
  // 强制小页：让 List 一定跨多页，覆盖 continuation-token 分页逻辑。
  SetEnvValue("BUSTUB_S3_LIST_PAGE_SIZE", "2");
  config.enabled = true;
  return config;
}

class S3ObjectStoreE2ETest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string skip_reason;
    config_ = LoadE2EConfig(&skip_reason);
    if (!config_.enabled) {
      GTEST_SKIP() << skip_reason;
    }
    std::string error;
    store_ = MakeS3ObjectStore(config_.uri, &error);
    ASSERT_NE(store_, nullptr) << error;
  }

  void TearDown() override {
    if (store_ == nullptr) {
      return;
    }
    // 清理本次运行创建的所有对象（按前缀列举后逐个删除；失败不影响测试结论）。
    std::vector<ObjectInfo> objects;
    std::string error;
    if (store_->List("", &objects, &error)) {
      for (const auto &object : objects) {
        store_->Delete(object.key, nullptr);
      }
    }
  }

  E2EConfig config_;
  std::unique_ptr<ObjectStore> store_;
};

}  // namespace

TEST_F(S3ObjectStoreE2ETest, PutGetExistsDeleteRoundTrip) {
  std::string error;
  std::string data = "sentinel";
  EXPECT_FALSE(store_->Get("put-get", &data, &error));
  EXPECT_TRUE(data.empty());
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  EXPECT_EQ(ClassifyObjectStoreError(error), ObjectStoreError::kNotFound) << error;
  // 不泄露凭据：错误串/日志里不得出现 access key / secret（若环境里提供了凭据）。
  const auto access_key = EnvOr("AWS_ACCESS_KEY_ID", "");
  const auto secret_key = EnvOr("AWS_SECRET_ACCESS_KEY", "");
  if (!access_key.empty()) {
    EXPECT_EQ(error.find(access_key), std::string::npos) << "access key leaked into error message";
  }
  if (!secret_key.empty()) {
    EXPECT_EQ(error.find(secret_key), std::string::npos) << "secret key leaked into error message";
  }

  bool exists = true;
  ASSERT_TRUE(store_->Exists("put-get", &exists, &error)) << error;
  EXPECT_FALSE(exists);

  const std::string payload = "hello s3 e2e " + config_.run_prefix;
  ASSERT_TRUE(store_->Put("put-get", payload.data(), payload.size(), &error)) << error;
  ASSERT_TRUE(store_->Exists("put-get", &exists, &error)) << error;
  EXPECT_TRUE(exists);

  ASSERT_TRUE(store_->Get("put-get", &data, &error)) << error;
  EXPECT_EQ(data, payload);

  // 同 key 覆盖写（最后成功写赢）
  const std::string overwritten = "v2";
  ASSERT_TRUE(store_->Put("put-get", overwritten.data(), overwritten.size(), &error)) << error;
  data.clear();
  ASSERT_TRUE(store_->Get("put-get", &data, &error)) << error;
  EXPECT_EQ(data, overwritten);

  ASSERT_TRUE(store_->Delete("put-get", &error)) << error;
  ASSERT_TRUE(store_->Exists("put-get", &exists, &error)) << error;
  EXPECT_FALSE(exists);
  // 删除幂等：不存在的 key 也返回成功
  ASSERT_TRUE(store_->Delete("put-get", &error)) << error;
}

TEST_F(S3ObjectStoreE2ETest, EmptyObjectRoundTrip) {
  std::string error;
  ASSERT_TRUE(store_->Put("empty", nullptr, 0, &error)) << error;
  bool exists = false;
  ASSERT_TRUE(store_->Exists("empty", &exists, &error)) << error;
  EXPECT_TRUE(exists);
  std::string data = "sentinel";
  ASSERT_TRUE(store_->Get("empty", &data, &error)) << error;
  EXPECT_TRUE(data.empty());
  ASSERT_TRUE(store_->Delete("empty", &error)) << error;
}

TEST_F(S3ObjectStoreE2ETest, ListPrefixesAndPagination) {
  std::string error;
  const std::vector<std::string> keys = {"a/one", "a/two", "a/three", "a/four", "a/five", "b/x"};
  for (const auto &key : keys) {
    const std::string payload = "content:" + key;
    ASSERT_TRUE(store_->Put(key, payload.data(), payload.size(), &error)) << error;
  }

  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(store_->List("", &objects, &error)) << error;
  std::vector<std::string> listed_keys;
  for (const auto &object : objects) {
    listed_keys.push_back(object.key);
    EXPECT_GT(object.size, 0U) << object.key;
    EXPECT_GE(object.mtime_ms, 0);
  }
  // 排序契约：按 key 升序（也验证跨页合并没乱序）
  std::vector<std::string> sorted_keys = listed_keys;
  std::sort(sorted_keys.begin(), sorted_keys.end());
  EXPECT_EQ(listed_keys, sorted_keys);
  EXPECT_EQ(listed_keys.size(), keys.size());
  for (const auto &key : keys) {
    EXPECT_NE(std::find(listed_keys.begin(), listed_keys.end(), key), listed_keys.end()) << key;
  }

  // 目录前缀语义：`a/` 返回 a/ 下的 5 个 key（key 保持完整相对 key）
  objects.clear();
  ASSERT_TRUE(store_->List("a/", &objects, &error)) << error;
  EXPECT_EQ(objects.size(), 5U);
  for (const auto &object : objects) {
    EXPECT_EQ(object.key.rfind("a/", 0), 0U) << object.key;
  }

  // 字符串前缀语义
  objects.clear();
  ASSERT_TRUE(store_->List("a/one", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 1U);
  EXPECT_EQ(objects[0].key, "a/one");

  // 不存在的 prefix = 空列表 + true（不是错误）
  objects.clear();
  ASSERT_TRUE(store_->List("no-such-prefix/", &objects, &error)) << error;
  EXPECT_TRUE(objects.empty());
}

TEST_F(S3ObjectStoreE2ETest, PutFileGetFileRoundTrip) {
  std::string error;
  // 1.5 MiB 内容：覆盖 1 MiB 流式块边界
  std::string content;
  content.reserve(1536U * 1024U);
  for (std::size_t i = 0; i < 1536U * 1024U; ++i) {
    content.push_back(static_cast<char>('a' + (i % 26U)));
  }
  const auto source_path = TempFilePath(".src");
  ASSERT_TRUE(WriteFileContent(source_path, content));

  ObjectFileInfo put_info;
  ASSERT_TRUE(store_->PutFile("files/blob", source_path, &put_info, &error)) << error;
  EXPECT_EQ(put_info.bytes, content.size());
  EXPECT_EQ(put_info.crc32, Crc32(content.data(), content.size()));

  const auto destination_path = TempFilePath(".dest");
  ObjectFileInfo get_info;
  ASSERT_TRUE(store_->GetFile("files/blob", destination_path, &get_info, &error)) << error;
  EXPECT_EQ(get_info.bytes, content.size());
  EXPECT_EQ(get_info.crc32, Crc32(content.data(), content.size()));
  EXPECT_EQ(ReadFileContent(destination_path), content);

  // 缺失对象的 GetFile：not found 分类 + 不产生目标文件
  const auto missing_destination = TempFilePath(".missing");
  EXPECT_FALSE(store_->GetFile("files/missing", missing_destination, nullptr, &error));
  EXPECT_TRUE(IsObjectNotFound(error)) << error;
  EXPECT_FALSE(fs::exists(fs::path(missing_destination)));

  RemoveQuietly(source_path);
  RemoveQuietly(destination_path);
  RemoveQuietly(missing_destination);
}

TEST_F(S3ObjectStoreE2ETest, KeysRequiringUrlEncoding) {
  std::string error;
  const std::string key = "dir with space/key + equals = and (parens)/data.txt";
  const std::string payload = "url-encoding-sensitive";
  ASSERT_TRUE(store_->Put(key, payload.data(), payload.size(), &error)) << error;

  std::string data;
  ASSERT_TRUE(store_->Get(key, &data, &error)) << error;
  EXPECT_EQ(data, payload);

  bool exists = false;
  ASSERT_TRUE(store_->Exists(key, &exists, &error)) << error;
  EXPECT_TRUE(exists);

  std::vector<ObjectInfo> objects;
  ASSERT_TRUE(store_->List("dir with space/", &objects, &error)) << error;
  ASSERT_EQ(objects.size(), 1U);
  EXPECT_EQ(objects[0].key, key);

  ASSERT_TRUE(store_->Delete(key, &error)) << error;
}

}  // namespace bustub::replication
