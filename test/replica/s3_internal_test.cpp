//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_internal_test.cpp
//
// Identification: test/replica/s3_internal_test.cpp
//
// P3：S3 共享层单测（配置/错误串/key 映射/编码/重试/CRC/落盘/时间/凭据文件）。
//
// 共享层是纯标准库实现（OFF 构建也编译），因此这些用例不依赖 SDK、网络或凭据。
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "replication/crc32.h"
#include "replication/s3_object_store_internal.h"

namespace bustub::replication::s3_internal {
namespace {

namespace fs = std::filesystem;

std::atomic<int> g_temp_counter{0};

auto TempPath(const std::string &suffix) -> std::string {
#if defined(_WIN32)
  const auto pid = static_cast<long>(::_getpid());
#else
  const auto pid = static_cast<long>(::getpid());
#endif
  const auto name =
      "bustub-s3-internal-" + std::to_string(pid) + "-" + std::to_string(g_temp_counter.fetch_add(1)) + suffix;
  return (fs::temp_directory_path() / name).string();
}

/** 作用域内临时文件（析构清理）。 */
class ScopedFile {
 public:
  explicit ScopedFile(const std::string &content) : path_(TempPath(".tmp")) {
    std::ofstream stream(path_, std::ios::binary | std::ios::trunc);
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
  }
  ScopedFile(const ScopedFile &) = delete;
  auto operator=(const ScopedFile &) -> ScopedFile & = delete;
  ~ScopedFile() {
    std::error_code ignored;
    fs::remove(fs::path(path_), ignored);
  }
  auto Path() const -> const std::string & { return path_; }

 private:
  std::string path_;
};

auto MakeConfig() -> S3Config {
  S3Config config;
  config.bucket = "bucket-a";
  config.root_prefix = "root/prefix";
  config.normalized_uri = "s3://bucket-a/root/prefix";
  return config;
}

}  // namespace

// ───────────────────────────── 编解码 ─────────────────────────────

TEST(S3InternalTest, UrlEncodeFollowsRfc3986) {
  EXPECT_EQ(UrlEncode("abc-_.~", false), "abc-_.~");
  EXPECT_EQ(UrlEncode("a b", false), "a%20b");
  EXPECT_EQ(UrlEncode("a/b", false), "a%2Fb");
  EXPECT_EQ(UrlEncode("a/b", true), "a/b");
  EXPECT_EQ(UrlEncode("key=+&", false), "key%3D%2B%26");
  // 非 ASCII 字节按 UTF-8 原字节百分号编码
  EXPECT_EQ(UrlEncode("\xE4\xB8\xAD", false), "%E4%B8%AD");
  EXPECT_EQ(UrlEncode("", false), "");
}

TEST(S3InternalTest, CanonicalQuerySortsAndEncodes) {
  std::vector<std::pair<std::string, std::string>> pairs;
  pairs.emplace_back("prefix", "a b");
  pairs.emplace_back("list-type", "2");
  pairs.emplace_back("max-keys", "1000");
  EXPECT_EQ(BuildCanonicalQuery(pairs), "list-type=2&max-keys=1000&prefix=a%20b");
  EXPECT_EQ(BuildCanonicalQuery({}), "");
  // continuation token 里的 '+' '/' '=' 必须编码
  EXPECT_EQ(BuildCanonicalQuery({{"continuation-token", "a+b/c=="}}), "continuation-token=a%2Bb%2Fc%3D%3D");
}

// ───────────────────────────── key 映射 ─────────────────────────────

TEST(S3InternalTest, KeyMappingRoundTrips) {
  const auto config = MakeConfig();
  EXPECT_EQ(FullObjectKey(config, "a/b"), "root/prefix/a/b");
  EXPECT_EQ(RelativeObjectKey(config, "root/prefix/a/b"), "a/b");
  EXPECT_EQ(RelativeObjectKey(config, "root/prefix/"), "");
  EXPECT_EQ(RelativeObjectKey(config, "root/other/a"), "");
  EXPECT_EQ(RelativeObjectKey(config, "root/prefix"), "");

  S3Config flat = MakeConfig();
  flat.root_prefix.clear();
  EXPECT_EQ(FullObjectKey(flat, "a/b"), "a/b");
  EXPECT_EQ(RelativeObjectKey(flat, "a/b"), "a/b");
}

TEST(S3InternalTest, ListPrefixNormalizationMatchesLocalSemantics) {
  std::string match_prefix;
  std::string error;
  ASSERT_TRUE(NormalizeListPrefix("", &match_prefix, &error)) << error;
  EXPECT_EQ(match_prefix, "");
  ASSERT_TRUE(NormalizeListPrefix("dir/", &match_prefix, &error)) << error;
  EXPECT_EQ(match_prefix, "dir/");
  ASSERT_TRUE(NormalizeListPrefix("dir", &match_prefix, &error)) << error;
  EXPECT_EQ(match_prefix, "dir");
  ASSERT_TRUE(NormalizeListPrefix("a/b/c/", &match_prefix, &error)) << error;
  EXPECT_EQ(match_prefix, "a/b/c/");
  EXPECT_FALSE(NormalizeListPrefix("/", &match_prefix, &error));
  EXPECT_FALSE(NormalizeListPrefix("a//b", &match_prefix, &error));
  EXPECT_FALSE(NormalizeListPrefix("../x", &match_prefix, &error));

  const auto config = MakeConfig();
  EXPECT_EQ(RemoteListPrefix(config, ""), "root/prefix/");
  EXPECT_EQ(RemoteListPrefix(config, "dir/"), "root/prefix/dir/");
  S3Config flat = MakeConfig();
  flat.root_prefix.clear();
  EXPECT_EQ(RemoteListPrefix(flat, ""), "");
  EXPECT_EQ(RemoteListPrefix(flat, "dir"), "dir");
}

// ───────────────────────────── 重试 / 状态分类 ─────────────────────────────

TEST(S3InternalTest, RetryDelayGrowsAndStaysBounded) {
  for (int attempt = 0; attempt < 10; ++attempt) {
    const auto delay = RetryDelayMs(100, 5000, attempt);
    EXPECT_GE(delay, 1);
    EXPECT_LE(delay, 5000);
  }
  // attempt 0 的抖动范围 [75,125]（initial=100，±25%）
  for (int i = 0; i < 20; ++i) {
    const auto delay = RetryDelayMs(100, 5000, 0);
    EXPECT_GE(delay, 75);
    EXPECT_LE(delay, 125);
  }
  // max_delay 小于 initial 时按 initial 兜底
  const auto clamped = RetryDelayMs(1000, 10, 3);
  EXPECT_GE(clamped, 1);
  EXPECT_LE(clamped, 1000);
}

TEST(S3InternalTest, RetryableHttpStatuses) {
  EXPECT_TRUE(IsRetryableHttpStatus(408));
  EXPECT_TRUE(IsRetryableHttpStatus(425));
  EXPECT_TRUE(IsRetryableHttpStatus(429));
  EXPECT_TRUE(IsRetryableHttpStatus(500));
  EXPECT_TRUE(IsRetryableHttpStatus(502));
  EXPECT_TRUE(IsRetryableHttpStatus(503));
  EXPECT_TRUE(IsRetryableHttpStatus(504));
  EXPECT_FALSE(IsRetryableHttpStatus(400));
  EXPECT_FALSE(IsRetryableHttpStatus(401));
  EXPECT_FALSE(IsRetryableHttpStatus(403));
  EXPECT_FALSE(IsRetryableHttpStatus(404));
  EXPECT_FALSE(IsRetryableHttpStatus(200));
  EXPECT_FALSE(IsRetryableHttpStatus(301));
}

// ───────────────────────────── 环境变量解析 ─────────────────────────────

TEST(S3InternalTest, EnvValueParsers) {
  bool valid = false;
  EXPECT_TRUE(ParseEnvBool("true", &valid));
  EXPECT_TRUE(valid);
  EXPECT_TRUE(ParseEnvBool("ON", &valid));
  EXPECT_FALSE(ParseEnvBool("0", &valid));
  EXPECT_TRUE(valid);
  EXPECT_FALSE(ParseEnvBool("maybe", &valid));
  EXPECT_FALSE(valid);

  EXPECT_EQ(ParseEnvInt("42", 1, 100, &valid), 42);
  EXPECT_TRUE(valid);
  EXPECT_EQ(ParseEnvInt("100", 1, 100, &valid), 100);
  EXPECT_TRUE(valid);
  EXPECT_EQ(ParseEnvInt("0", 1, 100, &valid), 0);
  EXPECT_FALSE(valid);
  EXPECT_EQ(ParseEnvInt("abc", 1, 100, &valid), 0);
  EXPECT_FALSE(valid);
  EXPECT_EQ(ParseEnvInt("12x", 1, 100, &valid), 0);
  EXPECT_FALSE(valid);

  EXPECT_EQ(ParseEnvUint64("268435456", 1024, 1ULL << 30U, &valid), 268435456ULL);
  EXPECT_TRUE(valid);
  EXPECT_EQ(ParseEnvUint64("-1", 0, 100, &valid), 0ULL);
  EXPECT_FALSE(valid);
}

// ───────────────────────────── 错误串 ─────────────────────────────

TEST(S3InternalTest, ErrorStringsUseObjectStorePrefixes) {
  const auto io = IoError("put", "a/b", "disk full");
  EXPECT_EQ(io, "io error: object store s3 put a/b: disk full");
  EXPECT_EQ(ClassifyObjectStoreError(io), ObjectStoreError::kIo);

  const auto not_found = NotFoundError("a/b");
  EXPECT_EQ(not_found, "not found: a/b");
  EXPECT_TRUE(IsObjectNotFound(not_found));

  const auto config_error = ConfigError("bad endpoint");
  EXPECT_EQ(ClassifyObjectStoreError(config_error), ObjectStoreError::kIo);

  const auto long_detail = TruncateDetail(std::string(1000, 'x'), 10);
  EXPECT_EQ(long_detail.size(), 13U);
  EXPECT_EQ(long_detail.substr(10), "...");
}

// ───────────────────────────── CRC / 文件 ─────────────────────────────

TEST(S3InternalTest, Crc32AccumulatorMatchesReference) {
  const std::string payload = "hello bustub s3";
  Crc32Accumulator accumulator;
  accumulator.Update(payload.data(), 5);
  accumulator.Update(payload.data() + 5, payload.size() - 5);
  EXPECT_EQ(accumulator.Value(), Crc32(payload.data(), payload.size()));
  EXPECT_EQ(Crc32Accumulator{}.Value(), 0U);
}

TEST(S3InternalTest, ScanLocalFileReportsSizeAndCrc) {
  const std::string content = "abcde";
  ScopedFile file(content);
  std::uint64_t size = 0;
  std::uint32_t crc = 0;
  std::string detail;
  ASSERT_TRUE(ScanLocalFile(file.Path(), 1024, &size, &crc, &detail)) << detail;
  EXPECT_EQ(size, content.size());
  EXPECT_EQ(crc, Crc32(content.data(), content.size()));

  // 超过上限时显式失败（PutFile 的单次 PUT 5 GiB 保护同款语义）
  detail.clear();
  EXPECT_FALSE(ScanLocalFile(file.Path(), 2, &size, &crc, &detail));
  EXPECT_NE(detail.find("larger than"), std::string::npos) << detail;

  detail.clear();
  EXPECT_FALSE(ScanLocalFile((fs::temp_directory_path() / "bustub-s3-does-not-exist").string(), 1024, &size, &crc,
                             &detail));
  EXPECT_NE(detail.find("cannot open"), std::string::npos) << detail;
}

TEST(S3InternalTest, PublishDownloadedFileIsAtomicReplace) {
  const auto destination = TempPath(".dest");
  {
    std::ofstream old_content(destination, std::ios::binary | std::ios::trunc);
    old_content << "old";
  }
  const auto staging = TempPath(".part");
  {
    std::ofstream staging_stream(staging, std::ios::binary | std::ios::trunc);
    staging_stream << "new-content";
  }
  std::string detail;
  ASSERT_TRUE(PublishDownloadedFile(staging, destination, &detail)) << detail;

  std::ifstream read_back(destination, std::ios::binary);
  std::string content((std::istreambuf_iterator<char>(read_back)), std::istreambuf_iterator<char>());
  EXPECT_EQ(content, "new-content");
  EXPECT_FALSE(fs::exists(fs::path(staging)));

  std::error_code ignored;
  fs::remove(fs::path(destination), ignored);
}

// ───────────────────────────── 时间 ─────────────────────────────

TEST(S3InternalTest, Iso8601RoundTrip) {
  const std::string text = "2026-11-28T09:00:00.123Z";
  const auto epoch_ms = ParseIso8601UtcToEpochMs(text);
  EXPECT_GT(epoch_ms, 0);
  EXPECT_EQ(FormatIso8601Utc(epoch_ms), text);
  // 无毫秒的 S3 时间戳
  EXPECT_GT(ParseIso8601UtcToEpochMs("2026-11-28T09:00:00Z"), 0);
  EXPECT_EQ(ParseIso8601UtcToEpochMs("not-a-timestamp"), 0);
  EXPECT_EQ(ParseIso8601UtcToEpochMs(""), 0);
  EXPECT_EQ(FormatIso8601Utc(-1), "");
}

// ───────────────────────────── 共享凭据文件 ─────────────────────────────

TEST(S3InternalTest, ParseSharedCredentialsFileProfiles) {
  const std::string ini =
      "# comment\n"
      "[default]\n"
      "aws_access_key_id = DEFAULTKEY\n"
      "aws_secret_access_key = DEFAULTSECRET\n"
      "\n"
      "[prod]\n"
      "aws_access_key_id=PRODKEY\n"
      "aws_secret_access_key=PRODSECRET\n"
      "aws_session_token=PRODtoken\n"
      "\n"
      "[profile withspace]\n"
      "aws_access_key_id = SPACEKEY\n"
      "aws_secret_access_key = SPACESECRET\n";
  ScopedFile file(ini);

  SharedCredentialsProfile profile;
  std::string detail;
  ASSERT_TRUE(ParseSharedCredentialsFile(file.Path(), "default", &profile, &detail)) << detail;
  EXPECT_EQ(profile.access_key, "DEFAULTKEY");
  EXPECT_EQ(profile.secret_key, "DEFAULTSECRET");
  EXPECT_EQ(profile.session_token, "");

  detail.clear();
  ASSERT_TRUE(ParseSharedCredentialsFile(file.Path(), "prod", &profile, &detail)) << detail;
  EXPECT_EQ(profile.access_key, "PRODKEY");
  EXPECT_EQ(profile.secret_key, "PRODSECRET");
  EXPECT_EQ(profile.session_token, "PRODtoken");

  detail.clear();
  ASSERT_TRUE(ParseSharedCredentialsFile(file.Path(), "withspace", &profile, &detail)) << detail;
  EXPECT_EQ(profile.access_key, "SPACEKEY");

  detail.clear();
  EXPECT_FALSE(ParseSharedCredentialsFile(file.Path(), "missing", &profile, &detail));
  EXPECT_NE(detail.find("missing"), std::string::npos);
  // 错误串不能泄露已解析到的 secret
  EXPECT_EQ(detail.find("PRODSECRET"), std::string::npos) << detail;

  detail.clear();
  EXPECT_FALSE(ParseSharedCredentialsFile((fs::temp_directory_path() / "bustub-s3-no-such-creds").string(),
                                          "default", &profile, &detail));
  EXPECT_FALSE(detail.empty());
}

}  // namespace bustub::replication::s3_internal
