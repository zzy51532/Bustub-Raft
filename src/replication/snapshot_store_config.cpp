//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_store_config.cpp
//
// Identification: src/replication/snapshot_store_config.cpp
//
// M1: config-carrying snapshot generations (MANIFEST version=3 + CONFIG file).
// Legacy Save/SaveFromFile/SaveFromFile remain in snapshot_store.cpp and keep
// writing MANIFEST version=2 bytes unchanged.
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "replication/crc32.h"
#include "replication/file_util.h"
#include "replication/membership.h"
#include "replication/snapshot_store.h"

namespace bustub::replication {

namespace {

constexpr int kManifestVersionWithConfig = 3;

using file::FileSize;
using file::SyncDirectory;
using file::WriteFileSynced;

auto HexCrc(uint32_t crc) -> std::string {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "%08x", crc);
  return {buffer};
}

void RemoveTree(const std::string &path) {
  std::error_code ignored;
  std::filesystem::remove_all(path, ignored);
}

/** Stream-copy `source` to `destination`, fsync it and return its size + CRC32. */
auto CopyFileSynced(const std::string &source, const std::string &destination, std::uint64_t *size, std::uint32_t *crc,
                    std::string *error) -> bool {
  std::ifstream input(source, std::ios::binary | std::ios::ate);
  if (!input) {
    *error = "cannot open state file";
    return false;
  }
  const auto total = static_cast<std::uint64_t>(input.tellg());
  input.seekg(0);
  std::ofstream output(destination, std::ios::binary | std::ios::trunc);
  if (!output) {
    *error = "cannot write state.bin";
    return false;
  }
  std::uint32_t running = Crc32Init();
  std::vector<char> buffer(1U << 20U);
  std::uint64_t copied = 0;
  while (copied < total) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), total - copied));
    input.read(buffer.data(), static_cast<std::streamsize>(want));
    if (input.gcount() != static_cast<std::streamsize>(want)) {
      *error = "cannot read state file";
      return false;
    }
    running = Crc32Update(running, buffer.data(), want);
    output.write(buffer.data(), static_cast<std::streamsize>(want));
    copied += want;
  }
  output.flush();
  if (!output) {
    *error = "cannot write state.bin";
    return false;
  }
  output.close();
  std::FILE *file = std::fopen(destination.c_str(), "r+b");
  const bool synced = file != nullptr && file::SyncFile(file);
  if (file != nullptr) {
    std::fclose(file);
  }
  if (!synced) {
    *error = "cannot fsync state.bin";
    return false;
  }
  *size = total;
  *crc = Crc32Final(running);
  return true;
}

auto WriteManifestWithConfig(const std::string &path, int last_index, int last_term, std::uint64_t state_bytes,
                             std::uint32_t state_crc, std::uint64_t config_bytes, std::uint32_t config_crc) -> bool {
  std::string text = "version=" + std::to_string(kManifestVersionWithConfig) + "\n";
  text += "last_index=" + std::to_string(last_index) + "\n";
  text += "last_term=" + std::to_string(last_term) + "\n";
  text += "state_bytes=" + std::to_string(state_bytes) + "\n";
  text += "state_crc=" + HexCrc(state_crc) + "\n";
  text += "config_bytes=" + std::to_string(config_bytes) + "\n";
  text += "config_crc=" + HexCrc(config_crc) + "\n";
  return WriteFileSynced(path, text.data(), text.size());
}

auto PrepareTmpDir(const SnapshotStore &store, const std::string &dir, int last_index, std::string *tmp_path,
                   std::string *error) -> bool {
  (void)store;
  std::error_code fs_error;
  std::filesystem::create_directories(dir, fs_error);
  if (fs_error) {
    *error = "cannot create snapshot dir: " + dir;
    return false;
  }
  *tmp_path = (std::filesystem::path(dir) / ("snap-" + std::to_string(last_index) + ".tmp")).string();
  RemoveTree(*tmp_path);
  std::filesystem::create_directories(*tmp_path, fs_error);
  if (fs_error) {
    *error = "cannot create tmp snapshot dir";
    return false;
  }
  return true;
}

}  // namespace

auto SnapshotStore::ReadConfigBytes(const Generation &generation, std::uint64_t config_bytes, std::uint32_t config_crc,
                                    std::vector<char> *bytes, std::string *error) const -> bool {
  const auto path = (std::filesystem::path(generation.path) / "CONFIG").string();
  if (FileSize(path) != config_bytes) {
    if (error != nullptr) {
      *error = "CONFIG size does not match MANIFEST";
    }
    return false;
  }
  std::vector<char> buffer(static_cast<std::size_t>(config_bytes));
  std::FILE *file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot open CONFIG";
    }
    return false;
  }
  const auto read_bytes = std::fread(buffer.data(), 1, buffer.size(), file);
  std::fclose(file);
  if (read_bytes != buffer.size()) {
    if (error != nullptr) {
      *error = "short read on CONFIG";
    }
    return false;
  }
  if (Crc32(buffer.data(), buffer.size()) != config_crc) {
    if (error != nullptr) {
      *error = "CONFIG crc mismatch";
    }
    return false;
  }
  MembershipConfig config;
  std::string decode_error;
  if (!DecodeMembershipConfig(std::string(buffer.data(), buffer.size()), &config, &decode_error)) {
    if (error != nullptr) {
      *error = "invalid CONFIG: " + decode_error;
    }
    return false;
  }
  if (config.index > generation.index) {
    if (error != nullptr) {
      *error = "CONFIG index is newer than snapshot last_index";
    }
    return false;
  }
  if (bytes != nullptr) {
    bytes->swap(buffer);
  }
  return true;
}

auto SnapshotStore::ValidateConfigBlob(const Generation &generation, std::uint64_t config_bytes,
                                       std::uint32_t config_crc, std::string *error) const -> bool {
  return ReadConfigBytes(generation, config_bytes, config_crc, nullptr, error);
}

auto SnapshotStore::SaveWithConfig(int last_index, int last_term, const std::vector<char> &state,
                                   const std::vector<char> &config, std::string *error) -> bool {
  if (last_index <= 0 || config.empty()) {
    if (error != nullptr) {
      *error = last_index <= 0 ? "snapshot index must be positive" : "snapshot config must not be empty";
    }
    return false;
  }
  std::scoped_lock lock(latch_);
  if (fail_saves_ > 0) {
    fail_saves_--;
    if (error != nullptr) {
      *error = "injected snapshot save failure";
    }
    return false;
  }
  std::string tmp_path;
  std::string local_error;
  if (!PrepareTmpDir(*this, dir_, last_index, &tmp_path, &local_error)) {
    if (error != nullptr) {
      *error = local_error;
    }
    return false;
  }
  const auto final_path = (std::filesystem::path(dir_) / ("snap-" + std::to_string(last_index))).string();
  const auto state_path = (std::filesystem::path(tmp_path) / "state.bin").string();
  const auto config_path = (std::filesystem::path(tmp_path) / "CONFIG").string();
  const auto manifest_path = (std::filesystem::path(tmp_path) / "MANIFEST").string();
  const auto state_crc = Crc32(state.data(), state.size());
  const auto config_crc = Crc32(config.data(), config.size());
  if (!WriteFileSynced(state_path, state.data(), state.size())) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write state.bin";
    }
    return false;
  }
  NotifyTestStage(SnapshotStoreTestStage::kStateWritten);
  if (!WriteFileSynced(config_path, config.data(), config.size())) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write CONFIG";
    }
    return false;
  }
  if (!WriteManifestWithConfig(manifest_path, last_index, last_term, state.size(), state_crc, config.size(),
                               config_crc)) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write MANIFEST";
    }
    return false;
  }
  SyncDirectory(tmp_path);
  NotifyTestStage(SnapshotStoreTestStage::kManifestWritten);
  if (!PublishLocked(tmp_path, final_path, error)) {
    DiscardPath(tmp_path);
    return false;
  }
  NotifyTestStage(SnapshotStoreTestStage::kPublished);
  CleanupOlderThan(Scan());
  return true;
}

auto SnapshotStore::SaveFromFileWithConfig(int last_index, int last_term, const std::string &state_path,
                                           const std::vector<char> &config, std::string *error) -> bool {
  if (last_index <= 0 || config.empty()) {
    if (error != nullptr) {
      *error = last_index <= 0 ? "snapshot index must be positive" : "snapshot config must not be empty";
    }
    return false;
  }
  std::scoped_lock lock(latch_);
  if (fail_saves_ > 0) {
    fail_saves_--;
    if (error != nullptr) {
      *error = "injected snapshot save failure";
    }
    return false;
  }
  std::string tmp_path;
  std::string local_error;
  if (!PrepareTmpDir(*this, dir_, last_index, &tmp_path, &local_error)) {
    if (error != nullptr) {
      *error = local_error;
    }
    return false;
  }
  const auto final_path = (std::filesystem::path(dir_) / ("snap-" + std::to_string(last_index))).string();
  const auto state_out = (std::filesystem::path(tmp_path) / "state.bin").string();
  const auto config_path = (std::filesystem::path(tmp_path) / "CONFIG").string();
  const auto manifest_path = (std::filesystem::path(tmp_path) / "MANIFEST").string();
  std::uint64_t state_size = 0;
  std::uint32_t state_crc = 0;
  if (!CopyFileSynced(state_path, state_out, &state_size, &state_crc, &local_error)) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = local_error;
    }
    return false;
  }
  NotifyTestStage(SnapshotStoreTestStage::kStateWritten);
  if (!WriteFileSynced(config_path, config.data(), config.size())) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write CONFIG";
    }
    return false;
  }
  const auto config_crc = Crc32(config.data(), config.size());
  if (!WriteManifestWithConfig(manifest_path, last_index, last_term, state_size, state_crc, config.size(),
                               config_crc)) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write MANIFEST";
    }
    return false;
  }
  SyncDirectory(tmp_path);
  NotifyTestStage(SnapshotStoreTestStage::kManifestWritten);
  if (!PublishLocked(tmp_path, final_path, error)) {
    DiscardPath(tmp_path);
    return false;
  }
  NotifyTestStage(SnapshotStoreTestStage::kPublished);
  CleanupOlderThan(Scan());
  return true;
}

auto SnapshotStore::LoadWithConfig(int *last_index, int *last_term, std::vector<char> *state, std::vector<char> *config,
                                   bool *has_config, std::string *error) -> bool {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  if (generations.empty()) {
    if (error != nullptr) {
      *error = "no snapshot generation in " + dir_;
    }
    return false;
  }
  if (config != nullptr) {
    config->clear();
  }
  return ReadGeneration(generations.back(), last_index, last_term, state, config, has_config, error);
}

auto SnapshotStore::LatestConfig(std::string *config_path, std::uint64_t *config_bytes, std::uint32_t *config_crc,
                                 std::string *error) const -> bool {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  if (generations.empty()) {
    if (error != nullptr) {
      *error = "no snapshot generation";
    }
    return false;
  }
  const auto &generation = generations.back();
  int index = 0;
  int term = 0;
  int version = 0;
  std::uint64_t state_bytes = 0;
  std::uint32_t state_crc = 0;
  std::uint64_t config_size = 0;
  std::uint32_t config_checksum = 0;
  if (!ParseManifest(generation, &index, &term, &state_bytes, &state_crc, &version, &config_size, &config_checksum,
                     error)) {
    return false;
  }
  if (version != kManifestVersionWithConfig) {
    if (error != nullptr) {
      *error = "snapshot generation has no CONFIG (legacy manifest version=" + std::to_string(version) + ")";
    }
    return false;
  }
  if (!ValidateConfigBlob(generation, config_size, config_checksum, error)) {
    return false;
  }
  if (config_path != nullptr) {
    *config_path = (std::filesystem::path(generation.path) / "CONFIG").string();
  }
  if (config_bytes != nullptr) {
    *config_bytes = config_size;
  }
  if (config_crc != nullptr) {
    *config_crc = config_checksum;
  }
  return true;
}

}  // namespace bustub::replication
