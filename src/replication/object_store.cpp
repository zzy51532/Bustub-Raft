//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// object_store.cpp
//
// Identification: src/replication/object_store.cpp
//
// Phase 6 S1：ObjectStore Port 的纯字符串部分——URI 解析、key 校验、
// 错误分类、完整性校验、工厂（local 落地 / s3 明确 unsupported）。
//
// 本文件不碰文件系统（LocalObjectStore 才做 IO），便于单测逐条覆盖解析/拒绝分支。
//
//===----------------------------------------------------------------------===//

#include "replication/object_store.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "replication/local_object_store.h"

namespace bustub::replication {
namespace {

constexpr std::size_t kMaxKeyBytes = 1024;
constexpr std::size_t kMaxKeySegmentBytes = 255;
// 与 LocalObjectStore::kInternalDirectoryName 保持一致：内部临时区不参与 key 命名空间。
constexpr const char *kInternalDirectoryName = ".bustub-object-store";

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

auto StartsWith(const std::string &text, const char *prefix) -> bool {
  return text.rfind(prefix, 0) == 0;
}

auto IsControlChar(char value) -> bool {
  const auto code = static_cast<unsigned char>(value);
  return code < 0x20U || code == 0x7FU;
}

auto IsPrintableAscii(char value) -> bool {
  const auto code = static_cast<unsigned char>(value);
  return code >= 0x20U && code <= 0x7EU;
}

auto IsAsciiAlpha(char value) -> bool {
  const auto code = static_cast<unsigned char>(value);
  return (code >= 'A' && code <= 'Z') || (code >= 'a' && code <= 'z');
}

auto IsAsciiDigit(char value) -> bool {
  const auto code = static_cast<unsigned char>(value);
  return code >= '0' && code <= '9';
}

auto LowerAscii(std::string text) -> std::string {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](char value) { return static_cast<char>(std::tolower(static_cast<unsigned char>(value))); });
  return text;
}

auto ValidScheme(const std::string &scheme) -> bool {
  if (scheme.empty() || !IsAsciiAlpha(scheme.front())) {
    return false;
  }
  return std::all_of(scheme.begin() + 1, scheme.end(), [](char value) {
    return IsAsciiAlpha(value) || IsAsciiDigit(value) || value == '+' || value == '-' || value == '.';
  });
}

auto IsWindowsReservedChar(char value) -> bool {
  switch (value) {
    case '<':
    case '>':
    case ':':
    case '"':
    case '|':
    case '?':
    case '*':
      return true;
    default:
      return false;
  }
}

auto IsWindowsDeviceName(const std::string &segment) -> bool {
  const auto dot = segment.find('.');
  const auto stem = LowerAscii(dot == std::string::npos ? segment : segment.substr(0, dot));
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") {
    return true;
  }
  if (stem.size() == 4) {
    const auto prefix = stem.substr(0, 3);
    const auto suffix = stem[3];
    if ((prefix == "com" || prefix == "lpt") && suffix >= '1' && suffix <= '9') {
      return true;
    }
  }
  return false;
}

auto JoinSegments(const std::vector<std::string> &segments) -> std::string {
  std::string joined;
  for (std::size_t i = 0; i < segments.size(); ++i) {
    if (i != 0) {
      joined.push_back('/');
    }
    joined += segments[i];
  }
  return joined;
}

/**
 * 归一化 file 路径：
 *   - `absolute_path` 是路径本身（里面还没有 scheme）；prefix_length 之前的字符是盘符前缀。
 *   - 允许 Windows 盘符形式 `C:/...`（URI 形式传入时是 `/C:/...`，上层剥掉首斜杠）。
 *   - 返回规范化的 root：POSIX = `/a/b`；Windows = `C:/a/b`。
 */
auto NormalizeFileRoot(const std::string &path, bool bare_directory_form, std::string *root, std::string *error)
    -> bool {
  std::string normalized_path = path;
  if (bare_directory_form) {
    // "目录 URI"便利形式：Windows 用户可能给的是反斜杠路径，统一成正斜杠再校验。
    for (auto &value : normalized_path) {
      if (value == '\\') {
        value = '/';
      }
    }
  }
  if (normalized_path.empty()) {
    SetError(error, "invalid object store URI: file path is empty");
    return false;
  }
  if (normalized_path.find('?') != std::string::npos || normalized_path.find('#') != std::string::npos) {
    SetError(error, "invalid object store URI: file path must not contain query ('?') or fragment ('#')");
    return false;
  }
  if (!bare_directory_form && normalized_path.find('\\') != std::string::npos) {
    SetError(error, "invalid object store URI: file URI must use '/' separators");
    return false;
  }
  for (char value : normalized_path) {
    if (IsControlChar(value)) {
      SetError(error, "invalid object store URI: file path contains a control character");
      return false;
    }
  }

  std::string drive;
  std::string rest;
  if (!bare_directory_form && normalized_path.size() >= 3 && normalized_path[0] == '/' &&
      IsAsciiAlpha(normalized_path[1]) && normalized_path[2] == ':' &&
      (normalized_path.size() == 3 || normalized_path[3] == '/')) {
    // `file:///C:/...`：三斜杠 + 盘符。
    drive = normalized_path.substr(1, 2);
    rest = normalized_path.substr(3);
  } else if (bare_directory_form && normalized_path.size() >= 3 && IsAsciiAlpha(normalized_path[0]) &&
             normalized_path[1] == ':' && normalized_path[2] == '/') {
    drive = normalized_path.substr(0, 2);
    rest = normalized_path.substr(2);
  } else {
    rest = normalized_path;
  }

  if (drive.empty() && rest.front() != '/') {
    SetError(error, bare_directory_form
                        ? "invalid object store URI: directory path must be absolute"
                        : "invalid object store URI: file URI must be 'file:///absolute/path'");
    return false;
  }
  if (!drive.empty() && !rest.empty() && rest.front() != '/') {
    SetError(error, "invalid object store URI: malformed Windows drive path");
    return false;
  }
  if (rest.find("//") != std::string::npos) {
    SetError(error, "invalid object store URI: duplicate '/' separator in file path");
    return false;
  }

  std::vector<std::string> segments;
  std::size_t position = rest.empty() ? std::string::npos : 1U;
  while (position != std::string::npos && position < rest.size()) {
    const auto slash = rest.find('/', position);
    const auto end = slash == std::string::npos ? rest.size() : slash;
    const auto segment = rest.substr(position, end - position);
    if (segment.empty() || segment == ".") {
      // 归一化：尾随 '/' 与 "." 段不进入结果。
    } else if (segment == "..") {
      SetError(error, "invalid object store URI: file path must not contain '..' segments");
      return false;
    } else {
      segments.push_back(segment);
    }
    position = slash == std::string::npos ? std::string::npos : slash + 1U;
  }

  const auto joined = JoinSegments(segments);
  if (!drive.empty()) {
    *root = drive + "/";
    *root += joined;
  } else {
    *root = "/";
    *root += joined;
  }
  return true;
}

/** 解析 `s3://bucket/prefix` 的 `bucket/prefix` 部分（bucket 必填，prefix 可空）。 */
auto ParseS3Location(const std::string &rest, ObjectStoreUri *parsed, std::string *error) -> bool {
  if (rest.empty()) {
    SetError(error, "invalid object store URI: s3 URI must be 's3://bucket/prefix'");
    return false;
  }
  for (char value : rest) {
    if (IsControlChar(value)) {
      SetError(error, "invalid object store URI: s3 URI contains a control character");
      return false;
    }
    if (value == '\\' || value == '?' || value == '#' || value == ' ') {
      SetError(error, "invalid object store URI: s3 URI contains an invalid character");
      return false;
    }
  }
  const auto slash = rest.find('/');
  const auto bucket = slash == std::string::npos ? rest : rest.substr(0, slash);
  const auto raw_prefix = slash == std::string::npos ? std::string() : rest.substr(slash + 1U);
  if (bucket.empty()) {
    SetError(error, "invalid object store URI: s3 bucket is empty");
    return false;
  }
  if (bucket.size() > 255U) {
    SetError(error, "invalid object store URI: s3 bucket name is too long");
    return false;
  }
  for (char value : bucket) {
    if (!IsAsciiAlpha(value) && !IsAsciiDigit(value) && value != '.' && value != '-') {
      SetError(error, "invalid object store URI: s3 bucket name contains an invalid character");
      return false;
    }
  }

  std::vector<std::string> segments;
  std::size_t position = 0;
  while (position <= raw_prefix.size()) {
    const auto next = raw_prefix.find('/', position);
    const auto end = next == std::string::npos ? raw_prefix.size() : next;
    const auto segment = raw_prefix.substr(position, end - position);
    if (segment.empty() || segment == ".") {
      // 归一化空段/点段。
    } else if (segment == "..") {
      SetError(error, "invalid object store URI: s3 prefix must not contain '..' segments");
      return false;
    } else {
      segments.push_back(segment);
    }
    if (next == std::string::npos) {
      break;
    }
    position = next + 1U;
  }

  parsed->scheme = "s3";
  parsed->bucket = bucket;
  parsed->root.clear();
  parsed->prefix = JoinSegments(segments);
  parsed->normalized = "s3://" + bucket;
  if (!parsed->prefix.empty()) {
    parsed->normalized += "/" + parsed->prefix;
  }
  return true;
}

/** 解析 file 路径（URI 形式 rest 已去掉 `file://`；或裸绝对目录路径）。 */
auto ParseFileLocation(const std::string &raw_path, bool bare_directory_form, ObjectStoreUri *parsed,
                       std::string *error) -> bool {
  std::string root;
  if (!NormalizeFileRoot(raw_path, bare_directory_form, &root, error)) {
    return false;
  }
  parsed->scheme = "file";
  parsed->bucket.clear();
  parsed->root = root;
  parsed->prefix.clear();
  parsed->normalized = root.front() == '/' ? "file://" + root : "file:///" + root;
  return true;
}

auto Hex32(std::uint32_t value) -> std::string {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "%08x", value);
  return std::string(buffer);
}

/** 已知但当前 build 不支持的 Adapter：构造成功，但所有操作显式失败。 */
class UnsupportedObjectStore final : public ObjectStore {
 public:
  UnsupportedObjectStore(std::string uri, std::string reason) : uri_(std::move(uri)), reason_(std::move(reason)) {}

  auto Kind() const -> const char * override { return "unsupported"; }
  auto Uri() const -> const std::string & override { return uri_; }

  auto Put(const std::string &key, const void *, std::size_t, std::string *error) -> bool override {
    return Fail("put", key, error);
  }
  auto PutFile(const std::string &key, const std::string &, ObjectFileInfo *, std::string *error) -> bool override {
    return Fail("putfile", key, error);
  }
  auto Get(const std::string &key, std::string *data, std::string *error) const -> bool override {
    if (data != nullptr) {
      data->clear();
    }
    return Fail("get", key, error);
  }
  auto GetFile(const std::string &key, const std::string &, ObjectFileInfo *, std::string *error) const -> bool override {
    return Fail("getfile", key, error);
  }
  auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool override {
    if (exists != nullptr) {
      *exists = false;
    }
    return Fail("exists", key, error);
  }
  auto List(const std::string &prefix, std::vector<ObjectInfo> *objects, std::string *error) const -> bool override {
    if (objects != nullptr) {
      objects->clear();
    }
    return Fail("list", prefix, error);
  }
  auto Delete(const std::string &key, std::string *error) -> bool override { return Fail("delete", key, error); }

 private:
  auto Fail(const char *operation, const std::string &key, std::string *error) const -> bool {
    SetError(error, std::string(kObjectUnsupportedPrefix) + "object store " + uri_ + " " + operation + " " + key +
                        ": " + reason_);
    return false;
  }

  std::string uri_;
  std::string reason_;
};

}  // namespace

auto IsObjectNotFound(const std::string &error) -> bool {
  return StartsWith(error, kObjectNotFoundPrefix);
}

auto ClassifyObjectStoreError(const std::string &error) -> ObjectStoreError {
  if (error.empty()) {
    return ObjectStoreError::kNone;
  }
  if (IsObjectNotFound(error)) {
    return ObjectStoreError::kNotFound;
  }
  if (StartsWith(error, kObjectUnsupportedPrefix)) {
    return ObjectStoreError::kUnsupported;
  }
  if (StartsWith(error, kObjectChecksumPrefix)) {
    return ObjectStoreError::kChecksum;
  }
  // 其余（含 "io error: ..."）统一按 I/O 失败处理：调用方可以安全重试/告警。
  return ObjectStoreError::kIo;
}

auto ParseObjectStoreUri(const std::string &uri, ObjectStoreUri *parsed, std::string *error) -> bool {
  if (parsed == nullptr) {
    SetError(error, "invalid object store URI: parsed output must not be null");
    return false;
  }
  *parsed = ObjectStoreUri{};
  if (uri.empty()) {
    SetError(error, "invalid object store URI: URI is empty");
    return false;
  }

  const auto scheme_end = uri.find("://");
  if (scheme_end == std::string::npos) {
    // "目录 URI"便利形式：裸绝对目录路径（/abs 或 C:/abs）等价于 file:// URI。
    return ParseFileLocation(uri, /*bare_directory_form=*/true, parsed, error);
  }

  const auto scheme = LowerAscii(uri.substr(0, scheme_end));
  if (!ValidScheme(scheme)) {
    SetError(error, "invalid object store URI: malformed scheme");
    return false;
  }
  const auto rest = uri.substr(scheme_end + 3U);
  if (scheme == "file") {
    return ParseFileLocation(rest, /*bare_directory_form=*/false, parsed, error);
  }
  if (scheme == "s3") {
    return ParseS3Location(rest, parsed, error);
  }
  SetError(error, "invalid object store URI: unsupported scheme '" + scheme + "'");
  return false;
}

auto ValidateObjectKey(const std::string &key, std::string *normalized, std::string *error) -> bool {
  if (key.empty()) {
    SetError(error, "invalid object key: key is empty");
    return false;
  }
  if (key.size() > kMaxKeyBytes) {
    SetError(error, "invalid object key: key is longer than 1024 bytes");
    return false;
  }
  if (key.front() == '/') {
    SetError(error, "invalid object key: key must not start with '/'");
    return false;
  }
  if (key.back() == '/') {
    SetError(error, "invalid object key: key must not end with '/'");
    return false;
  }

  std::size_t segment_start = 0;
  for (std::size_t i = 0; i <= key.size(); ++i) {
    const char value = i < key.size() ? key[i] : '/';
    if (value == '/') {
      const auto length = i - segment_start;
      if (length == 0) {
        SetError(error, "invalid object key: empty path segment ('//', leading or trailing '/')");
        return false;
      }
      if (length > kMaxKeySegmentBytes) {
        SetError(error, "invalid object key: path segment is longer than 255 bytes");
        return false;
      }
      const auto segment = key.substr(segment_start, length);
      if (segment == "." || segment == "..") {
        SetError(error, "invalid object key: '.' and '..' segments are not allowed");
        return false;
      }
      if (segment == kInternalDirectoryName) {
        SetError(error, "invalid object key: '" + std::string(kInternalDirectoryName) + "' is reserved");
        return false;
      }
      if (IsWindowsDeviceName(segment)) {
        SetError(error, "invalid object key: Windows device name '" + segment + "' is not allowed");
        return false;
      }
      segment_start = i + 1U;
      continue;
    }
    if (!IsPrintableAscii(value)) {
      SetError(error, "invalid object key: only printable ASCII characters are allowed");
      return false;
    }
    if (value == '\\' || IsWindowsReservedChar(value)) {
      SetError(error, "invalid object key: character '" + std::string(1, value) + "' is not allowed");
      return false;
    }
  }

  // 到这里每个 segment 都非空且字符集合法；"."/".." 在逐段检查里已拒绝。
  if (normalized != nullptr) {
    *normalized = key;
  }
  return true;
}

auto VerifyObjectFileInfo(const ObjectFileInfo &actual, const ObjectFileInfo &expected, std::string *error) -> bool {
  if (actual.bytes == expected.bytes && actual.crc32 == expected.crc32) {
    return true;
  }
  if (actual.bytes != expected.bytes) {
    SetError(error, std::string(kObjectChecksumPrefix) + "object size mismatch: expected " +
                        std::to_string(expected.bytes) + " bytes, got " + std::to_string(actual.bytes) + " bytes");
  } else {
    SetError(error, std::string(kObjectChecksumPrefix) + "object crc32 mismatch: expected " + Hex32(expected.crc32) +
                        ", got " + Hex32(actual.crc32));
  }
  return false;
}

auto MakeObjectStore(const std::string &uri, std::string *error) -> std::unique_ptr<ObjectStore> {
  ObjectStoreUri parsed;
  if (!ParseObjectStoreUri(uri, &parsed, error)) {
    return nullptr;
  }
  if (parsed.scheme == "file") {
#if defined(_WIN32)
    const bool absolute = parsed.root.size() >= 3 && IsAsciiAlpha(parsed.root[0]) && parsed.root[1] == ':' &&
                          parsed.root[2] == '/';
#else
    const bool absolute = !parsed.root.empty() && parsed.root.front() == '/';
#endif
    if (!absolute) {
      SetError(error, "invalid object store URI: file URI root must be an absolute path on this platform");
      return nullptr;
    }
    return std::make_unique<LocalObjectStore>(parsed.root, parsed.normalized);
  }
  if (parsed.scheme == "s3") {
    SetError(error, std::string(kObjectUnsupportedPrefix) +
                        "s3 object store is not available in this build (Phase 6 only ships LocalObjectStore)");
    return nullptr;
  }
  SetError(error, std::string(kObjectUnsupportedPrefix) + "object store scheme '" + parsed.scheme +
                      "' is not available in this build");
  return nullptr;
}

auto MakeUnsupportedObjectStore(const std::string &uri, const std::string &reason) -> std::unique_ptr<ObjectStore> {
  return std::make_unique<UnsupportedObjectStore>(
      uri, reason.empty() ? "no adapter for the requested object store in this build" : reason);
}

}  // namespace bustub::replication
