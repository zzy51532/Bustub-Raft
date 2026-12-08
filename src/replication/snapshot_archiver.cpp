//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_archiver.cpp
//
// Identification: src/replication/snapshot_archiver.cpp
//
// Phase 6 S2：快照归档器实现（README 见 snapshot_archiver.h）。
//
// 实现要点：
//   - 远端对象布局 = `<key_prefix>/snapshots/snap-<index>/{MANIFEST,state.bin,ARCHIVE_META}`；
//     `ARCHIVE_META` 是提交标记：先撤销旧标记 → 传 state.bin → 传 MANIFEST → 传 ARCHIVE_META；
//     任一步失败只会留下"不完整归档"（List 忽略、Fetch/Verify 报错），不会假装成一代。
//   - 幂等：已存在且（verify_remote 时）回读校验一致的归档直接跳过；不一致 = 重传修复。
//   - 下载：先校验远端 MANIFEST/ARCHIVE_META，再流式下载 state.bin 到同目录临时目录，
//     校验 size/CRC32 后把 `MANIFEST` 原样字节写回、整目录 rename 发布成 `snap-<index>`，
//     因此恢复目录与 SnapshotStore 的磁盘格式逐字节兼容（不改 disk 格式）。
//   - 错误全部复用 ObjectStore 的四个前缀：not found / unsupported / io error / checksum mismatch，
//     调用方可用 IsObjectNotFound / ClassifyObjectStoreError 直接分类（见 object_store.h）。
//
//===----------------------------------------------------------------------===//

#include "replication/snapshot_archiver.h"

#include <atomic>
#include <cerrno>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "replication/file_util.h"
#include "replication/filesystem_retry.h"

namespace bustub::replication {

namespace {

namespace fs = std::filesystem;

/** SnapshotStore v2 MANIFEST 的磁盘格式版本（与 snapshot_store.cpp 的 kManifestVersion 一致，只读不写）。 */
constexpr int kSnapshotManifestVersion = 2;
/** MANIFEST / ARCHIVE_META 这类元数据对象的读取上限（防御巨型对象被当文本读进内存）。 */
constexpr std::uint64_t kMaxMetadataBytes = 1024ULL * 1024ULL;

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

auto StartsWith(const std::string &text, const char *prefix) -> bool {
  const std::size_t length = std::strlen(prefix);
  return text.size() >= length && text.compare(0, length, prefix) == 0;
}

/** 去掉 `prefix` 前缀（调用方保证 StartsWith 为真），用于给已有分类的错误补上下文。 */
auto StripPrefix(const std::string &text, const char *prefix) -> std::string {
  return StartsWith(text, prefix) ? text.substr(std::strlen(prefix)) : text;
}

auto IoError(const std::string &detail) -> std::string { return std::string(kObjectIoPrefix) + detail; }
auto NotFoundError(const std::string &detail) -> std::string { return std::string(kObjectNotFoundPrefix) + detail; }
auto ChecksumError(const std::string &detail) -> std::string {
  return std::string(kObjectChecksumPrefix) + detail;
}

auto ProcessId() -> unsigned long {
#if defined(_WIN32)
  return static_cast<unsigned long>(::_getpid());
#else
  return static_cast<unsigned long>(::getpid());
#endif
}

/** 进程内唯一序号（临时目录/发布目录名）；多线程安全。 */
auto NextUniqueSequence() -> std::uint64_t {
  static std::atomic<std::uint64_t> sequence{0};
  return sequence.fetch_add(1, std::memory_order_relaxed);
}

/** Unix epoch 毫秒（UTC）；跨进程/重启有意义，用于 ARCHIVE_META.created_at。 */
auto NowUnixMillis() -> std::int64_t {
  const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(since_epoch).count();
}

auto HexCrc(std::uint32_t crc) -> std::string {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "%08x", crc);
  return {buffer};
}

auto ParseInt64Strict(const std::string &text, std::int64_t *value) -> bool {
  if (text.empty()) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const long long parsed = std::strtoll(text.c_str(), &end, 10);
  if (end == text.c_str() || *end != '\0' || errno == ERANGE) {
    return false;
  }
  *value = static_cast<std::int64_t>(parsed);
  return true;
}

auto ParseUint64Strict(const std::string &text, std::uint64_t *value) -> bool {
  if (text.empty() || text.front() == '-') {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const unsigned long long parsed = std::strtoull(text.c_str(), &end, 10);
  if (end == text.c_str() || *end != '\0' || errno == ERANGE) {
    return false;
  }
  *value = static_cast<std::uint64_t>(parsed);
  return true;
}

auto ParseIntStrict(const std::string &text, int *value) -> bool {
  std::int64_t parsed = 0;
  if (!ParseInt64Strict(text, &parsed) || parsed < -2147483647LL - 1LL || parsed > 2147483647LL) {
    return false;
  }
  *value = static_cast<int>(parsed);
  return true;
}

auto ParseCrcHexStrict(const std::string &text, std::uint32_t *value) -> bool {
  if (text.empty() || text.size() > 8) {
    return false;
  }
  for (const char character : text) {
    const bool digit = character >= '0' && character <= '9';
    const bool lower = character >= 'a' && character <= 'f';
    const bool upper = character >= 'A' && character <= 'F';
    if (!digit && !lower && !upper) {
      return false;
    }
  }
  errno = 0;
  char *end = nullptr;
  const unsigned long parsed = std::strtoul(text.c_str(), &end, 16);
  if (end == text.c_str() || *end != '\0' || errno == ERANGE || parsed > 0xFFFFFFFFUL) {
    return false;
  }
  *value = static_cast<std::uint32_t>(parsed);
  return true;
}

/** 严格解析 `snap-<digits>` 目录名；失败返回 0。 */
auto ParseSnapDirectoryIndex(const std::string &name) -> int {
  static constexpr const char *kPrefix = "snap-";
  const std::size_t prefix_length = std::strlen(kPrefix);
  if (name.size() <= prefix_length || name.compare(0, prefix_length, kPrefix) != 0) {
    return 0;
  }
  const auto digits = name.substr(prefix_length);
  for (const char character : digits) {
    if (character < '0' || character > '9') {
      return 0;
    }
  }
  int index = 0;
  if (!ParseIntStrict(digits, &index) || index <= 0) {
    return 0;
  }
  return index;
}

/**
 * 尽力清理临时目录：Windows 上 remove_all 可能与杀毒/索引器的瞬时目录句柄冲突，
 * 用 filesystem_retry 的有限重试（Linux 走单次语义）；失败也不向调用方报错。
 */
void RemoveAllQuietly(const std::string &path) {
  if (path.empty()) {
    return;
  }
  std::error_code ignored;
  file::RemoveAllWithRetry(fs::path(path), &ignored);
}

/** 在系统临时目录下建唯一目录；失败返回空串 + io error。 */
auto CreateTemporaryDirectory(const std::string &tag, std::string *error) -> std::string {
  std::error_code path_error;
  const fs::path base = fs::temp_directory_path(path_error);
  if (path_error) {
    SetError(error, IoError("cannot locate system temp directory: " + path_error.message()));
    return {};
  }
  for (int attempt = 0; attempt < 8; ++attempt) {
    const auto candidate = base / ("bustub-snapshot-archiver-" + tag + "-" + std::to_string(ProcessId()) + "-" +
                                   std::to_string(NextUniqueSequence()));
    std::error_code create_error;
    if (fs::create_directory(candidate, create_error)) {
      return candidate.string();
    }
    if (create_error) {
      SetError(error, IoError("cannot create temp directory '" + candidate.string() + "': " + create_error.message()));
      return {};
    }
  }
  SetError(error, IoError("cannot create a unique temp directory under '" + base.string() + "'"));
  return {};
}

/** 整数转字符串（带上下文，便于错误串定位）。 */
auto DescribeValue(const std::string &text) -> std::string { return "'" + text + "'"; }

}  // namespace

SnapshotArchiver::SnapshotArchiver(std::string snapshot_store_dir, ObjectStore *object_store,
                                   SnapshotArchiverOptions options)
    : snapshot_store_dir_(std::move(snapshot_store_dir)), object_store_(object_store), options_(std::move(options)) {}

auto SnapshotArchiver::ArchivedGenerationPrefix(int index) const -> std::string {
  std::string prefix;
  if (!options_.key_prefix.empty()) {
    prefix = options_.key_prefix;
    prefix.push_back('/');
  }
  return prefix + kSnapshotsDirectory + "/snap-" + std::to_string(index);
}

auto SnapshotArchiver::ValidateOptions(std::string *error) const -> bool {
  if (object_store_ == nullptr) {
    SetError(error, IoError("snapshot archiver has no object store"));
    return false;
  }
  // `snapshot_store_dir_` 只对"本地 → 远端"的上传（ArchiveGeneration）必需；
  // 远端列举/下载（ListArchived / FetchGeneration / Verify）不需要本地快照目录，
  // 因此这里不拒绝空目录（Phase 6 S5：归档服务可以在没有本地快照目录时列举/恢复）。
  return true;
}

/** `snapshot_store_dir_` 仅在"读取本地一代"时必需；空目录 = 调用方配置错误。 */
auto SnapshotArchiver::ValidateLocalStore(std::string *error) const -> bool {
  if (snapshot_store_dir_.empty()) {
    SetError(error, IoError("snapshot store directory is empty"));
    return false;
  }
  return true;
}

auto SnapshotArchiver::NormalizedKeyPrefix(std::string *prefix, std::string *error) const -> bool {
  prefix->clear();
  if (options_.key_prefix.empty()) {
    return true;
  }
  std::string detail;
  if (!ValidateObjectKey(options_.key_prefix, prefix, &detail)) {
    SetError(error, IoError("invalid archive key prefix " + DescribeValue(options_.key_prefix) + ": " + detail));
    return false;
  }
  return true;
}

auto SnapshotArchiver::MakeObjectKey(int index, const std::string &file_name, std::string *key,
                                     std::string *error) const -> bool {
  if (index <= 0) {
    SetError(error, IoError("invalid snapshot index " + std::to_string(index) + ": index must be positive"));
    return false;
  }
  if (file_name != kManifestName && file_name != kStateName && file_name != kArchiveMetaName) {
    SetError(error, IoError("invalid archive object name " + DescribeValue(file_name)));
    return false;
  }
  std::string prefix;
  if (!NormalizedKeyPrefix(&prefix, error)) {
    return false;
  }
  std::string raw_key;
  if (!prefix.empty()) {
    raw_key = prefix;
    raw_key.push_back('/');
  }
  raw_key += std::string(kSnapshotsDirectory) + "/snap-" + std::to_string(index) + "/" + file_name;
  std::string normalized;
  std::string detail;
  if (!ValidateObjectKey(raw_key, &normalized, &detail)) {
    // 正常情况下走不到（prefix 已校验、文件名固定）；保留防御以覆盖未来布局改动。
    SetError(error, IoError("invalid archive object key " + DescribeValue(raw_key) + ": " + detail));
    return false;
  }
  *key = std::move(normalized);
  return true;
}

auto SnapshotArchiver::ReadFileText(const std::string &path, const std::string &context, std::string *text,
                                    std::string *error) const -> bool {
  const fs::path file_path(path);
  std::error_code status_error;
  const auto status = fs::symlink_status(file_path, status_error);
  if (status_error) {
    if (status_error == std::errc::no_such_file_or_directory) {
      SetError(error, NotFoundError(context));
    } else {
      SetError(error, IoError(context + ": cannot stat: " + status_error.message()));
    }
    return false;
  }
  if (!fs::exists(status)) {
    SetError(error, NotFoundError(context));
    return false;
  }
  if (!fs::is_regular_file(status)) {
    SetError(error, IoError(context + ": not a regular file"));
    return false;
  }
  std::error_code size_error;
  const auto size = fs::file_size(file_path, size_error);
  if (size_error) {
    SetError(error, IoError(context + ": cannot determine size: " + size_error.message()));
    return false;
  }
  if (size > kMaxMetadataBytes) {
    SetError(error, IoError(context + ": metadata file is larger than " + std::to_string(kMaxMetadataBytes) +
                                      " bytes"));
    return false;
  }
  std::ifstream input(file_path, std::ios::binary);
  if (!input) {
    SetError(error, IoError(context + ": cannot open"));
    return false;
  }
  std::string data(static_cast<std::size_t>(size), '\0');
  if (!data.empty()) {
    input.read(data.data(), static_cast<std::streamsize>(data.size()));
    if (input.gcount() != static_cast<std::streamsize>(data.size())) {
      SetError(error, IoError(context + ": short read"));
      return false;
    }
  }
  *text = std::move(data);
  return true;
}

auto SnapshotArchiver::ParseSnapshotManifest(const std::string &text, int expected_index,
                                             const std::string &context, ManifestFields *fields,
                                             std::string *error) -> bool {
  ManifestFields parsed;
  bool have_version = false;
  bool have_index = false;
  bool have_term = false;
  bool have_bytes = false;
  bool have_crc = false;
  std::istringstream input(text);
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    const auto equals = line.find('=');
    if (equals == std::string::npos) {
      continue;  // 与 SnapshotStore::ReadGeneration 一致：容忍无 '=' 的行
    }
    const auto key = line.substr(0, equals);
    const auto value = line.substr(equals + 1);
    if (key == "version") {
      if (!ParseIntStrict(value, &parsed.version)) {
        SetError(error, IoError(context + ": invalid 'version' value " + DescribeValue(value)));
        return false;
      }
      have_version = true;
    } else if (key == "last_index") {
      if (!ParseIntStrict(value, &parsed.index)) {
        SetError(error, IoError(context + ": invalid 'last_index' value " + DescribeValue(value)));
        return false;
      }
      have_index = true;
    } else if (key == "last_term") {
      if (!ParseIntStrict(value, &parsed.term)) {
        SetError(error, IoError(context + ": invalid 'last_term' value " + DescribeValue(value)));
        return false;
      }
      have_term = true;
    } else if (key == "state_bytes") {
      if (!ParseUint64Strict(value, &parsed.state_bytes)) {
        SetError(error, IoError(context + ": invalid 'state_bytes' value " + DescribeValue(value)));
        return false;
      }
      have_bytes = true;
    } else if (key == "state_crc") {
      if (!ParseCrcHexStrict(value, &parsed.state_crc)) {
        SetError(error, IoError(context + ": invalid 'state_crc' value " + DescribeValue(value)));
        return false;
      }
      have_crc = true;
    }
  }
  if (!have_version || !have_index || !have_term || !have_bytes || !have_crc) {
    std::string missing;
    if (!have_version) {
      missing += " version";
    }
    if (!have_index) {
      missing += " last_index";
    }
    if (!have_term) {
      missing += " last_term";
    }
    if (!have_bytes) {
      missing += " state_bytes";
    }
    if (!have_crc) {
      missing += " state_crc";
    }
    SetError(error, IoError(context + ": missing required field(s):" + missing));
    return false;
  }
  if (parsed.version != kSnapshotManifestVersion) {
    SetError(error, IoError(context + ": unsupported snapshot manifest version " + std::to_string(parsed.version)));
    return false;
  }
  if (parsed.index != expected_index) {
    SetError(error, IoError(context + ": last_index=" + std::to_string(parsed.index) +
                                    " does not match expected index " + std::to_string(expected_index)));
    return false;
  }
  if (parsed.index <= 0) {
    SetError(error, IoError(context + ": last_index must be positive"));
    return false;
  }
  if (parsed.term < 0) {
    SetError(error, IoError(context + ": last_term must not be negative"));
    return false;
  }
  *fields = parsed;
  return true;
}

auto SnapshotArchiver::ParseArchiveMeta(const std::string &text, const std::string &context,
                                        SnapshotArchiveInfo *info, std::string *error) -> bool {
  SnapshotArchiveInfo parsed;
  bool have_version = false;
  bool have_index = false;
  bool have_term = false;
  bool have_bytes = false;
  bool have_crc = false;
  bool have_created_at = false;
  std::istringstream input(text);
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    const auto equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    const auto key = line.substr(0, equals);
    const auto value = line.substr(equals + 1);
    if (key == "version") {
      if (!ParseIntStrict(value, &parsed.version)) {
        SetError(error, IoError(context + ": invalid 'version' value " + DescribeValue(value)));
        return false;
      }
      have_version = true;
    } else if (key == "index") {
      if (!ParseIntStrict(value, &parsed.index)) {
        SetError(error, IoError(context + ": invalid 'index' value " + DescribeValue(value)));
        return false;
      }
      have_index = true;
    } else if (key == "term") {
      if (!ParseIntStrict(value, &parsed.term)) {
        SetError(error, IoError(context + ": invalid 'term' value " + DescribeValue(value)));
        return false;
      }
      have_term = true;
    } else if (key == "bytes") {
      if (!ParseUint64Strict(value, &parsed.state_bytes)) {
        SetError(error, IoError(context + ": invalid 'bytes' value " + DescribeValue(value)));
        return false;
      }
      have_bytes = true;
    } else if (key == "state_crc") {
      if (!ParseCrcHexStrict(value, &parsed.state_crc)) {
        SetError(error, IoError(context + ": invalid 'state_crc' value " + DescribeValue(value)));
        return false;
      }
      have_crc = true;
    } else if (key == "created_at") {
      if (!ParseInt64Strict(value, &parsed.created_at_ms)) {
        SetError(error, IoError(context + ": invalid 'created_at' value " + DescribeValue(value)));
        return false;
      }
      have_created_at = true;
    }
  }
  if (!have_version || !have_index || !have_term || !have_bytes || !have_crc || !have_created_at) {
    std::string missing;
    if (!have_version) {
      missing += " version";
    }
    if (!have_index) {
      missing += " index";
    }
    if (!have_term) {
      missing += " term";
    }
    if (!have_bytes) {
      missing += " bytes";
    }
    if (!have_crc) {
      missing += " state_crc";
    }
    if (!have_created_at) {
      missing += " created_at";
    }
    SetError(error, IoError(context + ": missing required field(s):" + missing));
    return false;
  }
  if (parsed.version != kArchiveFormatVersion) {
    SetError(error, IoError(context + ": unsupported archive format version " + std::to_string(parsed.version)));
    return false;
  }
  if (parsed.index <= 0) {
    SetError(error, IoError(context + ": index must be positive"));
    return false;
  }
  if (parsed.term < 0) {
    SetError(error, IoError(context + ": term must not be negative"));
    return false;
  }
  if (parsed.created_at_ms < 0) {
    SetError(error, IoError(context + ": created_at must not be negative"));
    return false;
  }
  *info = parsed;
  return true;
}

auto SnapshotArchiver::FormatArchiveMeta(const SnapshotArchiveInfo &info) -> std::string {
  std::ostringstream output;
  output << "version=" << info.version << "\n";
  output << "index=" << info.index << "\n";
  output << "term=" << info.term << "\n";
  output << "bytes=" << info.state_bytes << "\n";
  output << "state_crc=" << HexCrc(info.state_crc) << "\n";
  output << "created_at=" << info.created_at_ms << "\n";
  return output.str();
}

auto SnapshotArchiver::ReadLocalGeneration(int index, LocalGeneration *generation, std::string *error) const -> bool {
  if (index <= 0) {
    SetError(error, IoError("invalid snapshot index " + std::to_string(index) + ": index must be positive"));
    return false;
  }
  const fs::path store_dir(snapshot_store_dir_);
  const fs::path generation_dir = store_dir / ("snap-" + std::to_string(index));
  std::error_code directory_error;
  const auto directory_status = fs::symlink_status(generation_dir, directory_error);
  if (directory_error && directory_error != std::errc::no_such_file_or_directory) {
    SetError(error, IoError("cannot stat local snapshot generation " + DescribeValue(generation_dir.string()) + ": " +
                            directory_error.message()));
    return false;
  }
  if (!fs::exists(directory_status)) {
    SetError(error, NotFoundError("local snapshot generation snap-" + std::to_string(index) + " in " +
                                  DescribeValue(snapshot_store_dir_)));
    return false;
  }
  if (!fs::is_directory(directory_status)) {
    SetError(error, IoError("local snapshot generation " + DescribeValue(generation_dir.string()) +
                            " is not a directory"));
    return false;
  }
  const fs::path manifest_path = generation_dir / kManifestName;
  const fs::path state_path = generation_dir / kStateName;
  const std::string manifest_context = "local snapshot MANIFEST for snap-" + std::to_string(index) + " " +
                                       DescribeValue(manifest_path.string());
  std::string manifest_text;
  if (!ReadFileText(manifest_path.string(), manifest_context, &manifest_text, error)) {
    return false;
  }
  ManifestFields fields;
  if (!ParseSnapshotManifest(manifest_text, index, manifest_context, &fields, error)) {
    return false;
  }
  std::error_code state_error;
  const auto state_status = fs::symlink_status(state_path, state_error);
  if (state_error && state_error != std::errc::no_such_file_or_directory) {
    SetError(error, IoError("cannot stat local snapshot state file " + DescribeValue(state_path.string()) + ": " +
                            state_error.message()));
    return false;
  }
  if (!fs::exists(state_status) || !fs::is_regular_file(state_status)) {
    SetError(error, NotFoundError("local snapshot state file " + DescribeValue(state_path.string())));
    return false;
  }
  std::error_code size_error;
  const auto state_size = fs::file_size(state_path, size_error);
  if (size_error) {
    SetError(error, IoError("cannot determine size of " + DescribeValue(state_path.string()) + ": " +
                            size_error.message()));
    return false;
  }
  if (state_size != fields.state_bytes) {
    SetError(error, ChecksumError("local snapshot snap-" + std::to_string(index) + " state.bin " +
                                  DescribeValue(state_path.string()) + " has " + std::to_string(state_size) +
                                  " bytes but MANIFEST says " + std::to_string(fields.state_bytes)));
    return false;
  }
  LocalGeneration local;
  local.index = index;
  local.term = fields.term;
  local.state_bytes = fields.state_bytes;
  local.state_crc = fields.state_crc;
  local.manifest_path = manifest_path.string();
  local.state_path = state_path.string();
  *generation = std::move(local);
  return true;
}

auto SnapshotArchiver::ReadRemoteMetadata(int index, SnapshotArchiveInfo *info, std::string *manifest_bytes,
                                          std::string *error) const -> bool {
  std::string manifest_key;
  std::string meta_key;
  if (!MakeObjectKey(index, kManifestName, &manifest_key, error) ||
      !MakeObjectKey(index, kArchiveMetaName, &meta_key, error)) {
    return false;
  }
  std::string manifest_text;
  if (!object_store_->Get(manifest_key, &manifest_text, error)) {
    return false;
  }
  const std::string manifest_context = "archived MANIFEST " + DescribeValue(manifest_key);
  ManifestFields fields;
  if (!ParseSnapshotManifest(manifest_text, index, manifest_context, &fields, error)) {
    return false;
  }
  std::string meta_text;
  if (!object_store_->Get(meta_key, &meta_text, error)) {
    return false;
  }
  const std::string meta_context = "archived metadata " + DescribeValue(meta_key);
  SnapshotArchiveInfo meta;
  if (!ParseArchiveMeta(meta_text, meta_context, &meta, error)) {
    return false;
  }
  const bool consistent = meta.index == fields.index && meta.term == fields.term &&
                          meta.state_bytes == fields.state_bytes && meta.state_crc == fields.state_crc;
  if (!consistent) {
    SetError(error, ChecksumError("archived snap-" + std::to_string(index) + " metadata " +
                                  DescribeValue(meta_key) + " (index=" + std::to_string(meta.index) +
                                  " term=" + std::to_string(meta.term) + " bytes=" +
                                  std::to_string(meta.state_bytes) + " crc=" + HexCrc(meta.state_crc) +
                                  ") is inconsistent with MANIFEST " + DescribeValue(manifest_key) +
                                  " (index=" + std::to_string(fields.index) + " term=" + std::to_string(fields.term) +
                                  " bytes=" + std::to_string(fields.state_bytes) + " crc=" + HexCrc(fields.state_crc) +
                                  ")"));
    return false;
  }
  *info = meta;
  if (manifest_bytes != nullptr) {
    *manifest_bytes = std::move(manifest_text);
  }
  return true;
}

auto SnapshotArchiver::DownloadStateObject(int index, const SnapshotArchiveInfo &info, const std::string &dest_path,
                                           std::string *error) const -> bool {
  std::string state_key;
  if (!MakeObjectKey(index, kStateName, &state_key, error)) {
    return false;
  }
  ObjectFileInfo actual;
  if (!object_store_->GetFile(state_key, dest_path, &actual, error)) {
    return false;
  }
  const ObjectFileInfo expected{info.state_bytes, info.state_crc};
  std::string detail;
  if (!VerifyObjectFileInfo(actual, expected, &detail)) {
    SetError(error, ChecksumError("archived snap-" + std::to_string(index) + " state.bin " + DescribeValue(state_key) +
                                  ": " + StripPrefix(detail, kObjectChecksumPrefix)));
    return false;
  }
  return true;
}

auto SnapshotArchiver::VerifyRemote(int index, SnapshotArchiveInfo *info, std::string *error) const -> bool {
  SnapshotArchiveInfo remote;
  std::string manifest_text;
  if (!ReadRemoteMetadata(index, &remote, &manifest_text, error)) {
    return false;
  }
  std::string temp_error;
  const auto temp_dir = CreateTemporaryDirectory("verify", &temp_error);
  if (temp_dir.empty()) {
    SetError(error, temp_error);
    return false;
  }
  const auto state_path = (fs::path(temp_dir) / kStateName).string();
  const bool downloaded = DownloadStateObject(index, remote, state_path, error);
  RemoveAllQuietly(temp_dir);
  if (!downloaded) {
    return false;
  }
  if (info != nullptr) {
    *info = remote;
  }
  return true;
}

auto SnapshotArchiver::RemoteArchiveMatches(const LocalGeneration &local, bool *matches, std::string *error) const
    -> bool {
  *matches = false;
  std::string meta_key;
  if (!MakeObjectKey(local.index, kArchiveMetaName, &meta_key, error)) {
    return false;
  }
  bool exists = false;
  if (!object_store_->Exists(meta_key, &exists, error)) {
    return false;
  }
  if (!exists) {
    return true;  // 尚未归档（或不完整归档没有提交标记）
  }
  std::string meta_text;
  if (!object_store_->Get(meta_key, &meta_text, error)) {
    return false;
  }
  std::string ignored;
  SnapshotArchiveInfo remote;
  if (!ParseArchiveMeta(meta_text, "archived metadata " + DescribeValue(meta_key), &remote, &ignored)) {
    return true;  // 元数据坏了：当作"需要重传修复"
  }
  if (remote.index != local.index || remote.term != local.term || remote.state_bytes != local.state_bytes ||
      remote.state_crc != local.state_crc) {
    return true;  // 远端归档与本地这一代不一致：重传
  }
  std::string manifest_key;
  std::string state_key;
  if (!MakeObjectKey(local.index, kManifestName, &manifest_key, error) ||
      !MakeObjectKey(local.index, kStateName, &state_key, error)) {
    return false;
  }
  bool manifest_exists = false;
  if (!object_store_->Exists(manifest_key, &manifest_exists, error)) {
    return false;
  }
  if (!manifest_exists) {
    return true;
  }
  bool state_exists = false;
  if (!object_store_->Exists(state_key, &state_exists, error)) {
    return false;
  }
  if (!state_exists) {
    return true;
  }
  if (!options_.verify_remote) {
    *matches = true;
    return true;
  }
  // 回读校验：通过才幂等跳过；任何不一致/缺失都视作需要重传修复（不把损坏归档当成本地错误）。
  SnapshotArchiveInfo verified;
  if (!VerifyRemote(local.index, &verified, &ignored)) {
    return true;
  }
  *matches = true;
  return true;
}

auto SnapshotArchiver::ArchiveGeneration(int index, std::string *error) -> bool {
  try {
    if (error != nullptr) {
      error->clear();
    }
    if (!ValidateOptions(error)) {
      return false;
    }
    if (!ValidateLocalStore(error)) {
      return false;
    }
    LocalGeneration local;
    if (!ReadLocalGeneration(index, &local, error)) {
      return false;
    }
    std::string state_key;
    std::string manifest_key;
    std::string meta_key;
    if (!MakeObjectKey(index, kStateName, &state_key, error) ||
        !MakeObjectKey(index, kManifestName, &manifest_key, error) ||
        !MakeObjectKey(index, kArchiveMetaName, &meta_key, error)) {
      return false;
    }
    bool matches = false;
    if (!RemoteArchiveMatches(local, &matches, error)) {
      return false;
    }
    if (matches) {
      return true;  // 幂等：已归档且（verify_remote 时）回读一致
    }

    // 上传顺序 = state.bin → MANIFEST → ARCHIVE_META；先撤销旧提交标记，
    // 这样半途失败留下的是"不完整归档"（List 忽略、Fetch/Verify 报错），不会被误认为完整。
    if (!object_store_->Delete(meta_key, error)) {
      return false;
    }
    ObjectFileInfo uploaded;
    if (!object_store_->PutFile(state_key, local.state_path, &uploaded, error)) {
      return false;
    }
    if (uploaded.bytes != local.state_bytes || uploaded.crc32 != local.state_crc) {
      SetError(error, ChecksumError("local snapshot snap-" + std::to_string(index) + " state.bin " +
                                    DescribeValue(local.state_path) + " does not match its MANIFEST during archive: "
                                    "MANIFEST bytes=" +
                                    std::to_string(local.state_bytes) + " crc=" + HexCrc(local.state_crc) +
                                    ", uploaded bytes=" + std::to_string(uploaded.bytes) + " crc=" +
                                    HexCrc(uploaded.crc32)));
      return false;
    }

    // 重新读一次 MANIFEST 原样字节：上传窗口内本地代若被替换，以最新 MANIFEST 与本轮 state.bin 的
    // 大小/CRC 交叉校验；不一致 = 失败（不发布提交标记）。
    const std::string manifest_context = "local snapshot MANIFEST for snap-" + std::to_string(index) + " " +
                                         DescribeValue(local.manifest_path);
    std::string manifest_text;
    if (!ReadFileText(local.manifest_path, manifest_context, &manifest_text, error)) {
      return false;
    }
    ManifestFields fields;
    if (!ParseSnapshotManifest(manifest_text, index, manifest_context, &fields, error)) {
      return false;
    }
    if (fields.state_bytes != uploaded.bytes || fields.state_crc != uploaded.crc32) {
      SetError(error, ChecksumError("local snapshot snap-" + std::to_string(index) +
                                    " MANIFEST and state.bin changed during archive: MANIFEST bytes=" +
                                    std::to_string(fields.state_bytes) + " crc=" + HexCrc(fields.state_crc) +
                                    ", state.bin bytes=" + std::to_string(uploaded.bytes) + " crc=" +
                                    HexCrc(uploaded.crc32)));
      return false;
    }
    if (!object_store_->Put(manifest_key, manifest_text.data(), manifest_text.size(), error)) {
      return false;
    }

    SnapshotArchiveInfo meta;
    meta.version = kArchiveFormatVersion;
    meta.index = index;
    meta.term = fields.term;
    meta.state_bytes = fields.state_bytes;
    meta.state_crc = fields.state_crc;
    meta.created_at_ms = NowUnixMillis();
    const std::string meta_text = FormatArchiveMeta(meta);
    if (!object_store_->Put(meta_key, meta_text.data(), meta_text.size(), error)) {
      return false;
    }
    if (options_.verify_remote) {
      return Verify(index, error);
    }
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError(std::string("unexpected exception while archiving snapshot: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("unexpected non-standard exception while archiving snapshot"));
    return false;
  }
}

auto SnapshotArchiver::ListArchived(std::vector<SnapshotArchiveInfo> *generations, std::string *error) const -> bool {
  try {
    if (error != nullptr) {
      error->clear();
    }
    if (generations == nullptr) {
      SetError(error, IoError("archived generations output must not be null"));
      return false;
    }
    generations->clear();
    if (!ValidateOptions(error)) {
      return false;
    }
    std::string prefix;
    if (!NormalizedKeyPrefix(&prefix, error)) {
      return false;
    }
    std::string list_prefix;
    if (!prefix.empty()) {
      list_prefix = prefix + "/";
    }
    list_prefix += std::string(kSnapshotsDirectory) + "/";

    std::vector<ObjectInfo> objects;
    if (!object_store_->List(list_prefix, &objects, error)) {
      return false;
    }

    struct Entry {
      bool has_manifest{false};
      bool has_state{false};
      bool has_meta{false};
      std::uint64_t object_bytes{0};
    };
    std::map<int, Entry> entries;
    for (const auto &object : objects) {
      if (object.key.size() <= list_prefix.size() || object.key.compare(0, list_prefix.size(), list_prefix) != 0) {
        continue;
      }
      const auto relative = object.key.substr(list_prefix.size());
      const auto slash = relative.find('/');
      if (slash == std::string::npos) {
        continue;
      }
      const auto directory = relative.substr(0, slash);
      const auto file_name = relative.substr(slash + 1);
      if (file_name.find('/') != std::string::npos) {
        continue;  // 忽略 `snap-<n>/` 下更深层的对象
      }
      const int index = ParseSnapDirectoryIndex(directory);
      if (index <= 0) {
        continue;
      }
      auto &entry = entries[index];
      if (file_name == kManifestName) {
        entry.has_manifest = true;
      } else if (file_name == kStateName) {
        entry.has_state = true;
      } else if (file_name == kArchiveMetaName) {
        entry.has_meta = true;
      } else {
        continue;  // 未知文件不参与"完整归档"判定，也不计入大小
      }
      entry.object_bytes += object.size;
    }

    for (const auto &[index, entry] : entries) {
      if (!entry.has_manifest || !entry.has_state || !entry.has_meta) {
        continue;  // 半截归档：List 的语义是"可用归档"，严格错误由 Verify 给出
      }
      std::string meta_key;
      std::string ignored;
      if (!MakeObjectKey(index, kArchiveMetaName, &meta_key, &ignored)) {
        continue;
      }
      std::string meta_text;
      std::string object_error;
      if (!object_store_->Get(meta_key, &meta_text, &object_error)) {
        if (IsObjectNotFound(object_error)) {
          continue;
        }
        SetError(error, object_error);  // 真 I/O 错误不静默吞掉
        return false;
      }
      SnapshotArchiveInfo info;
      if (!ParseArchiveMeta(meta_text, "archived metadata " + DescribeValue(meta_key), &info, &ignored)) {
        continue;
      }
      if (info.index != index) {
        continue;
      }
      info.object_bytes = entry.object_bytes;
      generations->push_back(info);
    }
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError(std::string("unexpected exception while listing archived snapshots: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("unexpected non-standard exception while listing archived snapshots"));
    return false;
  }
}

auto SnapshotArchiver::FetchGeneration(int index, const std::string &dest_dir, std::string *error) const -> bool {
  try {
    if (error != nullptr) {
      error->clear();
    }
    if (!ValidateOptions(error)) {
      return false;
    }
    if (index <= 0) {
      SetError(error, IoError("invalid snapshot index " + std::to_string(index) + ": index must be positive"));
      return false;
    }
    if (dest_dir.empty()) {
      SetError(error, IoError("destination directory is empty"));
      return false;
    }

    // 先读远端元数据（小对象）：归档不存在/损坏时不创建任何本地目录。
    SnapshotArchiveInfo info;
    std::string manifest_text;
    if (!ReadRemoteMetadata(index, &info, &manifest_text, error)) {
      return false;
    }

    const fs::path destination(dest_dir);
    std::error_code destination_error;
    const auto destination_status = fs::symlink_status(destination, destination_error);
    if (destination_error && destination_error != std::errc::no_such_file_or_directory) {
      SetError(error, IoError("cannot stat destination directory " + DescribeValue(dest_dir) + ": " +
                              destination_error.message()));
      return false;
    }
    if (fs::exists(destination_status) && !fs::is_directory(destination_status)) {
      SetError(error, IoError("destination " + DescribeValue(dest_dir) + " is not a directory"));
      return false;
    }
    std::error_code create_error;
    fs::create_directories(destination, create_error);
    if (create_error) {
      SetError(error, IoError("cannot create destination directory " + DescribeValue(dest_dir) + ": " +
                              create_error.message()));
      return false;
    }

    const fs::path target = destination / ("snap-" + std::to_string(index));
    std::error_code target_error;
    const auto target_status = fs::symlink_status(target, target_error);
    if (target_error && target_error != std::errc::no_such_file_or_directory) {
      SetError(error, IoError("cannot stat destination generation " + DescribeValue(target.string()) + ": " +
                              target_error.message()));
      return false;
    }
    if (fs::exists(target_status)) {
      SetError(error, IoError("destination generation " + DescribeValue(target.string()) +
                              " already exists; refusing to overwrite"));
      return false;
    }

    const auto staging = destination / (".snapshot-archiver-" + std::to_string(ProcessId()) + "-" +
                                        std::to_string(NextUniqueSequence()) + "-snap-" + std::to_string(index) +
                                        ".tmp");
    std::error_code staging_error;
    if (!fs::create_directory(staging, staging_error)) {
      SetError(error, IoError("cannot create staging directory " + DescribeValue(staging.string()) +
                              (staging_error ? ": " + staging_error.message() : std::string())));
      return false;
    }

    bool ok = true;
    const auto staging_state = (staging / kStateName).string();
    if (!DownloadStateObject(index, info, staging_state, error)) {
      ok = false;
    }
    if (ok) {
      const auto staging_manifest = (staging / kManifestName).string();
      if (!file::WriteFileSynced(staging_manifest, manifest_text.data(), manifest_text.size())) {
        SetError(error, IoError("cannot write fetched MANIFEST " + DescribeValue(staging_manifest)));
        ok = false;
      }
    }
    if (ok) {
      file::SyncDirectory(staging.string());
      // 整目录 rename 发布：Windows 上权限/共享冲突是瞬时的，用有限重试；
      // Linux 上等价于原来的单次 fs::rename（语义/错误码不变）。
      std::error_code publish_error;
      if (!file::RenameWithRetry(staging, target, &publish_error)) {
        SetError(error, IoError("cannot publish fetched generation " + DescribeValue(target.string()) + ": " +
                                publish_error.message()));
        ok = false;
      }
    }
    if (ok) {
      file::SyncDirectory(destination.string());
    } else {
      RemoveAllQuietly(staging.string());
    }
    return ok;
  } catch (const std::exception &exception) {
    SetError(error, IoError(std::string("unexpected exception while fetching snapshot: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("unexpected non-standard exception while fetching snapshot"));
    return false;
  }
}

auto SnapshotArchiver::Verify(int index, std::string *error) const -> bool {
  try {
    if (error != nullptr) {
      error->clear();
    }
    if (!ValidateOptions(error)) {
      return false;
    }
    if (index <= 0) {
      SetError(error, IoError("invalid snapshot index " + std::to_string(index) + ": index must be positive"));
      return false;
    }
    return VerifyRemote(index, nullptr, error);
  } catch (const std::exception &exception) {
    SetError(error, IoError(std::string("unexpected exception while verifying snapshot: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("unexpected non-standard exception while verifying snapshot"));
    return false;
  }
}

auto SnapshotArchiver::VerifyAll(std::string *error) const -> bool {
  try {
    if (error != nullptr) {
      error->clear();
    }
    if (!ValidateOptions(error)) {
      return false;
    }
    std::vector<SnapshotArchiveInfo> generations;
    if (!ListArchived(&generations, error)) {
      return false;
    }
    for (const auto &generation : generations) {
      std::string detail;
      if (!Verify(generation.index, &detail)) {
        SetError(error, detail.empty() ? ChecksumError("archived snap-" + std::to_string(generation.index) +
                                                       " verification failed")
                                       : detail);
        return false;
      }
    }
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError(std::string("unexpected exception while verifying archived snapshots: ") +
                            exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("unexpected non-standard exception while verifying archived snapshots"));
    return false;
  }
}

}  // namespace bustub::replication
