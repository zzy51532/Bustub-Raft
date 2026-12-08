//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_object_store_common.cpp
//
// Identification: src/replication/s3_object_store_common.cpp
//
// P3：S3 Adapter 的共享层实现（配置解析 / 错误串 / key 映射 / 编码 / 重试 /
// CRC / 原子落盘 / 时间 / 共享凭据文件解析）。
//
// 只依赖标准库与仓库内 `file_util`，默认 OFF 构建也编译（因此可被单测覆盖）；
// 不引入 AWS SDK / libcurl 头文件，不读取凭据内容到日志。
//
//===----------------------------------------------------------------------===//

#include "s3_object_store_internal.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>  // NOLINT
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <random>
#include <string>
#include <system_error>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "replication/file_util.h"

namespace bustub::replication::s3_internal {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxErrorDetailBytes = 320;

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

auto StartsWith(const std::string &text, const std::string &prefix) -> bool {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

auto Trim(std::string text) -> std::string {
  const auto is_space = [](char value) { return std::isspace(static_cast<unsigned char>(value)) != 0; };
  while (!text.empty() && is_space(text.front())) {
    text.erase(text.begin());
  }
  while (!text.empty() && is_space(text.back())) {
    text.pop_back();
  }
  return text;
}

auto LowerAscii(std::string text) -> std::string {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](char value) { return static_cast<char>(std::tolower(static_cast<unsigned char>(value))); });
  return text;
}

auto HomeDirectory() -> std::string {
  auto home = EnvValue("HOME");
  if (home.empty()) {
    home = EnvValue("USERPROFILE");
  }
  return home;
}

auto ValidRegion(const std::string &region) -> bool {
  if (region.empty() || region.size() > 64U) {
    return false;
  }
  return std::all_of(region.begin(), region.end(), [](char value) {
    return std::isalnum(static_cast<unsigned char>(value)) != 0 || value == '-';
  });
}

struct ParsedEndpoint {
  bool tls{true};
  std::string host;  ///< host[:port]（IPv6 保留方括号）
  std::string path;  ///< 无尾 '/'（可空）
};

/** 解析 `http(s)://host[:port][/path]`；返回 false + detail。 */
auto ParseEndpoint(const std::string &raw, ParsedEndpoint *parsed, std::string *detail) -> bool {
  std::string text = Trim(raw);
  while (!text.empty() && text.back() == '/') {
    text.pop_back();
  }
  if (text.empty()) {
    *detail = "endpoint is empty after trimming";
    return false;
  }
  const auto lower = LowerAscii(text);
  if (StartsWith(lower, "https://")) {
    parsed->tls = true;
    text = text.substr(8);
  } else if (StartsWith(lower, "http://")) {
    parsed->tls = false;
    text = text.substr(7);
  } else {
    *detail = "endpoint must start with http:// or https://";
    return false;
  }
  if (text.empty()) {
    *detail = "endpoint has an empty authority";
    return false;
  }
  const auto path_position = text.find('/');
  auto authority = path_position == std::string::npos ? text : text.substr(0, path_position);
  parsed->path = path_position == std::string::npos ? std::string() : text.substr(path_position);
  if (authority.find('@') != std::string::npos) {
    *detail = "endpoint must not embed credentials/userinfo";
    return false;
  }
  for (char value : text) {
    const auto code = static_cast<unsigned char>(value);
    if (code < 0x20U || code == 0x7FU || value == '?' || value == '#' || value == ' ') {
      *detail = "endpoint contains an invalid character";
      return false;
    }
  }

  // host / IPv6 / port
  std::string host;
  std::string port_text;
  if (!authority.empty() && authority.front() == '[') {
    const auto closing = authority.find(']');
    if (closing == std::string::npos) {
      *detail = "endpoint has an unterminated IPv6 address";
      return false;
    }
    host = authority.substr(0, closing + 1U);
    if (closing + 1U < authority.size()) {
      if (authority[closing + 1U] != ':') {
        *detail = "endpoint has an invalid IPv6 authority";
        return false;
      }
      port_text = authority.substr(closing + 2U);
    }
  } else {
    const auto colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(':') == colon) {
      host = authority.substr(0, colon);
      port_text = authority.substr(colon + 1U);
    } else {
      host = authority;
    }
  }
  if (host.empty() || host == "[]") {
    *detail = "endpoint host is empty";
    return false;
  }
  if (!port_text.empty()) {
    if (!std::all_of(port_text.begin(), port_text.end(),
                     [](char value) { return std::isdigit(static_cast<unsigned char>(value)) != 0; })) {
      *detail = "endpoint port is not numeric";
      return false;
    }
    const auto port = std::stol(port_text);
    if (port < 1 || port > 65535) {
      *detail = "endpoint port is out of range";
      return false;
    }
    parsed->host = host + ":" + port_text;
  } else {
    parsed->host = host;
  }
  return true;
}

auto ValidProfileName(const std::string &profile) -> bool {
  if (profile.empty() || profile.size() > 128U) {
    return false;
  }
  return std::all_of(profile.begin(), profile.end(), [](char value) {
    const auto code = static_cast<unsigned char>(value);
    return code >= 0x21U && code <= 0x7EU && value != '[' && value != ']' && value != '=';
  });
}

}  // namespace

// ───────────────────────────── 环境变量 ─────────────────────────────

auto EnvValue(const char *name) -> std::string {
  if (name == nullptr) {
    return {};
  }
  const char *value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe): 只读快照，构造期调用
  return value == nullptr ? std::string() : std::string(value);
}

auto EnvFirstOf(std::initializer_list<const char *> names) -> std::string {
  for (const char *name : names) {
    auto value = EnvValue(name);
    if (!value.empty()) {
      return value;
    }
  }
  return {};
}

auto ParseEnvBool(const std::string &text, bool *valid) -> bool {
  const auto lower = LowerAscii(Trim(text));
  *valid = true;
  if (lower == "1" || lower == "true" || lower == "yes" || lower == "on") {
    return true;
  }
  if (lower == "0" || lower == "false" || lower == "no" || lower == "off") {
    return false;
  }
  *valid = false;
  return false;
}

auto ParseEnvInt(const std::string &text, int minimum, int maximum, bool *valid) -> int {
  const auto trimmed = Trim(text);
  *valid = false;
  if (trimmed.empty()) {
    return 0;
  }
  std::size_t consumed = 0;
  long long value = 0;
  try {
    value = std::stoll(trimmed, &consumed, 10);
  } catch (...) {
    return 0;
  }
  if (consumed != trimmed.size() || value < minimum || value > maximum) {
    return 0;
  }
  *valid = true;
  return static_cast<int>(value);
}

auto ParseEnvUint64(const std::string &text, std::uint64_t minimum, std::uint64_t maximum, bool *valid)
    -> std::uint64_t {
  const auto trimmed = Trim(text);
  *valid = false;
  if (trimmed.empty() || trimmed.front() == '-') {
    return 0;
  }
  std::size_t consumed = 0;
  unsigned long long value = 0;
  try {
    value = std::stoull(trimmed, &consumed, 10);
  } catch (...) {
    return 0;
  }
  if (consumed != trimmed.size() || value < minimum || value > maximum) {
    return 0;
  }
  *valid = true;
  return static_cast<std::uint64_t>(value);
}

// ───────────────────────────── 错误串 ─────────────────────────────

auto TruncateDetail(std::string text, std::size_t max_bytes) -> std::string {
  if (text.size() <= max_bytes) {
    return text;
  }
  text.resize(max_bytes);
  text += "...";
  return text;
}

auto IoError(const char *operation, const std::string &key, const std::string &detail) -> std::string {
  std::string message = std::string(kObjectIoPrefix) + "object store s3 " + (operation == nullptr ? "?" : operation);
  if (!key.empty()) {
    message += " " + key;
  }
  message += ": ";
  message += TruncateDetail(detail, kMaxErrorDetailBytes);
  return message;
}

auto NotFoundError(const std::string &key) -> std::string {
  return std::string(kObjectNotFoundPrefix) + key;
}

auto ConfigError(const std::string &detail) -> std::string {
  return std::string(kObjectIoPrefix) + "object store s3 config: " + TruncateDetail(detail, kMaxErrorDetailBytes);
}

// ───────────────────────────── 配置装载 ─────────────────────────────

auto LoadConfig(const ObjectStoreUri &parsed, S3Config *config, std::string *error) -> bool {
  if (config == nullptr) {
    SetError(error, ConfigError("internal: null config output"));
    return false;
  }
  *config = S3Config{};
  config->bucket = parsed.bucket;
  config->root_prefix = parsed.prefix;
  config->normalized_uri = parsed.normalized;

  // region：BUSTUB_S3_REGION 优先，其次标准 AWS_REGION / AWS_DEFAULT_REGION。
  const auto region = EnvFirstOf({"BUSTUB_S3_REGION", "AWS_REGION", "AWS_DEFAULT_REGION"});
  if (!region.empty()) {
    if (!ValidRegion(region)) {
      SetError(error, ConfigError("invalid region '" + TruncateDetail(region, 64) +
                                  "' (expected e.g. us-east-1; from BUSTUB_S3_REGION/AWS_REGION)"));
      return false;
    }
    config->region = region;
  }

  // endpoint：BUSTUB_S3_ENDPOINT 优先，其次标准 AWS_ENDPOINT_URL。
  const auto endpoint = EnvFirstOf({"BUSTUB_S3_ENDPOINT", "AWS_ENDPOINT_URL"});
  if (!endpoint.empty()) {
    ParsedEndpoint parsed_endpoint;
    std::string detail;
    if (!ParseEndpoint(endpoint, &parsed_endpoint, &detail)) {
      SetError(error, ConfigError(detail + " (from BUSTUB_S3_ENDPOINT/AWS_ENDPOINT_URL)"));
      return false;
    }
    config->custom_endpoint = true;
    config->endpoint_tls = parsed_endpoint.tls;
    config->endpoint_host = parsed_endpoint.host;
    config->endpoint_path_prefix = parsed_endpoint.path;
  }

  // path style：显式开关优先；未配置时自定义 endpoint = path-style（MinIO 惯例）。
  const auto path_style_text = EnvValue("BUSTUB_S3_PATH_STYLE");
  if (!path_style_text.empty()) {
    bool valid = false;
    const bool path_style = ParseEnvBool(path_style_text, &valid);
    if (!valid) {
      SetError(error, ConfigError("invalid BUSTUB_S3_PATH_STYLE='" + TruncateDetail(path_style_text, 32) +
                                  "' (expected 0/1/true/false)"));
      return false;
    }
    config->path_style = path_style;
  } else {
    config->path_style = config->custom_endpoint;
  }

  const auto read_int = [&](const char *name, int fallback, int minimum, int maximum, int *out) -> bool {
    const auto text = EnvValue(name);
    if (text.empty()) {
      *out = fallback;
      return true;
    }
    bool valid = false;
    const auto value = ParseEnvInt(text, minimum, maximum, &valid);
    if (!valid) {
      SetError(error, ConfigError("invalid " + std::string(name) + "='" + TruncateDetail(text, 32) +
                                  "' (expected integer " + std::to_string(minimum) + ".." +
                                  std::to_string(maximum) + ")"));
      return false;
    }
    *out = value;
    return true;
  };
  const auto read_uint64 = [&](const char *name, std::uint64_t fallback, std::uint64_t minimum,
                               std::uint64_t maximum, std::uint64_t *out) -> bool {
    const auto text = EnvValue(name);
    if (text.empty()) {
      *out = fallback;
      return true;
    }
    bool valid = false;
    const auto value = ParseEnvUint64(text, minimum, maximum, &valid);
    if (!valid) {
      SetError(error, ConfigError("invalid " + std::string(name) + "='" + TruncateDetail(text, 32) +
                                  "' (expected integer " + std::to_string(minimum) + ".." +
                                  std::to_string(maximum) + ")"));
      return false;
    }
    *out = value;
    return true;
  };

  if (!read_int("BUSTUB_S3_CONNECT_TIMEOUT_MS", 3000, 100, 600000, &config->connect_timeout_ms) ||
      !read_int("BUSTUB_S3_REQUEST_TIMEOUT_MS", 30000, 100, 3600000, &config->request_timeout_ms) ||
      !read_int("BUSTUB_S3_MAX_ATTEMPTS", 4, 1, 10, &config->max_attempts) ||
      !read_int("BUSTUB_S3_INITIAL_RETRY_DELAY_MS", 100, 1, 60000, &config->initial_retry_delay_ms) ||
      !read_int("BUSTUB_S3_MAX_RETRY_DELAY_MS", 5000, 1, 300000, &config->max_retry_delay_ms) ||
      !read_int("BUSTUB_S3_LIST_PAGE_SIZE", 1000, 1, 1000, &config->list_page_size)) {
    return false;
  }
  if (config->max_retry_delay_ms < config->initial_retry_delay_ms) {
    config->max_retry_delay_ms = config->initial_retry_delay_ms;
  }
  if (!read_uint64("BUSTUB_S3_MAX_GET_BYTES", config->max_get_bytes, 1024, 1ULL << 30U, &config->max_get_bytes) ||
      !read_uint64("BUSTUB_S3_MAX_PUT_FILE_BYTES", config->max_put_file_bytes, 1, kS3SinglePutLimitBytes,
                   &config->max_put_file_bytes)) {
    return false;
  }
  return true;
}

// ───────────────────────────── key / prefix ─────────────────────────────

auto FullObjectKey(const S3Config &config, const std::string &relative_key) -> std::string {
  if (config.root_prefix.empty()) {
    return relative_key;
  }
  return config.root_prefix + "/" + relative_key;
}

auto RelativeObjectKey(const S3Config &config, const std::string &full_key) -> std::string {
  if (config.root_prefix.empty()) {
    return full_key;
  }
  const auto prefix = config.root_prefix + "/";
  if (!StartsWith(full_key, prefix)) {
    return {};
  }
  return full_key.substr(prefix.size());
}

auto NormalizeListPrefix(const std::string &prefix, std::string *match_prefix, std::string *error) -> bool {
  match_prefix->clear();
  if (prefix.empty()) {
    return true;
  }
  std::string base = prefix;
  const bool directory_form = base.back() == '/';
  while (!base.empty() && base.back() == '/') {
    base.pop_back();
  }
  std::string normalized;
  if (!ValidateObjectKey(base, &normalized, error)) {
    return false;
  }
  *match_prefix = directory_form ? normalized + "/" : normalized;
  return true;
}

auto RemoteListPrefix(const S3Config &config, const std::string &match_prefix) -> std::string {
  if (config.root_prefix.empty()) {
    return match_prefix;
  }
  if (match_prefix.empty()) {
    return config.root_prefix + "/";
  }
  return config.root_prefix + "/" + match_prefix;
}

auto UrlEncode(const std::string &text, bool preserve_slash) -> std::string {
  static constexpr char kHexDigits[] = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(text.size() + text.size() / 4U);
  for (char raw_char : text) {
    const auto value = static_cast<unsigned char>(raw_char);
    const bool unreserved = std::isalnum(value) != 0 || raw_char == '-' || raw_char == '_' || raw_char == '.' ||
                            raw_char == '~' || (preserve_slash && raw_char == '/');
    if (unreserved) {
      encoded.push_back(raw_char);
    } else {
      encoded.push_back('%');
      encoded.push_back(kHexDigits[(value >> 4U) & 0x0FU]);
      encoded.push_back(kHexDigits[value & 0x0FU]);
    }
  }
  return encoded;
}

auto BuildCanonicalQuery(const std::vector<std::pair<std::string, std::string>> &pairs) -> std::string {
  if (pairs.empty()) {
    return {};
  }
  std::vector<std::pair<std::string, std::string>> encoded;
  encoded.reserve(pairs.size());
  for (const auto &pair : pairs) {
    encoded.emplace_back(UrlEncode(pair.first, false), UrlEncode(pair.second, false));
  }
  std::sort(encoded.begin(), encoded.end());
  std::string query;
  for (const auto &pair : encoded) {
    if (!query.empty()) {
      query.push_back('&');
    }
    query += pair.first;
    query.push_back('=');
    query += pair.second;
  }
  return query;
}

// ───────────────────────────── 重试 ─────────────────────────────

auto IsRetryableHttpStatus(long status) -> bool {
  switch (status) {
    case 408:
    case 425:
    case 429:
    case 500:
    case 502:
    case 503:
    case 504:
      return true;
    default:
      return false;
  }
}

auto RetryDelayMs(int initial_delay_ms, int max_delay_ms, int attempt_index) -> int {
  auto initial = std::max(1, initial_delay_ms);
  auto maximum = std::max(initial, max_delay_ms);
  std::int64_t delay = initial;
  for (int i = 0; i < attempt_index && delay < maximum; ++i) {
    delay *= 2;
  }
  delay = std::min<std::int64_t>(delay, maximum);
  // ±25% 抖动，避免多线程/多进程同时重试的惊群；仍夹在 [1, maximum]。
  const auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                    (static_cast<std::uint64_t>(attempt_index + 1) * 0x9E3779B97F4A7C15ULL);
  std::minstd_rand generator(static_cast<std::minstd_rand::result_type>(seed & 0x7FFFFFFFU));
  const auto lower = std::max<std::int64_t>(1, delay - delay / 4);
  const auto upper = std::min<std::int64_t>(maximum, delay + delay / 4);
  std::uniform_int_distribution<std::int64_t> distribution(lower, std::max(lower, upper));
  return static_cast<int>(distribution(generator));
}

// ───────────────────────────── CRC / 文件 ─────────────────────────────

void Crc32Accumulator::Update(const char *data, std::size_t length) {
  for (std::size_t i = 0; i < length; ++i) {
    state_ ^= static_cast<std::uint8_t>(data[i]);
    for (int bit = 0; bit < 8; ++bit) {
      const auto mask = static_cast<std::uint32_t>(-(static_cast<std::int32_t>(state_ & 1U)));
      state_ = (state_ >> 1U) ^ (0xEDB88320U & mask);
    }
  }
}

auto Crc32Accumulator::Value() const -> std::uint32_t { return ~state_; }

auto ScanLocalFile(const std::string &path, std::uint64_t max_bytes, std::uint64_t *size, std::uint32_t *crc32,
                   std::string *detail) -> bool {
  std::FILE *file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    *detail = "cannot open source file '" + path + "'";
    return false;
  }
  std::vector<char> buffer(1024U * 1024U);
  Crc32Accumulator crc;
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
  return true;
}

auto PublishDownloadedFile(const std::string &staging_path, const std::string &destination_path, std::string *detail)
    -> bool {
#if defined(_WIN32)
  // Windows 的 rename 不能覆盖已存在目标；MoveFileExW(REPLACE_EXISTING|WRITE_THROUGH)
  // 等价于 POSIX rename 的原子替换，失败重试 3×10ms（杀毒/索引可能短暂占用）。
  const std::wstring from = fs::path(staging_path).wstring();
  const std::wstring to = fs::path(destination_path).wstring();
  constexpr int kAttempts = 4;
  DWORD last_error = 0;
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      return true;
    }
    last_error = ::GetLastError();
    if (attempt + 1 < kAttempts) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  *detail = "publish failed: MoveFileExW error " +
            std::to_string(static_cast<unsigned long>(last_error));  // NOLINT(google-runtime-int)
  return false;
#else
  std::error_code rename_error;
  fs::rename(fs::path(staging_path), fs::path(destination_path), rename_error);
  if (rename_error) {
    *detail = "publish failed: " + rename_error.message();
    return false;
  }
  file::SyncParentDirectory(destination_path);
  return true;
#endif
}

// ───────────────────────────── 时间 ─────────────────────────────

auto FormatIso8601Utc(std::int64_t epoch_ms) -> std::string {
  if (epoch_ms < 0) {
    return {};
  }
  const std::time_t seconds = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm utc{};
#if defined(_WIN32)
  if (gmtime_s(&utc, &seconds) != 0) {
    return {};
  }
#else
  if (gmtime_r(&seconds, &utc) == nullptr) {
    return {};
  }
#endif
  const auto millis = static_cast<int>(epoch_ms % 1000);
  char buffer[64];
  const auto written = std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                                     utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min,
                                     utc.tm_sec, millis);
  if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(buffer)) {
    return {};
  }
  return buffer;
}

auto ParseIso8601UtcToEpochMs(const std::string &text) -> std::int64_t {
  if (text.size() < 19U) {
    return 0;
  }
  std::tm utc{};
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  if (std::sscanf(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &year, &month, &day, &hour, &minute, &second) != 6) {
    return 0;
  }
  if (month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
      second < 0 || second > 60) {
    return 0;
  }
  utc.tm_year = year - 1900;
  utc.tm_mon = month - 1;
  utc.tm_mday = day;
  utc.tm_hour = hour;
  utc.tm_min = minute;
  utc.tm_sec = second;
  std::time_t seconds = 0;
#if defined(_WIN32)
  seconds = _mkgmtime(&utc);
#else
  seconds = timegm(&utc);
#endif
  if (seconds <= 0) {
    return 0;
  }
  std::int64_t millis = 0;
  const auto dot = text.find('.', 19U);
  if (dot != std::string::npos) {
    int fraction = 0;
    int digits = 0;
    for (std::size_t i = dot + 1U; i < text.size() && digits < 3 && std::isdigit(static_cast<unsigned char>(text[i]));
         ++i, ++digits) {
      fraction = fraction * 10 + (text[i] - '0');
    }
    while (digits > 0 && digits < 3) {
      fraction *= 10;
      ++digits;
    }
    millis = fraction;
  }
  return static_cast<std::int64_t>(seconds) * 1000 + millis;
}

// ───────────────────────────── 共享凭据文件 ─────────────────────────────

auto DefaultSharedCredentialsPath() -> std::string {
  const auto configured = EnvValue("AWS_SHARED_CREDENTIALS_FILE");
  if (!configured.empty()) {
    return configured;
  }
  const auto home = HomeDirectory();
  return home.empty() ? ".aws/credentials" : home + "/.aws/credentials";
}

auto DefaultAwsConfigPath() -> std::string {
  const auto configured = EnvValue("AWS_CONFIG_FILE");
  if (!configured.empty()) {
    return configured;
  }
  const auto home = HomeDirectory();
  return home.empty() ? ".aws/config" : home + "/.aws/config";
}

auto ParseSharedCredentialsFile(const std::string &path, const std::string &profile,
                                SharedCredentialsProfile *out, std::string *detail) -> bool {
  if (out == nullptr) {
    *detail = "internal: null profile output";
    return false;
  }
  *out = SharedCredentialsProfile{};
  if (!ValidProfileName(profile)) {
    *detail = "invalid AWS profile name";
    return false;
  }
  std::ifstream stream(path);
  if (!stream.is_open()) {
    *detail = "cannot open shared credentials file '" + path + "'";
    return false;
  }

  std::string current_section;
  std::string line;
  while (std::getline(stream, line)) {
    if (line.size() > 4096U) {
      continue;  // 防超长行（只可能是异常文件）
    }
    const auto trimmed = Trim(line);
    if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';') {
      continue;
    }
    if (trimmed.front() == '[' && trimmed.back() == ']') {
      auto section = Trim(trimmed.substr(1, trimmed.size() - 2U));
      const auto lower = LowerAscii(section);
      if (StartsWith(lower, "profile ")) {
        section = Trim(section.substr(8));
      }
      current_section = section;
      continue;
    }
    if (current_section != profile) {
      continue;
    }
    const auto equals = trimmed.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    const auto key = LowerAscii(Trim(trimmed.substr(0, equals)));
    const auto value = Trim(trimmed.substr(equals + 1U));
    if (key == "aws_access_key_id") {
      out->access_key = value;
    } else if (key == "aws_secret_access_key") {
      out->secret_key = value;
    } else if (key == "aws_session_token") {
      out->session_token = value;
    }
  }
  if (out->Empty()) {
    *detail = "profile '" + profile + "' not found or missing keys in shared credentials file '" + path + "'";
    return false;
  }
  return true;
}

}  // namespace bustub::replication::s3_internal
