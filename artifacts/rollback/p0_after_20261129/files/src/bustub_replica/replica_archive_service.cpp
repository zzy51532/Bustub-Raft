//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_archive_service.cpp
//
// Identification: src/bustub_replica/replica_archive_service.cpp
//
// Phase 6 S5：归档服务实现（详见头文件注释）。全部数据面操作都是只读：
// 只扫描本地目录、只通过 ObjectStore 读写远端对象。
//
//===----------------------------------------------------------------------===//

#include "bustub_replica/replica_archive_service.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace bustub::replica {

namespace {

namespace fs = std::filesystem;

void SetError(std::string *error, const std::string &message) {
  if (error != nullptr) {
    *error = message;
  }
}

/** `<prefix>/<suffix>`；prefix 空时只返回 suffix（suffix 自身是合法 key）。 */
auto JoinKey(const std::string &prefix, const std::string &suffix) -> std::string {
  return prefix.empty() ? suffix : prefix + "/" + suffix;
}

/**
 * `snap-<index>` 目录名解析（index > 0，无前导 0；与 SnapshotStore 的命名逐字一致）。
 * 不像 SnapshotStore 那样做宽松解析：不符合命名的目录直接忽略（不是一代快照）。
 */
auto ParseGenerationDirectoryName(const std::string &name, int *index) -> bool {
  constexpr std::size_t kPrefixBytes = 5;  // strlen("snap-")
  if (name.size() <= kPrefixBytes || name.compare(0, kPrefixBytes, "snap-") != 0) {
    return false;
  }
  const auto digits = name.substr(kPrefixBytes);
  if (digits.size() > 10) {
    return false;
  }
  if (digits.size() > 1 && digits[0] == '0') {
    return false;
  }
  std::int64_t value = 0;
  for (const char c : digits) {
    if (c < '0' || c > '9') {
      return false;
    }
    value = value * 10 + static_cast<std::int64_t>(c - '0');
  }
  if (value <= 0 || value > 2147483647LL) {
    return false;
  }
  *index = static_cast<int>(value);
  return true;
}

auto IsRegularFile(const fs::path &path) -> bool {
  std::error_code status_error;
  const auto status = fs::symlink_status(path, status_error);
  return !status_error && fs::is_regular_file(status);
}

/**
 * 枚举 SnapshotStore 目录里的"完整代"：`snap-<index>/` 同时存在 `MANIFEST` 与
 * `state.bin` 才算完整（`.tmp`/半截代没有 MANIFEST，自然被跳过）。按 index 升序。
 */
auto ListLocalCompleteGenerations(const std::string &snapshot_dir, std::vector<int> *indices, std::string *error)
    -> bool {
  indices->clear();
  std::error_code status_error;
  const auto status = fs::symlink_status(snapshot_dir, status_error);
  if (status_error == std::errc::no_such_file_or_directory) {
    return true;  // 没有快照目录 = 还没有可归档的代（不是错误）
  }
  if (status_error) {
    SetError(error, "cannot stat snapshot directory '" + snapshot_dir + "': " + status_error.message());
    return false;
  }
  if (!fs::exists(status)) {
    return true;
  }
  if (!fs::is_directory(status)) {
    SetError(error, "snapshot directory is not a directory: '" + snapshot_dir + "'");
    return false;
  }

  std::error_code iterate_error;
  fs::directory_iterator iterator(snapshot_dir, iterate_error);
  if (iterate_error) {
    SetError(error, "cannot read snapshot directory '" + snapshot_dir + "': " + iterate_error.message());
    return false;
  }
  const fs::directory_iterator end;
  while (iterator != end) {
    const auto entry = *iterator;
    int index = 0;
    if (ParseGenerationDirectoryName(entry.path().filename().string(), &index)) {
      const bool complete =
          IsRegularFile(entry.path() / "MANIFEST") && IsRegularFile(entry.path() / "state.bin");
      if (complete) {
        indices->push_back(index);
      }
    }
    iterator.increment(iterate_error);
    if (iterate_error) {
      SetError(error, "cannot read snapshot directory '" + snapshot_dir + "': " + iterate_error.message());
      return false;
    }
  }
  std::sort(indices->begin(), indices->end());
  return true;
}

}  // namespace

ReplicaArchiveService::ReplicaArchiveService(ReplicaArchiveOptions options, replication::ObjectStore *object_store)
    : options_(std::move(options)),
      object_store_(object_store),
      archiver_(options_.snapshot_dir, object_store_,
                replication::SnapshotArchiverOptions{options_.archive_prefix, options_.verify_remote}) {}

auto ReplicaArchiveService::ObjectStoreKind() const -> const char * {
  return object_store_ == nullptr ? "none" : object_store_->Kind();
}

auto ReplicaArchiveService::ArchivedSnapshotPrefix(int index) const -> std::string {
  return archiver_.ArchivedGenerationPrefix(index);
}

auto ReplicaArchiveService::WalKeyPrefix() const -> std::string {
  return JoinKey(options_.archive_prefix, "wal");
}

auto ReplicaArchiveService::NormalizedPrefix(std::string *prefix, std::string *error) const -> bool {
  prefix->clear();
  if (options_.archive_prefix.empty()) {
    return true;
  }
  std::string detail;
  if (!replication::ValidateObjectKey(options_.archive_prefix, prefix, &detail)) {
    SetError(error, "invalid archive_prefix '" + options_.archive_prefix + "': " + detail);
    return false;
  }
  return true;
}

auto ReplicaArchiveService::Validate(std::string *error) const -> bool {
  if (object_store_ == nullptr) {
    SetError(error, "archive service has no object store (object_store_uri is empty)");
    return false;
  }
  std::string prefix;
  return NormalizedPrefix(&prefix, error);
}

auto ReplicaArchiveService::ArchiveSnapshots(std::vector<replication::SnapshotArchiveInfo> *archived,
                                             std::string *error) -> bool {
  if (archived != nullptr) {
    archived->clear();
  }
  if (!Validate(error)) {
    return false;
  }
  if (options_.snapshot_dir.empty()) {
    SetError(error, "snapshot archiving is not configured (snapshot_dir is empty)");
    return false;
  }
  std::vector<int> indices;
  if (!ListLocalCompleteGenerations(options_.snapshot_dir, &indices, error)) {
    return false;
  }
  for (const int index : indices) {
    if (!archiver_.ArchiveGeneration(index, error)) {
      return false;
    }
  }
  if (archived != nullptr && !archiver_.ListArchived(archived, error)) {
    return false;
  }
  return true;
}

auto ReplicaArchiveService::ArchiveWal(std::string *error) -> bool {
  if (!Validate(error)) {
    return false;
  }
  if (options_.wal_archive_dir.empty()) {
    SetError(error, "wal archiving is not configured (archive_dir is empty)");
    return false;
  }
  std::string prefix;
  if (!NormalizedPrefix(&prefix, error)) {
    return false;
  }
  return replication::wal_archive::CopyTo(options_.wal_archive_dir, options_.wal_timeline_path, object_store_,
                                          JoinKey(prefix, "wal"), error);
}

auto ReplicaArchiveService::ArchiveNow(std::string *error) -> bool {
  if (!Validate(error)) {
    return false;
  }
  const bool archive_snapshots = !options_.snapshot_dir.empty();
  const bool archive_wal = !options_.wal_archive_dir.empty();
  if (!archive_snapshots && !archive_wal) {
    SetError(error, "archive service is not configured: both snapshot_dir and archive_dir are empty");
    return false;
  }
  if (archive_snapshots && !ArchiveSnapshots(nullptr, error)) {
    return false;
  }
  if (archive_wal && !ArchiveWal(error)) {
    return false;
  }
  return true;
}

auto ReplicaArchiveService::ListSnapshots(std::vector<replication::SnapshotArchiveInfo> *snapshots,
                                          std::string *error) const -> bool {
  if (snapshots == nullptr) {
    SetError(error, "snapshots output must not be null");
    return false;
  }
  snapshots->clear();
  if (!Validate(error)) {
    return false;
  }
  return archiver_.ListArchived(snapshots, error);
}

auto ReplicaArchiveService::ListWal(replication::wal_archive::Manifest *manifest, bool *manifest_exists,
                                    std::string *error) const -> bool {
  if (manifest == nullptr) {
    SetError(error, "wal manifest output must not be null");
    return false;
  }
  if (manifest_exists != nullptr) {
    *manifest_exists = false;
  }
  if (!Validate(error)) {
    return false;
  }
  std::string prefix;
  if (!NormalizedPrefix(&prefix, error)) {
    return false;
  }
  const std::string manifest_key =
      JoinKey(JoinKey(prefix, "wal"), std::string(replication::wal_archive::kManifestFileName));
  std::string text;
  std::string get_error;
  if (!object_store_->Get(manifest_key, &text, &get_error)) {
    if (replication::IsObjectNotFound(get_error)) {
      return true;  // 远端还没有完整 WAL 归档：空清单不是错误
    }
    SetError(error, get_error);
    return false;
  }
  std::string parse_error;
  if (!replication::wal_archive::ParseManifest(text, manifest, &parse_error)) {
    SetError(error, "remote wal manifest '" + manifest_key + "' is invalid: " + parse_error);
    return false;
  }
  if (manifest_exists != nullptr) {
    *manifest_exists = true;
  }
  return true;
}

auto ReplicaArchiveService::List(ReplicaArchiveInventory *inventory, std::string *error) const -> bool {
  if (inventory == nullptr) {
    SetError(error, "archive inventory output must not be null");
    return false;
  }
  *inventory = ReplicaArchiveInventory{};
  if (!ListSnapshots(&inventory->snapshots, error)) {
    return false;
  }
  return ListWal(&inventory->wal, &inventory->wal_manifest_exists, error);
}

auto ReplicaArchiveService::FetchSnapshot(int index, const std::string &dest_dir, std::string *error) const -> bool {
  if (!Validate(error)) {
    return false;
  }
  return archiver_.FetchGeneration(index, dest_dir, error);
}

auto ReplicaArchiveService::FetchWal(const std::string &dest_dir, std::string *error) const -> bool {
  if (!Validate(error)) {
    return false;
  }
  std::string prefix;
  if (!NormalizedPrefix(&prefix, error)) {
    return false;
  }
  return replication::wal_archive::FetchFrom(object_store_, JoinKey(prefix, "wal"), dest_dir, error);
}

}  // namespace bustub::replica
