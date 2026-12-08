//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_object_store_curl.cpp
//
// Identification: src/replication/s3_object_store_curl.cpp
//
// P3：`BUSTUB_ENABLE_S3=ON` 的**回退后端** —— libcurl + 仓库内 SigV4 签名。
//
// 只在配置阶段没有 aws-sdk-cpp、但 `find_package(CURL)` 成功时由 CMake 编入。
// 依赖面：libcurl 开发包（curl/curl.h）+ 标准库；不依赖 OpenSSL 头（SHA-256/HMAC
// 由 `s3_sigv4.cpp` 自带实现）。
//
// 实现要点：
//   - 所有请求带 SigV4 头（host / x-amz-content-sha256 / x-amz-date / 可选
//     x-amz-security-token）；payload hash 为上传内容或空串的 SHA-256；
//   - 凭据链：环境变量 → `~/.aws/credentials` → `~/.aws/config` profile →
//     容器（ECS）凭据 → EC2 IMDSv2；带过期时间的凭据会缓存并在过期前刷新；
//   - 重试退避：网络错误与 5xx/429/408 重试（指数退避 + 抖动，最多 max_attempts）；
//     每次重试重建请求、重新签名、重新打开上传文件，避免半途重传问题；
//   - ListObjectsV2 用 continuation token 分页，按 key 升序返回相对 key；
//   - 错误分类映射到 object_store.h：404 = not found（仅 Get/GetFile），其余 io；
//   - 日志/错误串只含 operation/key/HTTP 状态/S3 错误码，**绝不包含**凭据或 Authorization。
//
//===----------------------------------------------------------------------===//

#include "s3_object_store_internal.h"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>  // NOLINT
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "replication/file_util.h"
#include "s3_sigv4.h"

namespace bustub::replication::s3_internal {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kStreamChunkBytes = 1024U * 1024U;
constexpr std::uint64_t kMaxListResponseBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kMaxMetadataResponseBytes = 256ULL * 1024ULL;
constexpr std::size_t kMaxErrorBodyBytes = 8U * 1024U;
constexpr int kImdsConnectTimeoutMs = 1000;
constexpr int kImdsRequestTimeoutMs = 2000;

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

void EnsureCurlInitialized() {
  static std::once_flag initialized;
  std::call_once(initialized, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

auto DescribeCurlCode(CURLcode code) -> std::string {
  const auto *text = curl_easy_strerror(code);
  return text == nullptr ? "curl error " + std::to_string(static_cast<int>(code)) : std::string(text);
}

auto IsRetryableCurlCode(CURLcode code) -> bool {
  switch (code) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_PARTIAL_FILE:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
      return true;
    default:
      return false;
  }
}

// ───────────────────────────── 凭据链 ─────────────────────────────

/** 极简 JSON 取值：`"field" : "value"`（凭据字段无转义需求，仍处理常见 escape）。 */
auto ExtractJsonStringField(const std::string &json, const std::string &field) -> std::string {
  const auto key = "\"" + field + "\"";
  auto position = json.find(key);
  if (position == std::string::npos) {
    return {};
  }
  position = json.find(':', position + key.size());
  if (position == std::string::npos) {
    return {};
  }
  position = json.find('"', position + 1);
  if (position == std::string::npos) {
    return {};
  }
  std::string value;
  for (std::size_t i = position + 1; i < json.size(); ++i) {
    const char current = json[i];
    if (current == '\\' && i + 1 < json.size()) {
      const char escaped = json[++i];
      switch (escaped) {
        case 'n':
          value.push_back('\n');
          break;
        case 't':
          value.push_back('\t');
          break;
        case 'r':
          value.push_back('\r');
          break;
        default:
          value.push_back(escaped);
          break;
      }
      continue;
    }
    if (current == '"') {
      return value;
    }
    value.push_back(current);
  }
  return {};
}

/** 不携带任何凭据内容的错误串：只描述凭据来源。 */
auto CredentialsError(const std::string &detail) -> std::string {
  return "no usable AWS credentials (" + TruncateDetail(detail, 240) + ")";
}

class CredentialsProvider {
 public:
  CredentialsProvider() = default;

  /** 解析/刷新凭据；失败时 error 是**不含 secret** 的说明串。 */
  auto Get(AwsCredentials *credentials, std::string *error) -> bool {
    std::lock_guard<std::mutex> guard(mutex_);
    const auto now = std::chrono::steady_clock::now();
    const bool expired = loaded_ && expires_at_ != std::chrono::steady_clock::time_point{} && now >= expires_at_;
    if (loaded_ && !expired) {
      *credentials = credentials_;
      return true;
    }
    std::string detail;
    if (Resolve(&detail)) {
      loaded_ = true;
      *credentials = credentials_;
      return true;
    }
    *credentials = AwsCredentials{};
    SetError(error, CredentialsError(detail));
    return false;
  }

 private:
  auto Resolve(std::string *detail) -> bool {
    credentials_ = AwsCredentials{};
    expires_at_ = std::chrono::steady_clock::time_point{};

    // 1) 环境变量（AWS_ACCESS_KEY_ID / AWS_SECRET_ACCESS_KEY / AWS_SESSION_TOKEN）
    const auto env_access = EnvValue("AWS_ACCESS_KEY_ID");
    const auto env_secret = EnvValue("AWS_SECRET_ACCESS_KEY");
    if (!env_access.empty() && !env_secret.empty()) {
      credentials_.access_key = env_access;
      credentials_.secret_key = env_secret;
      credentials_.session_token = EnvValue("AWS_SESSION_TOKEN");
      return true;
    }

    const auto profile = [&] {
      auto name = EnvFirstOf({"AWS_PROFILE", "AWS_DEFAULT_PROFILE"});
      return name.empty() ? std::string("default") : name;
    }();

    // 2) 共享凭据文件 ~/.aws/credentials
    std::string file_detail;
    SharedCredentialsProfile profile_credentials;
    const auto credentials_path = DefaultSharedCredentialsPath();
    if (ParseSharedCredentialsFile(credentials_path, profile, &profile_credentials, &file_detail)) {
      credentials_.access_key = profile_credentials.access_key;
      credentials_.secret_key = profile_credentials.secret_key;
      credentials_.session_token = profile_credentials.session_token;
      return true;
    }

    // 3) 共享配置 ~/.aws/config（支持 [profile name]，凭据键可内联）
    if (ParseSharedCredentialsFile(DefaultAwsConfigPath(), profile, &profile_credentials, &file_detail)) {
      credentials_.access_key = profile_credentials.access_key;
      credentials_.secret_key = profile_credentials.secret_key;
      credentials_.session_token = profile_credentials.session_token;
      return true;
    }

    // 4) 容器（ECS）凭据
    std::string iam_detail;
    if (ResolveContainerCredentials(&iam_detail, detail)) {
      return true;
    }

    // 5) EC2 IMDSv2（AWS_EC2_METADATA_DISABLED=true 可显式关闭）
    const auto metadata_disabled = EnvValue("AWS_EC2_METADATA_DISABLED");
    bool disabled = false;
    if (!metadata_disabled.empty()) {
      bool valid = false;
      const bool parsed_disabled = ParseEnvBool(metadata_disabled, &valid);
      disabled = valid && parsed_disabled;
    }
    if (!disabled) {
      if (ResolveInstanceCredentials(&iam_detail, detail)) {
        return true;
      }
    }

    *detail = "env AWS_ACCESS_KEY_ID/AWS_SECRET_ACCESS_KEY, shared credentials/config profile '" + profile +
              "', container credentials and EC2 IAM role were all unavailable";
    if (!file_detail.empty()) {
      *detail += " [" + file_detail + "]";
    }
    if (!iam_detail.empty()) {
      *detail += " [" + iam_detail + "]";
    }
    return false;
  }

  /** 简单同步 HTTP 请求（凭据链的 ECS/IMDS 用；不签名、不写日志）。 */
  auto HttpFetch(const std::string &method, const std::string &url, const std::vector<std::string> &headers,
                 long timeout_ms, std::string *body, long *status, std::string *error) -> bool {
    EnsureCurlInitialized();
    CURL *handle = curl_easy_init();
    if (handle == nullptr) {
      *error = "curl_easy_init failed";
      return false;
    }
    auto *slist = static_cast<struct curl_slist *>(nullptr);
    for (const auto &header : headers) {
      slist = curl_slist_append(slist, header.c_str());
    }
    std::string response;
    curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::min<long>(timeout_ms, 5000)));
    curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout_ms));
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION,
                     +[](char *data, std::size_t size, std::size_t count, void *userdata) -> std::size_t {
                       auto *out = static_cast<std::string *>(userdata);
                       const auto total = size * count;
                       if (out->size() + total > kMaxMetadataResponseBytes) {
                         return 0;
                       }
                       out->append(data, total);
                       return total;
                     });
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &response);
    if (slist != nullptr) {
      curl_easy_setopt(handle, CURLOPT_HTTPHEADER, slist);
    }
    if (method == "PUT") {
      curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, "PUT");
      curl_easy_setopt(handle, CURLOPT_POSTFIELDS, "");
      curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE, 0L);
    }
    const auto code = curl_easy_perform(handle);
    long response_code = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &response_code);
    curl_slist_free_all(slist);
    curl_easy_cleanup(handle);
    if (code != CURLE_OK) {
      *error = DescribeCurlCode(code);
      return false;
    }
    if (status != nullptr) {
      *status = response_code;
    }
    if (body != nullptr) {
      *body = std::move(response);
    }
    return true;
  }

  auto ResolveContainerCredentials(std::string *iam_detail, std::string *detail) -> bool {
    const auto relative = EnvValue("AWS_CONTAINER_CREDENTIALS_RELATIVE_URI");
    const auto full = EnvValue("AWS_CONTAINER_CREDENTIALS_FULL_URI");
    std::string url;
    if (!relative.empty() && relative.front() == '/') {
      url = "http://169.254.170.2" + relative;
    } else if (!full.empty()) {
      // 安全约束：full URI 只允许回环/ECS 链路本地地址，避免 SSRF。
      const auto lower = full;
      const bool allowed = lower.rfind("http://127.0.0.1", 0) == 0 || lower.rfind("http://localhost", 0) == 0 ||
                           lower.rfind("http://169.254.170.2", 0) == 0 || lower.rfind("http://[::1]", 0) == 0;
      if (!allowed) {
        *iam_detail = "AWS_CONTAINER_CREDENTIALS_FULL_URI host is not allowed";
        return false;
      }
      url = full;
    } else {
      return false;
    }
    std::vector<std::string> headers;
    const auto token = EnvValue("AWS_CONTAINER_AUTHORIZATION_TOKEN");
    if (!token.empty()) {
      headers.emplace_back("Authorization: " + token);
    }
    std::string body;
    long status = 0;
    std::string fetch_error;
    if (!HttpFetch("GET", url, headers, kImdsRequestTimeoutMs, &body, &status, &fetch_error)) {
      *iam_detail = "container credentials request failed: " + fetch_error;
      return false;
    }
    if (status != 200) {
      *iam_detail = "container credentials endpoint returned HTTP " + std::to_string(status);
      return false;
    }
    const auto access = ExtractJsonStringField(body, "AccessKeyId");
    const auto secret = ExtractJsonStringField(body, "SecretAccessKey");
    if (access.empty() || secret.empty()) {
      *iam_detail = "container credentials response is missing keys";
      return false;
    }
    credentials_.access_key = access;
    credentials_.secret_key = secret;
    credentials_.session_token = ExtractJsonStringField(body, "Token");
    ApplyExpiration(ExtractJsonStringField(body, "Expiration"));
    (void)detail;
    return true;
  }

  auto ResolveInstanceCredentials(std::string *iam_detail, std::string *detail) -> bool {
    const std::string base = "http://169.254.169.254";
    std::string token;
    long status = 0;
    std::string fetch_error;
    HttpFetch("PUT", base + "/latest/api/token",
              {"X-aws-ec2-metadata-token-ttl-seconds: 21600"}, kImdsRequestTimeoutMs, &token, &status, &fetch_error);
    token = token.empty() ? std::string() : token;
    std::vector<std::string> headers;
    if (!token.empty()) {
      headers.emplace_back("X-aws-ec2-metadata-token: " + token);
    }
    std::string role_body;
    if (!HttpFetch("GET", base + "/latest/meta-data/iam/security-credentials/", headers, kImdsRequestTimeoutMs,
                   &role_body, &status, &fetch_error) ||
        status != 200 || role_body.empty()) {
      *iam_detail = "instance metadata role lookup failed";
      return false;
    }
    // 角色名可能有多行；取第一行非空文本。
    std::string role;
    for (char value : role_body) {
      if (value == '\n' || value == '\r') {
        break;
      }
      role.push_back(value);
    }
    if (role.empty()) {
      *iam_detail = "instance metadata returned an empty role name";
      return false;
    }
    std::string credentials_body;
    if (!HttpFetch("GET", base + "/latest/meta-data/iam/security-credentials/" + role, headers,
                   kImdsRequestTimeoutMs, &credentials_body, &status, &fetch_error) ||
        status != 200) {
      *iam_detail = "instance metadata credential fetch failed";
      return false;
    }
    const auto access = ExtractJsonStringField(credentials_body, "AccessKeyId");
    const auto secret = ExtractJsonStringField(credentials_body, "SecretAccessKey");
    if (access.empty() || secret.empty()) {
      *iam_detail = "instance metadata credentials are missing keys";
      return false;
    }
    credentials_.access_key = access;
    credentials_.secret_key = secret;
    credentials_.session_token = ExtractJsonStringField(credentials_body, "Token");
    ApplyExpiration(ExtractJsonStringField(credentials_body, "Expiration"));
    (void)detail;
    return true;
  }

  void ApplyExpiration(const std::string &expiration) {
    const auto epoch_ms = ParseIso8601UtcToEpochMs(expiration);
    if (epoch_ms <= 0) {
      // 解析失败：保守地 5 分钟后刷新（不把过期时间当永久）。
      expires_at_ = std::chrono::steady_clock::now() + std::chrono::minutes(5);
      return;
    }
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    auto remaining = epoch_ms - now_ms;
    remaining = std::max<std::int64_t>(remaining - 60000, 1000);  // 提前 60s 刷新
    expires_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(remaining);
  }

  std::mutex mutex_;
  bool loaded_{false};
  AwsCredentials credentials_;
  std::chrono::steady_clock::time_point expires_at_{};
};

// ───────────────────────────── HTTP 传输 ─────────────────────────────

struct RequestTarget {
  std::string host;           ///< Host 头值（host[:port] 或 bucket.host[:port]）
  std::string canonical_uri;  ///< 已编码 path
  std::string url;            ///< 完整 URL（含 query 前）
};

/** 把 `host:port` 拆成 (host, ":port")；IPv6 原样返回。 */
auto SplitHostPort(const std::string &host) -> std::pair<std::string, std::string> {
  if (!host.empty() && host.front() == '[') {
    return {host, {}};
  }
  const auto colon = host.rfind(':');
  if (colon == std::string::npos) {
    return {host, {}};
  }
  return {host.substr(0, colon), host.substr(colon)};
}

auto BuildTarget(const S3Config &config, bool bucket_level, const std::string &full_key) -> RequestTarget {
  RequestTarget target;
  std::string path = config.endpoint_path_prefix;
  const std::string aws_service_host = "s3." + config.region + ".amazonaws.com";
  if (config.path_style) {
    target.host = config.custom_endpoint ? config.endpoint_host : aws_service_host;
    path += "/" + config.bucket;
    if (!bucket_level) {
      path += "/" + UrlEncode(full_key, true);
    }
  } else {
    const auto base = config.custom_endpoint ? config.endpoint_host : aws_service_host;
    const auto [host_without_port, port_suffix] = SplitHostPort(base);
    target.host = config.bucket + "." + host_without_port + port_suffix;
    if (bucket_level) {
      path += "/";
    } else {
      path += "/" + UrlEncode(full_key, true);
    }
  }
  if (path.empty() || path.front() != '/') {
    path = "/" + path;
  }
  target.canonical_uri = path;
  target.url = (config.endpoint_tls ? "https://" : "http://") + target.host + target.canonical_uri;
  return target;
}

struct UploadMemoryState {
  const char *data{nullptr};
  std::size_t size{0};
  std::size_t offset{0};
};

struct ResponseState {
  std::string *body{nullptr};
  std::FILE *file{nullptr};
  Crc32Accumulator *crc{nullptr};
  std::uint64_t max_bytes{0};
  std::uint64_t written{0};
  bool too_large{false};
  bool write_failed{false};
};

auto ReadMemoryCallback(char *buffer, std::size_t size, std::size_t count, void *userdata) -> std::size_t {
  auto *state = static_cast<UploadMemoryState *>(userdata);
  const auto capacity = size * count;
  if (state->offset >= state->size) {
    return 0;
  }
  const auto remaining = state->size - state->offset;
  const auto take = std::min(capacity, remaining);
  if (take > 0) {
    std::memcpy(buffer, state->data + state->offset, take);
    state->offset += take;
  }
  return take;
}

auto WriteResponseCallback(char *data, std::size_t size, std::size_t count, void *userdata) -> std::size_t {
  auto *state = static_cast<ResponseState *>(userdata);
  const auto total = size * count;
  if (state->max_bytes > 0 && state->written + total > state->max_bytes) {
    state->too_large = true;
    return 0;  // 中止传输（CURLE_WRITE_ERROR）
  }
  if (state->body != nullptr) {
    state->body->append(data, total);
  }
  if (state->file != nullptr && std::fwrite(data, 1, total, state->file) != total) {
    state->write_failed = true;
    return 0;
  }
  if (state->crc != nullptr) {
    state->crc->Update(data, total);
  }
  state->written += total;
  return total;
}

struct HttpAttemptResult {
  bool ok{false};  ///< curl 层是否完成（false = transport error）
  CURLcode curl_code{CURLE_OK};
  long status{0};
  std::string transport_detail;
  bool too_large{false};
  bool write_failed{false};
};

/** 一次签名 + 发送（不重试；重试在 Execute 里）。 */
auto PerformAttempt(const S3Config &config, const std::string &method, const RequestTarget &target,
                    const std::string &canonical_query, const std::string &payload_hash,
                    const AwsCredentials &credentials, const void *body, std::size_t body_size,
                    const std::string *upload_file_path, std::uint64_t upload_file_size, std::string *out_body,
                    std::FILE *out_file, Crc32Accumulator *out_crc, std::uint64_t max_response_bytes,
                    std::uint64_t *out_bytes, HttpAttemptResult *result) -> bool {
  EnsureCurlInitialized();
  CURL *handle = curl_easy_init();
  if (handle == nullptr) {
    return false;
  }

  std::FILE *upload_file = nullptr;
  if (upload_file_path != nullptr) {
    upload_file = std::fopen(upload_file_path->c_str(), "rb");
    if (upload_file == nullptr) {
      curl_easy_cleanup(handle);
      return false;
    }
  }

  const auto amz_date = AwsTimestampNowUtc();
  const auto signed_request =
      SignS3Request(method, target.host, target.canonical_uri, canonical_query, payload_hash, credentials,
                    config.region, amz_date);

  std::string url = target.url;
  if (!canonical_query.empty()) {
    url += "?";
    url += canonical_query;
  }
  const auto headers_text = [&] {
    std::string headers;
    headers += "Host: " + signed_request.host + "\r\n";
    headers += "x-amz-content-sha256: " + signed_request.payload_hash + "\r\n";
    headers += "x-amz-date: " + signed_request.amz_date + "\r\n";
    if (!signed_request.session_token.empty()) {
      headers += "x-amz-security-token: " + signed_request.session_token + "\r\n";
    }
    headers += "Authorization: " + signed_request.authorization + "\r\n";
    return headers;
  }();

  struct curl_slist *slist = nullptr;
  {
    std::size_t position = 0;
    while (position < headers_text.size()) {
      const auto end = headers_text.find("\r\n", position);
      if (end == std::string::npos) {
        break;
      }
      slist = curl_slist_append(slist, headers_text.substr(position, end - position).c_str());
      position = end + 2U;
    }
  }

  UploadMemoryState upload_memory;
  ResponseState response;
  response.body = out_body;
  response.file = out_file;
  response.crc = out_crc;
  response.max_bytes = max_response_bytes;

  curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
  curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(config.connect_timeout_ms));
  curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, static_cast<long>(config.request_timeout_ms));
  curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(handle, CURLOPT_USERAGENT, "bustub-s3-adapter/1.0");
  curl_easy_setopt(handle, CURLOPT_HTTPHEADER, slist);
  curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, WriteResponseCallback);
  curl_easy_setopt(handle, CURLOPT_WRITEDATA, &response);

  if (method == "HEAD") {
    curl_easy_setopt(handle, CURLOPT_NOBODY, 1L);
  } else if (method == "PUT") {
    curl_easy_setopt(handle, CURLOPT_UPLOAD, 1L);
    if (upload_file != nullptr) {
      curl_easy_setopt(handle, CURLOPT_READDATA, upload_file);
      curl_easy_setopt(handle, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(upload_file_size));
    } else {
      upload_memory.data = static_cast<const char *>(body);
      upload_memory.size = body_size;
      curl_easy_setopt(handle, CURLOPT_READFUNCTION, ReadMemoryCallback);
      curl_easy_setopt(handle, CURLOPT_READDATA, &upload_memory);
      curl_easy_setopt(handle, CURLOPT_INFILESIZE_LARGE, static_cast<curl_off_t>(body_size));
    }
  } else if (method == "DELETE") {
    curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, "DELETE");
  }

  const auto code = curl_easy_perform(handle);
  if (code == CURLE_OK) {
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &result->status);
  } else {
    result->transport_detail = DescribeCurlCode(code);
  }
  result->curl_code = code;
  result->ok = (code == CURLE_OK);
  result->too_large = response.too_large;
  result->write_failed = response.write_failed;
  if (out_bytes != nullptr) {
    *out_bytes = response.written;
  }

  curl_slist_free_all(slist);
  if (upload_file != nullptr) {
    std::fclose(upload_file);
  }
  curl_easy_cleanup(handle);
  return true;
}

// ───────────────────────────── S3 XML 解析 ─────────────────────────────

auto UnescapeXml(std::string text) -> std::string {
  static const std::pair<const char *, const char *> kEntities[] = {
      {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
  for (const auto &[entity, replacement] : kEntities) {
    std::size_t position = 0;
    while ((position = text.find(entity, position)) != std::string::npos) {
      text.replace(position, std::strlen(entity), replacement);
      position += std::strlen(replacement);
    }
  }
  return text;
}

auto ExtractXmlTag(const std::string &xml, const char *tag) -> std::string {
  const auto open = std::string("<") + tag + ">";
  const auto close = std::string("</") + tag + ">";
  const auto begin = xml.find(open);
  if (begin == std::string::npos) {
    return {};
  }
  const auto value_begin = begin + open.size();
  const auto end = xml.find(close, value_begin);
  if (end == std::string::npos) {
    return {};
  }
  return UnescapeXml(xml.substr(value_begin, end - value_begin));
}

auto ExtractXmlBlocks(const std::string &xml, const char *tag) -> std::vector<std::string> {
  std::vector<std::string> blocks;
  const auto open = std::string("<") + tag + ">";
  const auto close = std::string("</") + tag + ">";
  std::size_t position = 0;
  while (true) {
    const auto begin = xml.find(open, position);
    if (begin == std::string::npos) {
      break;
    }
    const auto value_begin = begin + open.size();
    const auto end = xml.find(close, value_begin);
    if (end == std::string::npos) {
      break;
    }
    blocks.push_back(xml.substr(value_begin, end - value_begin));
    position = end + close.size();
  }
  return blocks;
}

auto DescribeHttpFailure(long status, const std::string &body_excerpt) -> std::string {
  auto detail = "HTTP " + std::to_string(status);
  const auto code = ExtractXmlTag(body_excerpt, "Code");
  const auto message = ExtractXmlTag(body_excerpt, "Message");
  if (!code.empty()) {
    detail += " " + code;
  }
  if (!message.empty()) {
    detail += ": " + message;
  }
  return TruncateDetail(detail, 240);
}

// ───────────────────────────── 请求执行器 ─────────────────────────────

enum class RunStatus : std::uint8_t { kSuccess, kNotFound, kError };

struct RunRequest {
  const char *operation{nullptr};
  std::string relative_key;
  std::string full_key;  ///< bucket 内完整 key（bucket_level=true 时忽略）
  bool bucket_level{false};
  std::string method;  ///< GET / PUT / HEAD / DELETE
  std::vector<std::pair<std::string, std::string>> query;
  const void *body{nullptr};
  std::size_t body_size{0};
  std::string payload_hash;
  const std::string *upload_file_path{nullptr};
  std::uint64_t upload_file_size{0};
  std::string *out_body{nullptr};
  std::FILE *out_file{nullptr};
  Crc32Accumulator *out_crc{nullptr};
  std::uint64_t *out_bytes{nullptr};
  std::uint64_t max_response_bytes{0};
};

class RequestRunner {
 public:
  RequestRunner(const S3Config &config, CredentialsProvider &credentials)
      : config_(config), credentials_(credentials) {}

  auto Execute(const RunRequest &request, std::string *error) -> RunStatus {
    AwsCredentials credentials;
    std::string credentials_error;
    if (!credentials_.Get(&credentials, &credentials_error)) {
      SetError(error, IoError(request.operation, request.relative_key, credentials_error));
      return RunStatus::kError;
    }

    const auto canonical_query = BuildCanonicalQuery(request.query);
    const std::string empty_key;
    const std::string &key = request.bucket_level ? empty_key : request.full_key;
    const auto target = BuildTarget(config_, request.bucket_level, key);

    std::string last_detail;
    for (int attempt_index = 0; attempt_index < config_.max_attempts; ++attempt_index) {
      if (attempt_index > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(
            RetryDelayMs(config_.initial_retry_delay_ms, config_.max_retry_delay_ms, attempt_index - 1)));
      }
      ResetOutputs(request);
      HttpAttemptResult result;
      std::uint64_t written = 0;
      const bool attempt_started = PerformAttempt(
          config_, request.method, target, canonical_query, request.payload_hash, credentials, request.body,
          request.body_size, request.upload_file_path, request.upload_file_size, request.out_body, request.out_file,
          request.out_crc, request.max_response_bytes, &written, &result);
      if (!attempt_started) {
        SetError(error, IoError(request.operation, request.relative_key,
                                "cannot start HTTP request (curl handle/file open failed)"));
        return RunStatus::kError;
      }
      if (request.out_bytes != nullptr) {
        *request.out_bytes = written;
      }
      if (result.too_large) {
        SetError(error, IoError(request.operation, request.relative_key,
                                "response body exceeds the configured limit (" +
                                    std::to_string(request.max_response_bytes) + " bytes)"));
        return RunStatus::kError;
      }
      if (result.write_failed) {
        SetError(error, IoError(request.operation, request.relative_key, "writing response failed"));
        return RunStatus::kError;
      }
      if (!result.ok) {
        last_detail = "transport error: " + result.transport_detail;
        if (IsRetryableCurlCode(result.curl_code) && attempt_index + 1 < config_.max_attempts) {
          continue;
        }
        SetError(error, IoError(request.operation, request.relative_key, last_detail));
        return RunStatus::kError;
      }
      if (false) {
        SetError(error, IoError(request.operation, request.relative_key,
                                "response body exceeds the configured limit (" +
                                    std::to_string(request.max_response_bytes) + " bytes)"));
        return RunStatus::kError;
      }
      if (result.write_failed) {
        SetError(error, IoError(request.operation, request.relative_key, "writing response failed"));
        return RunStatus::kError;
      }
      if (result.status >= 200 && result.status < 300) {
        return RunStatus::kSuccess;
      }
      if (result.status == 404) {
        return RunStatus::kNotFound;
      }
      // 错误正文只保留前面的 XML 摘要（不含 header/凭据）。
      std::string body_excerpt;
      if (request.out_body != nullptr) {
        body_excerpt = request.out_body->substr(0, kMaxErrorBodyBytes);
      }
      last_detail = DescribeHttpFailure(result.status, body_excerpt);
      if (IsRetryableHttpStatus(result.status) && attempt_index + 1 < config_.max_attempts) {
        continue;
      }
      if (IsRetryableHttpStatus(result.status)) {
        last_detail += " (retried " + std::to_string(attempt_index) + " time(s))";
      }
      SetError(error, IoError(request.operation, request.relative_key, last_detail));
      return RunStatus::kError;
    }
    SetError(error, IoError(request.operation, request.relative_key,
                            last_detail.empty() ? "retry budget exhausted" : last_detail));
    return RunStatus::kError;
  }

 private:
  static void ResetOutputs(const RunRequest &request) {
    if (request.out_body != nullptr) {
      request.out_body->clear();
    }
    if (request.out_crc != nullptr) {
      *request.out_crc = Crc32Accumulator{};
    }
    if (request.out_bytes != nullptr) {
      *request.out_bytes = 0;
    }
    if (request.out_file != nullptr) {
      // 上一次尝试可能写了半截：清空后从头写（fseek + truncate）。
      std::fflush(request.out_file);
      std::fseek(request.out_file, 0, SEEK_SET);
#if defined(_WIN32)
      ::_chsize_s(::_fileno(request.out_file), 0);
#else
      if (::ftruncate(::fileno(request.out_file), 0) != 0) {
        // 清空失败时由后续写入/校验暴露；不在此处静默截断。
      }
#endif
    }
  }

  const S3Config &config_;
  CredentialsProvider &credentials_;
};

/** 上传文件预扫描：大小 + CRC32 + payload SHA-256（SigV4 需要先知道整份内容的 hash）。 */
auto ScanFileForUpload(const std::string &path, std::uint64_t max_bytes, std::uint64_t *size, std::uint32_t *crc32,
                       std::string *sha256_hex, std::string *detail) -> bool {
  std::FILE *file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    *detail = "cannot open source file '" + path + "'";
    return false;
  }
  std::vector<char> buffer(kStreamChunkBytes);
  Crc32Accumulator crc;
  Sha256Hasher sha;
  std::uint64_t total = 0;
  bool ok = true;
  while (true) {
    const auto read = std::fread(buffer.data(), 1, buffer.size(), file);
    if (read > 0) {
      total += read;
      if (total > max_bytes) {
        *detail = "source file is larger than " + std::to_string(max_bytes) + " bytes (single PUT limit)";
        ok = false;
        break;
      }
      crc.Update(buffer.data(), read);
      sha.Update(buffer.data(), read);
    }
    if (read < buffer.size()) {
      if (std::ferror(file) != 0) {
        *detail = "reading source file failed";
        ok = false;
      }
      break;
    }
  }
  std::fclose(file);
  if (!ok) {
    return false;
  }
  if (size != nullptr) {
    *size = total;
  }
  if (crc32 != nullptr) {
    *crc32 = crc.Value();
  }
  if (sha256_hex != nullptr) {
    *sha256_hex = sha.HexDigest();
  }
  return true;
}

// ───────────────────────────── ObjectStore 实现 ─────────────────────────────

class CurlS3ObjectStore final : public ObjectStore {
 public:
  explicit CurlS3ObjectStore(S3Config config)
      : config_(std::move(config)), credentials_(), runner_(config_, credentials_) {}

  auto Kind() const -> const char * override { return "s3"; }
  auto Uri() const -> const std::string & override { return config_.normalized_uri; }

  auto Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    if (data == nullptr && size != 0) {
      SetError(error, IoError("put", key, "data pointer is null while size != 0"));
      return false;
    }
    try {
      RunRequest request;
      request.operation = "put";
      request.relative_key = key;
      request.full_key = FullObjectKey(config_, normalized_key);
      request.method = "PUT";
      request.body = data;
      request.body_size = size;
      request.payload_hash = Sha256HexOfBuffer(data, size);
      return runner_.Execute(request, error) == RunStatus::kSuccess;
    } catch (const std::exception &exception) {
      SetError(error, IoError("put", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("put", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto PutFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info, std::string *error)
      -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    if (local_path.empty()) {
      SetError(error, IoError("putfile", key, "source path is empty"));
      return false;
    }
    try {
      std::uint64_t file_size = 0;
      std::uint32_t file_crc = 0;
      std::string payload_hash;
      std::string detail;
      if (!ScanFileForUpload(local_path, config_.max_put_file_bytes, &file_size, &file_crc, &payload_hash, &detail)) {
        SetError(error, IoError("putfile", key, detail));
        return false;
      }
      RunRequest request;
      request.operation = "putfile";
      request.relative_key = key;
      request.full_key = FullObjectKey(config_, normalized_key);
      request.method = "PUT";
      request.payload_hash = payload_hash;
      request.upload_file_path = &local_path;
      request.upload_file_size = file_size;
      const bool ok = runner_.Execute(request, error) == RunStatus::kSuccess;
      if (ok && info != nullptr) {
        info->bytes = file_size;
        info->crc32 = file_crc;
      }
      return ok;
    } catch (const std::exception &exception) {
      SetError(error, IoError("putfile", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("putfile", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto Get(const std::string &key, std::string *data, std::string *error) const -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    if (data == nullptr) {
      SetError(error, IoError("get", key, "data output must not be null"));
      return false;
    }
    data->clear();
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    try {
      RunRequest request;
      request.operation = "get";
      request.relative_key = key;
      request.full_key = FullObjectKey(config_, normalized_key);
      request.method = "GET";
      request.payload_hash = Sha256Hex("");
      request.out_body = data;
      request.max_response_bytes = config_.max_get_bytes;
      const auto status = runner_.Execute(request, error);
      if (status == RunStatus::kNotFound) {
        data->clear();
        SetError(error, NotFoundError(key));
        return false;
      }
      if (status != RunStatus::kSuccess) {
        data->clear();
        return false;
      }
      return true;
    } catch (const std::exception &exception) {
      data->clear();
      SetError(error, IoError("get", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      data->clear();
      SetError(error, IoError("get", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto GetFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info, std::string *error) const
      -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    if (local_path.empty()) {
      SetError(error, IoError("getfile", key, "destination path is empty"));
      return false;
    }
    const std::string staging_path = local_path + ".part";
    std::FILE *destination = std::fopen(staging_path.c_str(), "wb");
    if (destination == nullptr) {
      SetError(error, IoError("getfile", key, "cannot create destination part file"));
      return false;
    }
    Crc32Accumulator download_crc;
    std::uint64_t downloaded_bytes = 0;
    try {
      RunRequest request;
      request.operation = "getfile";
      request.relative_key = key;
      request.full_key = FullObjectKey(config_, normalized_key);
      request.method = "GET";
      request.payload_hash = Sha256Hex("");
      request.out_file = destination;
      request.out_crc = &download_crc;
      request.out_bytes = &downloaded_bytes;
      const auto status = runner_.Execute(request, error);
      const bool flushed = std::fflush(destination) == 0 && file::SyncFile(destination);
      const bool closed = std::fclose(destination) == 0;
      destination = nullptr;
      if (status == RunStatus::kNotFound) {
        RemoveQuietly(staging_path);
        SetError(error, NotFoundError(key));
        return false;
      }
      if (status != RunStatus::kSuccess || !flushed || !closed) {
        RemoveQuietly(staging_path);
        if (status == RunStatus::kSuccess) {
          SetError(error, IoError("getfile", key, "syncing/closing destination part file failed"));
        }
        return false;
      }
      std::string publish_detail;
      if (!PublishDownloadedFile(staging_path, local_path, &publish_detail)) {
        RemoveQuietly(staging_path);
        SetError(error, IoError("getfile", key, publish_detail));
        return false;
      }
      if (info != nullptr) {
        info->bytes = downloaded_bytes;
        info->crc32 = download_crc.Value();
      }
      return true;
    } catch (const std::exception &exception) {
      if (destination != nullptr) {
        std::fclose(destination);
      }
      RemoveQuietly(staging_path);
      SetError(error, IoError("getfile", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      if (destination != nullptr) {
        std::fclose(destination);
      }
      RemoveQuietly(staging_path);
      SetError(error, IoError("getfile", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    if (exists == nullptr) {
      SetError(error, IoError("exists", key, "exists output must not be null"));
      return false;
    }
    *exists = false;
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    try {
      RunRequest request;
      request.operation = "exists";
      request.relative_key = key;
      request.full_key = FullObjectKey(config_, normalized_key);
      request.method = "HEAD";
      request.payload_hash = Sha256Hex("");
      const auto status = runner_.Execute(request, error);
      if (status == RunStatus::kSuccess) {
        *exists = true;
        return true;
      }
      if (status == RunStatus::kNotFound) {
        *exists = false;
        return true;
      }
      return false;
    } catch (const std::exception &exception) {
      SetError(error, IoError("exists", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("exists", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto List(const std::string &prefix, std::vector<ObjectInfo> *objects, std::string *error) const -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    if (objects == nullptr) {
      SetError(error, IoError("list", prefix, "objects output must not be null"));
      return false;
    }
    objects->clear();
    std::string match_prefix;
    if (!NormalizeListPrefix(prefix, &match_prefix, error)) {
      return false;
    }
    try {
      const auto remote_prefix = RemoteListPrefix(config_, match_prefix);
      std::vector<ObjectInfo> found;
      std::string continuation;
      constexpr int kMaxPages = 1000000;
      for (int page = 0; page < kMaxPages; ++page) {
        std::vector<std::pair<std::string, std::string>> query;
        query.emplace_back("list-type", "2");
        query.emplace_back("max-keys", std::to_string(config_.list_page_size));
        if (!remote_prefix.empty()) {
          query.emplace_back("prefix", remote_prefix);
        }
        if (!continuation.empty()) {
          query.emplace_back("continuation-token", continuation);
        }
        std::string page_body;
        RunRequest request;
        request.operation = "list";
        request.relative_key = prefix;
        request.bucket_level = true;
        request.method = "GET";
        request.query = std::move(query);
        request.payload_hash = Sha256Hex("");
        request.out_body = &page_body;
        request.max_response_bytes = kMaxListResponseBytes;
        const auto status = runner_.Execute(request, error);
        if (status == RunStatus::kNotFound) {
          SetError(error, IoError("list", prefix, "bucket '" + config_.bucket + "' was not found"));
          return false;
        }
        if (status != RunStatus::kSuccess) {
          return false;
        }
        for (const auto &block : ExtractXmlBlocks(page_body, "Contents")) {
          const auto full_key = ExtractXmlTag(block, "Key");
          if (full_key.empty()) {
            continue;
          }
          const auto relative_key = RelativeObjectKey(config_, full_key);
          if (relative_key.empty()) {
            continue;
          }
          if (!match_prefix.empty() && relative_key.compare(0, match_prefix.size(), match_prefix) != 0) {
            continue;
          }
          std::string normalized_key;
          if (!ValidateObjectKey(relative_key, &normalized_key, nullptr)) {
            continue;
          }
          ObjectInfo object_info;
          object_info.key = normalized_key;
          const auto size_text = ExtractXmlTag(block, "Size");
          if (!size_text.empty()) {
            try {
              object_info.size = static_cast<std::uint64_t>(std::stoull(size_text));
            } catch (...) {
              object_info.size = 0;
            }
          }
          object_info.mtime_ms = ParseIso8601UtcToEpochMs(ExtractXmlTag(block, "LastModified"));
          found.push_back(std::move(object_info));
        }
        const bool truncated = ExtractXmlTag(page_body, "IsTruncated") == "true";
        if (!truncated) {
          break;
        }
        continuation = ExtractXmlTag(page_body, "NextContinuationToken");
        if (continuation.empty()) {
          SetError(error, IoError("list", prefix,
                                  "server reported truncated listing without a continuation token"));
          return false;
        }
      }
      std::sort(found.begin(), found.end(),
                [](const ObjectInfo &left, const ObjectInfo &right) { return left.key < right.key; });
      *objects = std::move(found);
      return true;
    } catch (const std::exception &exception) {
      objects->clear();
      SetError(error, IoError("list", prefix, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      objects->clear();
      SetError(error, IoError("list", prefix, "unexpected non-standard exception"));
      return false;
    }
  }

  auto Delete(const std::string &key, std::string *error) -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    try {
      RunRequest request;
      request.operation = "delete";
      request.relative_key = key;
      request.full_key = FullObjectKey(config_, normalized_key);
      request.method = "DELETE";
      request.payload_hash = Sha256Hex("");
      const auto status = runner_.Execute(request, error);
      // S3 DeleteObject 对不存在的 key 返回 204；404 也按幂等成功处理。
      return status == RunStatus::kSuccess || status == RunStatus::kNotFound;
    } catch (const std::exception &exception) {
      SetError(error, IoError("delete", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("delete", key, "unexpected non-standard exception"));
      return false;
    }
  }

 private:
  static void RemoveQuietly(const std::string &path) {
    std::error_code ignored;
    fs::remove(fs::path(path), ignored);
  }

  S3Config config_;
  CredentialsProvider credentials_;
  mutable RequestRunner runner_;
};

}  // namespace

auto MakeCurlObjectStore(const S3Config &config) -> std::unique_ptr<ObjectStore> {
  return std::make_unique<CurlS3ObjectStore>(config);
}

}  // namespace bustub::replication::s3_internal
