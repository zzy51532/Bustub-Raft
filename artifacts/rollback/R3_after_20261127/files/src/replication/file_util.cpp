//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// file_util.cpp
//
// Identification: src/replication/file_util.cpp
//
//===----------------------------------------------------------------------===//

#include "replication/file_util.h"

#include <cstddef>
#include <filesystem>
#include <system_error>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace bustub::replication::file {

auto SyncFile(std::FILE *file) -> bool {
#if defined(_WIN32)
  return _commit(_fileno(file)) == 0;
#else
  return ::fsync(fileno(file)) == 0;
#endif
}

void SyncDirectory(const std::string &dir) {
#if !defined(_WIN32)
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd >= 0) {
    ::fsync(fd);
    ::close(fd);
  }
#else
  (void)dir;
#endif
}

void SyncParentDirectory(const std::string &path) { SyncDirectory(ParentDirectory(path)); }

auto ParentDirectory(const std::string &path) -> std::string {
  const auto slash = path.find_last_of("/\\");
  return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

auto FileSize(const std::string &path) -> std::uint64_t {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  return error ? 0 : static_cast<std::uint64_t>(size);
}

auto TruncateFile(std::FILE *file, std::uint64_t offset) -> bool {
#if defined(_WIN32)
  return _chsize_s(_fileno(file), static_cast<__int64>(offset)) == 0;
#else
  return ::ftruncate(fileno(file), static_cast<off_t>(offset)) == 0;
#endif
}

auto ReadExact(std::FILE *file, char *buffer, std::size_t length) -> bool {
  return length == 0 || std::fread(buffer, 1, length, file) == length;
}

auto WriteExact(std::FILE *file, const char *buffer, std::size_t length) -> bool {
  return length == 0 || std::fwrite(buffer, 1, length, file) == length;
}

auto WriteFileSynced(const std::string &path, const char *data, std::size_t size) -> bool {
  std::FILE *file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const bool written = std::fwrite(data, 1, size, file) == size;
  const bool flushed = written && std::fflush(file) == 0;
  const bool synced = flushed && SyncFile(file);
  std::fclose(file);
  return synced;
}

auto WriteFileAtomic(const std::string &path, const char *data, std::size_t size) -> bool {
  const std::string tmp_path = path + ".tmp";
  std::FILE *file = std::fopen(tmp_path.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const bool written = std::fwrite(data, 1, size, file) == size;
  const bool flushed = written && std::fflush(file) == 0;
  const bool synced = flushed && SyncFile(file);
  std::fclose(file);
  if (!synced) {
    std::error_code ignored;
    std::filesystem::remove(tmp_path, ignored);
    return false;
  }

#if defined(_WIN32)
  if (::MoveFileExA(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
    std::error_code ignored;
    std::filesystem::remove(tmp_path, ignored);
    return false;
  }
#else
  if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
    std::error_code ignored;
    std::filesystem::remove(tmp_path, ignored);
    return false;
  }
#endif
  // rename 之后 fsync 父目录，保证"新文件"这件事本身也落盘。
  SyncParentDirectory(path);
  return true;
}

auto WriteFileAtomic(const std::string &path, const std::string &data) -> bool {
  return WriteFileAtomic(path, data.data(), data.size());
}

}  // namespace bustub::replication::file
