//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_object_store_internal.h
//
// Identification: src/replication/s3_object_store_internal.h
//
// P3：可选 S3 ObjectStore Adapter 的内部共享层（实现细节，不属于 61 条兼容 API）。
//
// 这里放两个后端（aws-sdk-cpp / libcurl）共用的：
//   - 环境变量配置解析与校验（`S3Config`）；
//   - 错误串构造（保持 object_store.h 的四类前缀）；
//   - URI bucket/prefix 与相对 key 的互转、List 前缀归一化；
//   - RFC3986 编码、重试退避、CRC32 增量、下载落盘原子发布、ISO8601 时间；
//   - 共享凭据文件解析（INI），供 curl 后端的凭据链使用。
//
// 本层**不依赖任何第三方库**（纯标准库），因此默认 OFF 构建也会编译并可用单测覆盖；
// 只有真实后端的 .cpp 才依赖 SDK/curl。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "replication/object_store.h"

namespace bustub::replication::s3_internal {

/** 客户端完整配置（构造时从 URI + 环境变量定稿，运行期只读）。 */
struct S3Config {
  std::string bucket;               ///< s3://<bucket>/...
  std::string root_prefix;          ///< URI prefix（无首尾 '/'；空 = bucket 根）
  std::string normalized_uri;       ///< 规范化 URI（日志/证据用）

  bool custom_endpoint{false};      ///< 是否显式配置了 endpoint（MinIO 等）
  bool endpoint_tls{true};          ///< 自定义 endpoint 是否 https
  std::string endpoint_host;        ///< 自定义 endpoint 的 host[:port]（无 scheme/path）
  std::string endpoint_path_prefix; ///< 自定义 endpoint 的 path 前缀（无尾 '/'，可空）

  bool path_style{false};           ///< true = path-style（`/bucket/key`）
  std::string region{"us-east-1"};

  int connect_timeout_ms{3000};
  int request_timeout_ms{30000};
  int max_attempts{4};              ///< 含首次尝试
  int initial_retry_delay_ms{100};
  int max_retry_delay_ms{5000};
  int list_page_size{1000};         ///< ListObjectsV2 单页 key 数（1..1000）

  std::uint64_t max_get_bytes{256ULL * 1024ULL * 1024ULL};
  std::uint64_t max_put_file_bytes{5ULL * 1024ULL * 1024ULL * 1024ULL};
};

/** 各配置项的上限（与 S3 单次 PUT 上限对齐）。 */
inline constexpr std::uint64_t kS3SinglePutLimitBytes = 5ULL * 1024ULL * 1024ULL * 1024ULL;

/**
 * 从 URI 解析结果 + 环境变量装载配置。
 *
 * 失败返回 false + `io error: s3 object store config ...`（便于调用方分类）；
 * 不读取凭据、不发起网络请求。环境变量非法（如超时不是数字）会显式失败。
 */
auto LoadConfig(const ObjectStoreUri &parsed, S3Config *config, std::string *error) -> bool;

// ───────────────────────────── 环境变量（不记录值） ─────────────────────────────

/** 读环境变量；不存在返回空串。 */
auto EnvValue(const char *name) -> std::string;
/** 依次尝试多个环境变量，返回第一个非空值。 */
auto EnvFirstOf(std::initializer_list<const char *> names) -> std::string;
/** 解析布尔环境变量：1/true/yes/on = true，0/false/no/off = false；非法返回 false + valid=false。 */
auto ParseEnvBool(const std::string &text, bool *valid) -> bool;
/** 解析整数环境变量并做上下界校验；非法/越界返回 false + valid=false。 */
auto ParseEnvInt(const std::string &text, int minimum, int maximum, bool *valid) -> int;
auto ParseEnvUint64(const std::string &text, std::uint64_t minimum, std::uint64_t maximum, bool *valid) -> std::uint64_t;

// ───────────────────────────────── 错误串 ─────────────────────────────────

/** `io error: object store s3 <operation> <key>: <detail>`（key 为空时省略 key 段）。 */
auto IoError(const char *operation, const std::string &key, const std::string &detail) -> std::string;
/** `not found: <key>`（仅 Get/GetFile 使用）。 */
auto NotFoundError(const std::string &key) -> std::string;
/** 配置错误：`io error: object store s3 config: <detail>`。 */
auto ConfigError(const std::string &detail) -> std::string;
/** 截断错误正文（避免把超长服务端 XML/header 塞进错误串）。 */
auto TruncateDetail(std::string text, std::size_t max_bytes) -> std::string;

// ─────────────────────────── key / prefix / 编码 ───────────────────────────

/** 相对 key → bucket 内完整 key（root_prefix + '/' + key）。 */
auto FullObjectKey(const S3Config &config, const std::string &relative_key) -> std::string;
/** bucket 内完整 key → 相对 key；不在 root_prefix 之下返回空串。 */
auto RelativeObjectKey(const S3Config &config, const std::string &full_key) -> std::string;
/** object_store.h 的 List(prefix) 语义归一化（目录形式加 '/'；空 = 全部）。 */
auto NormalizeListPrefix(const std::string &prefix, std::string *match_prefix, std::string *error) -> bool;
/** List 的远端 prefix（root_prefix + match_prefix）。 */
auto RemoteListPrefix(const S3Config &config, const std::string &match_prefix) -> std::string;
/** RFC3986 百分号编码（unreserved 不编码；preserve_slash=true 时 '/' 保留）。 */
auto UrlEncode(const std::string &text, bool preserve_slash) -> std::string;
/** 构造 canonical query：pairs 按 encoded key/value 字典序排序后 `k=v&...`（空 = ""）。 */
auto BuildCanonicalQuery(const std::vector<std::pair<std::string, std::string>> &pairs) -> std::string;

// ───────────────────────────── 重试 / 状态分类 ─────────────────────────────

/** HTTP 状态是否可重试（5xx / 429 / 408 / 425）。 */
auto IsRetryableHttpStatus(long status) -> bool;
/** 第 attempt_index 次重试前的退避毫秒（指数 + 抖动，1..max_delay_ms）。 */
auto RetryDelayMs(int initial_delay_ms, int max_delay_ms, int attempt_index) -> int;

// ───────────────────────────── 本地文件 / 校验 ─────────────────────────────

/** CRC32 增量累加器（与 `replication/crc32.h` 的 Crc32 同多项式）。 */
class Crc32Accumulator {
 public:
  /** 追加一段数据并累加 CRC32；不去重、不对齐，可多次调用（非线程安全）。 */
  void Update(const char *data, std::size_t length);
  /** 返回最终 CRC32（已按位取反）；不改变累加器状态，可重复调用。 */
  auto Value() const -> std::uint32_t;

 private:
  std::uint32_t state_{0xFFFFFFFFU};
};

/**
 * 预扫描本地文件：返回字节数 + CRC32（PutFile 回填 ObjectFileInfo / 上传前算 size 用）。
 * 超过 max_bytes 返回 false + detail（不读完整文件）。
 */
auto ScanLocalFile(const std::string &path, std::uint64_t max_bytes, std::uint64_t *size, std::uint32_t *crc32,
                   std::string *detail) -> bool;

/**
 * 下载落盘：把 `<destination>.part`（已写完并 fsync）原子发布为 `<destination>`。
 * 失败返回 false + detail；调用方负责清理 staging。
 */
auto PublishDownloadedFile(const std::string &staging_path, const std::string &destination_path,
                           std::string *detail) -> bool;

// ───────────────────────────────── 时间 ─────────────────────────────────

/** Unix epoch 毫秒 → `YYYY-MM-DDTHH:MM:SS.mmmZ`；非法输入返回空串。 */
auto FormatIso8601Utc(std::int64_t epoch_ms) -> std::string;
/** S3 `<LastModified>` → epoch 毫秒；解析失败返回 0。 */
auto ParseIso8601UtcToEpochMs(const std::string &text) -> std::int64_t;

// ─────────────────────────── 共享凭据文件解析 ───────────────────────────

/** 共享凭据/配置文件里的一个 profile（只保留密钥字段，secret 不打印）。 */
struct SharedCredentialsProfile {
  std::string access_key;
  std::string secret_key;
  std::string session_token;
  auto Empty() const -> bool { return access_key.empty() || secret_key.empty(); }
};

/**
 * 解析 AWS 共享凭据 INI 文件，取指定 profile。
 *
 * 同时兼容 `~/.aws/credentials`（`[default]` / `[name]`）与 `~/.aws/config`
 * （`[default]` / `[profile name]`）两种 section 写法。文件不存在/读失败返回 false +
 * detail；profile 不存在返回 false（不把文件内容写进 detail）。
 */
auto ParseSharedCredentialsFile(const std::string &path, const std::string &profile,
                                SharedCredentialsProfile *out, std::string *detail) -> bool;

/** 默认共享凭据文件路径（`$AWS_SHARED_CREDENTIALS_FILE` 优先；否则 ~/.aws/credentials）。 */
auto DefaultSharedCredentialsPath() -> std::string;
/** 默认共享配置（config）文件路径（`$AWS_CONFIG_FILE` 优先；否则 ~/.aws/config）。 */
auto DefaultAwsConfigPath() -> std::string;

// ───────────────────────────── 后端工厂（P3） ─────────────────────────────

/**
 * 构造真实后端对象（由 `s3_object_store.cpp` 按编译期宏二选一调用）。
 * 前置条件：`LoadConfig` 已成功；构造不发起网络请求、不读凭据。
 */
auto MakeAwsSdkObjectStore(const S3Config &config) -> std::unique_ptr<ObjectStore>;
auto MakeCurlObjectStore(const S3Config &config) -> std::unique_ptr<ObjectStore>;

}  // namespace bustub::replication::s3_internal
