//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// local_object_store.cpp
//
// Identification: src/replication/local_object_store.cpp
//
// Phase 6 S1：`file://` 本地对象存储实现。
//
// 关键不变量（详见 local_object_store.h）：
//   - 所有 key 先过 ValidateObjectKey，路径越界/符号链接逃逸一律拒绝；
//   - 写对象 = 临时文件 → 写满 + fflush + fsync → rename（原子替换）→ fsync 父目录；
//     失败只清理临时文件，旧对象不受影响；
//   - PutFile/GetFile 1 MiB 块流式，CRC32 与仓库 `replication/crc32.h` 同多项式；
//   - 所有公开方法不抛异常：内部异常捕获后转成 `io error:` 错误串。
//
//===----------------------------------------------------------------------===//

#include "replication/local_object_store.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "replication/crc32.h"
#include "replication/file_util.h"

namespace bustub::replication {

namespace {

namespace fs = std::filesystem;

using PublishClock = std::chrono::steady_clock;

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

auto IoError(const char *operation, const std::string &key, const std::string &detail) -> std::string {
  return std::string(kObjectIoPrefix) + "object store local " + operation + " " + key + ": " + detail;
}

auto NotFoundError(const std::string &key) -> std::string {
  return std::string(kObjectNotFoundPrefix) + key;
}

auto DescribeErrno() -> std::string { return std::string(std::strerror(errno)); }

auto ProcessId() -> unsigned long {
#if defined(_WIN32)
  return static_cast<unsigned long>(::_getpid());
#else
  return static_cast<unsigned long>(::getpid());
#endif
}

auto ToPathString(const fs::path &path) -> std::string { return path.generic_string(); }

auto LowerString(std::string text) -> std::string {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](char value) { return static_cast<char>(std::tolower(static_cast<unsigned char>(value))); });
  return text;
}

auto NormalizedForCompare(const fs::path &path) -> std::string {
  auto text = ToPathString(path.lexically_normal());
#if defined(_WIN32)
  return LowerString(std::move(text));
#else
  return text;
#endif
}

/** child == base 或 child 在 base 之下（都应是 canonical/absolute 路径）。 */
auto IsPathWithin(const fs::path &child, const fs::path &base) -> bool {
  const auto child_text = NormalizedForCompare(child);
  const auto base_text = NormalizedForCompare(base);
  if (child_text == base_text) {
    return true;
  }
  auto base_with_separator = base_text;
  if (base_with_separator.empty() || base_with_separator.back() != '/') {
    base_with_separator.push_back('/');
  }
  return child_text.rfind(base_with_separator, 0) == 0;
}

/**
 * 从 base 到 target 的每一级（含 target）若已存在且是符号链接，直接拒绝。
 * target 必须是 base 的后代（调用方先做 IsPathWithin 检查）。
 */
auto EnsureNoSymlinkComponents(const fs::path &base, const fs::path &target, const char *operation,
                               const std::string &key, std::string *error) -> bool {
  const auto relative = target.lexically_relative(base);
  fs::path probe = base;
  std::error_code stat_error;
  for (const auto &part : relative) {
    if (part == "." || part == "..") {
      continue;
    }
    probe /= part;
    const auto status = fs::symlink_status(probe, stat_error);
    if (stat_error) {
      if (stat_error == std::errc::no_such_file_or_directory) {
        return true;  // 后面还不存在，不会有符号链接
      }
      SetError(error, IoError(operation, key,"cannot stat path component '" + ToPathString(probe) + "': " + stat_error.message()));
      return false;
    }
    if (fs::is_symlink(status)) {
      SetError(error, IoError(operation, key,"refusing to follow symbolic link '" + ToPathString(probe) + "'"));
      return false;
    }
    if (!fs::exists(status)) {
      return true;  // 从这一级开始不存在
    }
  }
  return true;
}

auto FileTimeToEpochMs(const fs::path &path) -> std::int64_t {
  using FileClock = fs::file_time_type::clock;
  std::error_code error;
  const auto file_time = fs::last_write_time(path, error);
  if (error) {
    return 0;
  }
  // C++17 没有 clock_cast：用"现在"的 sys/file 时钟差把 file_time 折算到 Unix epoch。
  static const auto system_minus_file_epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch() - FileClock::now().time_since_epoch());
  const auto file_ms = std::chrono::duration_cast<std::chrono::milliseconds>(file_time.time_since_epoch());
  return static_cast<std::int64_t>((file_ms + system_minus_file_epoch).count());
}

void RemoveFileQuietly(const std::string &path) {
  std::error_code ignored;
  fs::remove(fs::path(path), ignored);
}

/**
 * CRC32 增量累加器：多项式/初值/异或与 `replication/crc32.h` 的 Crc32 完全一致，
 * 只是允许按 1 MiB 块喂数据（PutFile/GetFile 的流式路径不能把整份内容读进内存）。
 */
class Crc32Accumulator {
 public:
  void Update(const char *data, std::size_t length) {
    for (std::size_t i = 0; i < length; ++i) {
      state_ ^= static_cast<std::uint8_t>(data[i]);
      for (int bit = 0; bit < 8; ++bit) {
        const auto mask = static_cast<std::uint32_t>(-(static_cast<std::int32_t>(state_ & 1U)));
        state_ = (state_ >> 1U) ^ (0xEDB88320U & mask);
      }
    }
  }

  auto Value() const -> std::uint32_t { return ~state_; }

 private:
  std::uint32_t state_{0xFFFFFFFFU};
};

/** 1 MiB 块流式复制 + 增量 CRC；成功时回填 info。 */
auto CopyStreamWithCrc(std::FILE *source, std::FILE *destination, ObjectFileInfo *info, std::string *detail) -> bool {
  std::vector<char> buffer(LocalObjectStore::kStreamChunkBytes);
  Crc32Accumulator crc;
  std::uint64_t bytes = 0;
  while (true) {
    const auto read = std::fread(buffer.data(), 1, buffer.size(), source);
    if (read > 0) {
      crc.Update(buffer.data(), read);
      bytes += read;
      if (std::fwrite(buffer.data(), 1, read, destination) != read) {
        *detail = "write failed";
        return false;
      }
    }
    if (read < buffer.size()) {
      if (std::ferror(source) != 0) {
        *detail = "read failed";
        return false;
      }
      break;
    }
  }
  if (info != nullptr) {
    info->bytes = bytes;
    info->crc32 = crc.Value();
  }
  return true;
}

/** 写 staging 文件并 fsync；detail 在失败时给出原因。 */
auto WriteStagedFile(const std::string &path, const void *data, std::size_t size, std::string *detail) -> bool {
  std::FILE *file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    *detail = "cannot create staged file: " + DescribeErrno();
    return false;
  }
  bool ok = size == 0 || std::fwrite(data, 1, size, file) == size;
  if (!ok) {
    *detail = "writing staged file failed";
  }
  ok = ok && std::fflush(file) == 0;
  ok = ok && file::SyncFile(file);
  const bool closed = std::fclose(file) == 0;
  if (!ok || !closed) {
    if (ok) {
      *detail = "closing staged file failed";
    } else if (detail->empty()) {
      *detail = "syncing staged file failed";
    }
    return false;
  }
  return true;
}

/** List 前缀：空 = 全命名空间；`dir/` 形式 = 目录语义；其余 = key 字符串前缀。 */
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

}  // namespace

LocalObjectStore::LocalObjectStore(std::string root, std::string normalized_uri)
    : root_(std::move(root)), uri_(std::move(normalized_uri)) {
  if (uri_.empty() && !root_.empty()) {
    uri_ = root_.front() == '/' ? "file://" + root_ : "file:///" + root_;
  }
}

auto LocalObjectStore::ResolvePath(const std::string &key, const char *operation, std::string *error) const
    -> std::string {
  std::string normalized_key;
  if (!ValidateObjectKey(key, &normalized_key, error)) {
    return {};
  }
  std::error_code path_error;
  const fs::path canonical_root = fs::weakly_canonical(fs::path(root_), path_error);
  if (path_error) {
    SetError(error, IoError(operation, key, "cannot canonicalize root: " + path_error.message()));
    return {};
  }
  const fs::path full = canonical_root / fs::path(normalized_key);
  const fs::path parent = full.parent_path();
  if (!IsPathWithin(parent, canonical_root)) {
    SetError(error, IoError(operation, key, "path escapes object store root"));
    return {};
  }
  if (!EnsureNoSymlinkComponents(canonical_root, parent, operation, key, error)) {
    return {};
  }
  const fs::path canonical_parent = fs::weakly_canonical(parent, path_error);
  if (path_error) {
    SetError(error, IoError(operation, key, "cannot canonicalize parent directory: " + path_error.message()));
    return {};
  }
  if (!IsPathWithin(canonical_parent, canonical_root)) {
    SetError(error, IoError(operation, key, "path escapes object store root"));
    return {};
  }
  return ToPathString(canonical_parent / full.filename());
}

auto LocalObjectStore::ResolveExistingFile(const std::string &key, const char *operation, std::string *error) const
    -> std::string {
  const auto path = ResolvePath(key, operation, error);
  if (path.empty()) {
    return {};
  }
  std::error_code status_error;
  const auto status = fs::symlink_status(fs::path(path), status_error);
  if (status_error) {
    if (status_error == std::errc::no_such_file_or_directory) {
      SetError(error, NotFoundError(key));
      return {};
    }
    SetError(error, IoError(operation, key, "cannot stat object: " + status_error.message()));
    return {};
  }
  if (!fs::exists(status)) {
    SetError(error, NotFoundError(key));
    return {};
  }
  if (fs::is_symlink(status)) {
    SetError(error, IoError(operation, key, "refusing to follow symbolic link"));
    return {};
  }
  if (!fs::is_regular_file(status)) {
    SetError(error, IoError(operation, key, "object path is not a regular file"));
    return {};
  }
  return path;
}

auto LocalObjectStore::AllocateStagingPath(const char *operation, const std::string &key, std::string *error) const
    -> std::string {
  static std::atomic<std::uint64_t> sequence{0};
  std::error_code path_error;
  const fs::path staging_dir = fs::path(root_) / kInternalDirectoryName / "tmp";
  fs::create_directories(staging_dir, path_error);
  if (path_error) {
    SetError(error, IoError(operation, key, "cannot create staging directory: " + path_error.message()));
    return {};
  }
  const auto staging_status = fs::symlink_status(staging_dir, path_error);
  if (path_error || fs::is_symlink(staging_status) || !fs::is_directory(staging_status)) {
    SetError(error, IoError(operation, key, "staging path is not a plain directory"));
    return {};
  }
  const auto canonical_root = fs::weakly_canonical(fs::path(root_), path_error);
  if (path_error) {
    SetError(error, IoError(operation, key, "cannot canonicalize root: " + path_error.message()));
    return {};
  }
  const auto canonical_staging = fs::weakly_canonical(staging_dir, path_error);
  if (path_error || !IsPathWithin(canonical_staging, canonical_root)) {
    SetError(error, IoError(operation, key, "staging directory escapes object store root"));
    return {};
  }
  const auto unique = sequence.fetch_add(1, std::memory_order_relaxed);
  const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(PublishClock::now().time_since_epoch()).count();
  const auto name = std::to_string(ProcessId()) + "-" + std::to_string(unique) + "-" + std::to_string(nanos) + ".tmp";
  return ToPathString(staging_dir / name);
}

auto LocalObjectStore::EnsureParentDirectory(const std::string &target, const char *operation, const std::string &key,
                                             std::string *error) const -> bool {
  std::error_code path_error;
  const fs::path parent = fs::path(target).parent_path();
  fs::create_directories(parent, path_error);
  if (path_error) {
    SetError(error, IoError(operation, key, "cannot create parent directory: " + path_error.message()));
    return false;
  }
  const auto canonical_root = fs::weakly_canonical(fs::path(root_), path_error);
  if (path_error) {
    SetError(error, IoError(operation, key, "cannot canonicalize root: " + path_error.message()));
    return false;
  }
  const auto canonical_parent = fs::weakly_canonical(parent, path_error);
  if (path_error) {
    SetError(error, IoError(operation, key, "cannot canonicalize parent directory: " + path_error.message()));
    return false;
  }
  if (!IsPathWithin(canonical_parent, canonical_root)) {
    SetError(error, IoError(operation, key, "path escapes object store root"));
    return false;
  }
  return EnsureNoSymlinkComponents(canonical_root, canonical_parent, operation, key, error);
}

auto LocalObjectStore::Publish(const std::string &staging, const std::string &target, const char *operation,
                               const std::string &key, std::string *error) const -> bool {
#if defined(_WIN32)
  // Windows 上 rename 不能覆盖已存在目标，且可能被杀毒/索引短暂占用（sharing violation）。
  // MoveFileExW(REPLACE_EXISTING|WRITE_THROUGH) 等价于 POSIX rename 的原子替换；
  // 失败重试 3×10ms。这里**不做** remove+rename 兜底：宁可失败也不破坏旧对象的原子性。
  constexpr int kPublishAttempts = 4;
  const std::wstring from = fs::path(staging).wstring();
  const std::wstring to = fs::path(target).wstring();
  DWORD last_error = 0;
  for (int attempt = 0; attempt < kPublishAttempts; ++attempt) {
    if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      return true;
    }
    last_error = ::GetLastError();
    if (attempt + 1 < kPublishAttempts) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  SetError(error, IoError(operation, key,
                          "publish failed: MoveFileExW error " + std::to_string(static_cast<unsigned long>(last_error))));
  return false;
#else
  std::error_code rename_error;
  fs::rename(fs::path(staging), fs::path(target), rename_error);
  if (rename_error) {
    SetError(error, IoError(operation, key, "publish failed: " + rename_error.message()));
    return false;
  }
  file::SyncParentDirectory(target);
  return true;
#endif
}

auto LocalObjectStore::Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool {
  try {
    if (data == nullptr && size != 0) {
      SetError(error, IoError("put", key, "data pointer is null while size != 0"));
      return false;
    }
    const auto target = ResolvePath(key, "put", error);
    if (target.empty()) {
      return false;
    }
    const auto staging = AllocateStagingPath("put", key, error);
    if (staging.empty()) {
      return false;
    }
    std::string detail;
    if (!WriteStagedFile(staging, data, size, &detail)) {
      RemoveFileQuietly(staging);
      SetError(error, IoError("put", key, detail));
      return false;
    }
    if (!EnsureParentDirectory(target, "put", key, error)) {
      RemoveFileQuietly(staging);
      return false;
    }
    if (!Publish(staging, target, "put", key, error)) {
      RemoveFileQuietly(staging);
      return false;
    }
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError("put", key, std::string("unexpected exception: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("put", key, "unexpected non-standard exception"));
    return false;
  }
}

auto LocalObjectStore::PutFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
                               std::string *error) -> bool {
  try {
    if (local_path.empty()) {
      SetError(error, IoError("putfile", key, "source path is empty"));
      return false;
    }
    const auto target = ResolvePath(key, "putfile", error);
    if (target.empty()) {
      return false;
    }
    std::FILE *source = std::fopen(local_path.c_str(), "rb");
    if (source == nullptr) {
      SetError(error, IoError("putfile", key, "cannot open source file '" + local_path + "': " + DescribeErrno()));
      return false;
    }
    const auto staging = AllocateStagingPath("putfile", key, error);
    if (staging.empty()) {
      std::fclose(source);
      return false;
    }
    std::FILE *destination = std::fopen(staging.c_str(), "wb");
    if (destination == nullptr) {
      const auto detail = "cannot create staged file: " + DescribeErrno();
      std::fclose(source);
      SetError(error, IoError("putfile", key, detail));
      return false;
    }
    ObjectFileInfo copied;
    std::string detail;
    bool ok = CopyStreamWithCrc(source, destination, &copied, &detail);
    if (ok) {
      ok = std::fflush(destination) == 0 && file::SyncFile(destination);
      if (!ok) {
        detail = "syncing staged file failed";
      }
    }
    const bool source_closed = std::fclose(source) == 0;
    (void)source_closed;
    const bool destination_closed = std::fclose(destination) == 0;
    if (!ok || !destination_closed) {
      RemoveFileQuietly(staging);
      SetError(error, IoError("putfile", key, detail.empty() ? "closing staged file failed" : detail));
      return false;
    }
    if (!EnsureParentDirectory(target, "putfile", key, error)) {
      RemoveFileQuietly(staging);
      return false;
    }
    if (!Publish(staging, target, "putfile", key, error)) {
      RemoveFileQuietly(staging);
      return false;
    }
    if (info != nullptr) {
      *info = copied;
    }
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError("putfile", key, std::string("unexpected exception: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("putfile", key, "unexpected non-standard exception"));
    return false;
  }
}

auto LocalObjectStore::Get(const std::string &key, std::string *data, std::string *error) const -> bool {
  try {
    if (data == nullptr) {
      SetError(error, IoError("get", key, "data output must not be null"));
      return false;
    }
    data->clear();
    const auto source = ResolveExistingFile(key, "get", error);
    if (source.empty()) {
      return false;
    }
    std::error_code size_error;
    const auto size = fs::file_size(fs::path(source), size_error);
    if (size_error) {
      SetError(error, IoError("get", key, "cannot stat object size: " + size_error.message()));
      return false;
    }
    if (size > kMaxGetBytes) {
      SetError(error, IoError("get", key, "object is larger than the 256 MiB Get limit"));
      return false;
    }
    std::FILE *input = std::fopen(source.c_str(), "rb");
    if (input == nullptr) {
      SetError(error, IoError("get", key, "cannot open object: " + DescribeErrno()));
      return false;
    }
    data->resize(size);
    const bool read_ok = size == 0 || std::fread(data->data(), 1, size, input) == size;
    const bool closed = std::fclose(input) == 0;
    if (!read_ok || !closed) {
      data->clear();
      SetError(error, IoError("get", key, "short read or close failure"));
      return false;
    }
    return true;
  } catch (const std::exception &exception) {
    if (data != nullptr) {
      data->clear();
    }
    SetError(error, IoError("get", key, std::string("unexpected exception: ") + exception.what()));
    return false;
  } catch (...) {
    if (data != nullptr) {
      data->clear();
    }
    SetError(error, IoError("get", key, "unexpected non-standard exception"));
    return false;
  }
}

auto LocalObjectStore::GetFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
                               std::string *error) const -> bool {
  try {
    if (local_path.empty()) {
      SetError(error, IoError("getfile", key, "destination path is empty"));
      return false;
    }
    const auto source = ResolveExistingFile(key, "getfile", error);
    if (source.empty()) {
      return false;
    }
    const std::string part_path = local_path + ".part";
    std::FILE *input = std::fopen(source.c_str(), "rb");
    if (input == nullptr) {
      SetError(error, IoError("getfile", key, "cannot open object: " + DescribeErrno()));
      return false;
    }
    std::FILE *output = std::fopen(part_path.c_str(), "wb");
    if (output == nullptr) {
      const auto detail = "cannot create destination part file: " + DescribeErrno();
      std::fclose(input);
      SetError(error, IoError("getfile", key, detail));
      return false;
    }
    ObjectFileInfo copied;
    std::string detail;
    bool ok = CopyStreamWithCrc(input, output, &copied, &detail);
    if (ok) {
      ok = std::fflush(output) == 0 && file::SyncFile(output);
      if (!ok) {
        detail = "syncing destination part file failed";
      }
    }
    const bool input_closed = std::fclose(input) == 0;
    (void)input_closed;
    const bool output_closed = std::fclose(output) == 0;
    if (!ok || !output_closed) {
      RemoveFileQuietly(part_path);
      SetError(error, IoError("getfile", key, detail.empty() ? "closing destination part file failed" : detail));
      return false;
    }
    if (!Publish(part_path, local_path, "getfile", key, error)) {
      RemoveFileQuietly(part_path);
      return false;
    }
    if (info != nullptr) {
      *info = copied;
    }
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError("getfile", key, std::string("unexpected exception: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("getfile", key, "unexpected non-standard exception"));
    return false;
  }
}

auto LocalObjectStore::Exists(const std::string &key, bool *exists, std::string *error) const -> bool {
  try {
    if (exists == nullptr) {
      SetError(error, IoError("exists", key, "exists output must not be null"));
      return false;
    }
    *exists = false;
    const auto path = ResolvePath(key, "exists", error);
    if (path.empty()) {
      return false;
    }
    std::error_code status_error;
    const auto status = fs::symlink_status(fs::path(path), status_error);
    if (status_error) {
      if (status_error == std::errc::no_such_file_or_directory) {
        return true;  // 不存在：查询成功，*exists=false
      }
      SetError(error, IoError("exists", key, "cannot stat object: " + status_error.message()));
      return false;
    }
    if (!fs::exists(status)) {
      return true;
    }
    if (fs::is_symlink(status)) {
      SetError(error, IoError("exists", key, "refusing to follow symbolic link"));
      return false;
    }
    // 目录/其他类型不是对象：查询成功，但 *exists=false（不存在歧义）。
    *exists = fs::is_regular_file(status);
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError("exists", key, std::string("unexpected exception: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("exists", key, "unexpected non-standard exception"));
    return false;
  }
}

auto LocalObjectStore::List(const std::string &prefix, std::vector<ObjectInfo> *objects, std::string *error) const
    -> bool {
  try {
    if (objects == nullptr) {
      SetError(error, IoError("list", prefix, "objects output must not be null"));
      return false;
    }
    objects->clear();
    std::string match_prefix;
    if (!NormalizeListPrefix(prefix, &match_prefix, error)) {
      return false;
    }
    std::error_code path_error;
    const fs::path canonical_root = fs::weakly_canonical(fs::path(root_), path_error);
    if (path_error) {
      SetError(error, IoError("list", prefix, "cannot canonicalize root: " + path_error.message()));
      return false;
    }
    const auto root_status = fs::symlink_status(canonical_root, path_error);
    if (path_error) {
      if (path_error == std::errc::no_such_file_or_directory) {
        return true;  // 根/前缀还不存在 = 空列表 + true
      }
      SetError(error, IoError("list", prefix, "cannot stat root: " + path_error.message()));
      return false;
    }
    if (!fs::exists(root_status)) {
      return true;  // 前缀不存在 = 空列表 + true
    }
    if (!fs::is_directory(root_status)) {
      SetError(error, IoError("list", prefix, "object store root is not a directory"));
      return false;
    }

    std::vector<ObjectInfo> found;
    std::error_code iterate_error;
    for (fs::recursive_directory_iterator iterator(canonical_root, fs::directory_options::skip_permission_denied,
                                                   path_error),
         end;
         iterator != end; iterator.increment(iterate_error)) {
      if (path_error) {
        break;
      }
      if (iterate_error) {
        break;
      }
      const auto &entry = *iterator;
      std::error_code entry_error;
      const auto status = entry.symlink_status(entry_error);
      if (entry_error) {
        SetError(error, IoError("list", prefix, "cannot stat '" + ToPathString(entry.path()) + "': " +
                                                   entry_error.message()));
        return false;
      }
      if (fs::is_symlink(status)) {
        iterator.disable_recursion_pending();
        continue;
      }
      if (fs::is_directory(status)) {
        if (entry.path().parent_path() == canonical_root && entry.path().filename() == kInternalDirectoryName) {
          iterator.disable_recursion_pending();
        }
        continue;
      }
      if (!fs::is_regular_file(status)) {
        continue;
      }
      const auto key = ToPathString(entry.path().lexically_relative(canonical_root));
      if (!match_prefix.empty() && key.compare(0, match_prefix.size(), match_prefix) != 0) {
        continue;
      }
      ObjectInfo item;
      item.key = key;
      std::error_code size_error;
      item.size = static_cast<std::uint64_t>(fs::file_size(entry.path(), size_error));
      item.mtime_ms = FileTimeToEpochMs(entry.path());
      found.push_back(std::move(item));
    }
    if (path_error) {
      SetError(error, IoError("list", prefix, "cannot traverse root: " + path_error.message()));
      return false;
    }
    if (iterate_error) {
      SetError(error, IoError("list", prefix, "cannot traverse root: " + iterate_error.message()));
      return false;
    }
    std::sort(found.begin(), found.end(), [](const ObjectInfo &left, const ObjectInfo &right) {
      return left.key < right.key;
    });
    *objects = std::move(found);
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError("list", prefix, std::string("unexpected exception: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("list", prefix, "unexpected non-standard exception"));
    return false;
  }
}

auto LocalObjectStore::Delete(const std::string &key, std::string *error) -> bool {
  try {
    const auto path = ResolvePath(key, "delete", error);
    if (path.empty()) {
      return false;
    }
    std::error_code status_error;
    const auto status = fs::symlink_status(fs::path(path), status_error);
    if (status_error) {
      if (status_error == std::errc::no_such_file_or_directory) {
        return true;  // 幂等：不存在也算成功
      }
      SetError(error, IoError("delete", key, "cannot stat object: " + status_error.message()));
      return false;
    }
    if (!fs::exists(status)) {
      return true;  // 幂等：不存在也算成功
    }
    if (fs::is_symlink(status)) {
      SetError(error, IoError("delete", key, "refusing to follow symbolic link"));
      return false;
    }
    if (fs::is_directory(status)) {
      SetError(error, IoError("delete", key, "object key is a directory"));
      return false;
    }
    std::error_code remove_error;
    fs::remove(fs::path(path), remove_error);
    if (remove_error) {
      if (remove_error == std::errc::no_such_file_or_directory) {
        return true;
      }
      SetError(error, IoError("delete", key, "cannot remove object: " + remove_error.message()));
      return false;
    }
    file::SyncParentDirectory(path);
    return true;
  } catch (const std::exception &exception) {
    SetError(error, IoError("delete", key, std::string("unexpected exception: ") + exception.what()));
    return false;
  } catch (...) {
    SetError(error, IoError("delete", key, "unexpected non-standard exception"));
    return false;
  }
}

auto LocalObjectStore::GetFileVerified(const std::string &key, const std::string &local_path,
                                       const ObjectFileInfo &expected, ObjectFileInfo *info,
                                       std::string *error) const -> bool {
  ObjectFileInfo actual;
  if (!GetFile(key, local_path, &actual, error)) {
    return false;
  }
  if (!VerifyObjectFileInfo(actual, expected, error)) {
    return false;
  }
  if (info != nullptr) {
    *info = actual;
  }
  return true;
}

}  // namespace bustub::replication
