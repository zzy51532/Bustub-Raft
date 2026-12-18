//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_store.cpp
//
// Identification: src/replication/snapshot_store.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/snapshot_store.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#if defined(_WIN32)
#include <chrono>  // NOLINT
#include <thread>  // NOLINT
#endif

#include "replication/crc32.h"
#include "replication/file_util.h"

namespace bustub::replication {

namespace {

constexpr int kManifestVersion = 2;
/** M1：带 CONFIG 的快照代使用 MANIFEST version=3（旧 Save/SaveFromFile 仍是 version=2）。 */
constexpr int kManifestVersionWithConfig = 3;

using file::FileSize;
using file::SyncDirectory;
using file::SyncFile;
using file::WriteFileSynced;

auto HexCrc(uint32_t crc) -> std::string {
  char buffer[16];
  std::snprintf(buffer, sizeof(buffer), "%08x", crc);
  return {buffer};
}

#if defined(_WIN32)
// Windows 上快照发布路径的 remove_all/rename 会与"另一个进程或线程短暂持有句柄"冲突
// （sharing violation / 另一个程序正在使用此文件）。这里做有限重试（最多 3 次、间隔 10ms）
// 并把带 Win32 error code 的日志打到 stderr；Linux 保持原有的单次调用语义，行为不变。
constexpr int kPublishRetryCount = 3;
constexpr auto kPublishRetryDelay = std::chrono::milliseconds(10);

void LogPublishRetry(const char *operation, const std::string &path, int attempt, const std::error_code &error) {
  std::fprintf(stderr, "[snapshot_store] %s failed (attempt %d/%d) path=%s: %s (os error %d)\n", operation, attempt,
               kPublishRetryCount + 1, path.c_str(), error.message().c_str(), error.value());
}

void RemoveAllPublishedPath(const std::string &path, std::error_code *error_out) {
  for (int attempt = 1; attempt <= kPublishRetryCount + 1; attempt++) {
    std::error_code error;
    std::filesystem::remove_all(path, error);
    if (!error) {
      error_out->clear();
      return;
    }
    *error_out = error;
    LogPublishRetry("remove_all", path, attempt, error);
    if (attempt <= kPublishRetryCount) {
      std::this_thread::sleep_for(kPublishRetryDelay);
    }
  }
}

void RenamePublishedPath(const std::string &from, const std::string &to, std::error_code *error_out) {
  for (int attempt = 1; attempt <= kPublishRetryCount + 1; attempt++) {
    std::error_code error;
    std::filesystem::rename(from, to, error);
    if (!error) {
      error_out->clear();
      return;
    }
    *error_out = error;
    LogPublishRetry("rename", from + " -> " + to, attempt, error);
    if (attempt <= kPublishRetryCount) {
      std::this_thread::sleep_for(kPublishRetryDelay);
    }
  }
}
#else
// Linux 行为不变：一次调用、error_code 透传，不重试、不写日志。
void RemoveAllPublishedPath(const std::string &path, std::error_code *error_out) {
  std::filesystem::remove_all(path, *error_out);
}

void RenamePublishedPath(const std::string &from, const std::string &to, std::error_code *error_out) {
  std::filesystem::rename(from, to, *error_out);
}
#endif

}  // namespace

SnapshotStore::SnapshotStore(std::string dir) : dir_(std::move(dir)) {}

void SnapshotStore::NotifyTestStage(SnapshotStoreTestStage stage) {
  // 方向一 C4：S-2/S-3 崩溃点探针（默认 nullptr = 生产零行为变化）。
  if (test_stage_hook_ != nullptr) {
    test_stage_hook_(stage);
  }
}

void SnapshotStore::DiscardPath(const std::string &path) {
  // 失败清理尽最大努力：删不掉也只是留下一个"不是正式代"的形态（Scan 忽略 + CleanupBroken 可清），
  // 绝不能因为清理失败把一次**已经失败**的 Save 变成"看起来成功"。
  std::error_code ignored;
  RemoveAllPublishedPath(path, &ignored);
}

auto SnapshotStore::PublishLocked(const std::string &tmp_path, const std::string &final_path, std::string *error)
    -> bool {
  // 方向一 C4：发布顺序的最后两步必须是 rename + fsync(父目录)；旧实现先 `remove_all(final)`
  // 再 rename，删除与 rename 之间崩溃会让"最新一代"直接消失（磁盘上替身只有更老的代）。
  // 这里改为：目标已存在时先 rename 成 retired 名（`snap-N.retired-X`，Scan 不认），再发布；
  // 发布成功后才删 retired，发布失败则把 retired 放回原位——任何时刻都有一代完整快照可读。
  std::error_code fs_error;
  const bool final_exists = std::filesystem::exists(final_path, fs_error);
  std::string retired_path;
  if (final_exists) {
    retired_path = final_path + ".retired-" + std::to_string(++retire_seq_);
    RenamePublishedPath(final_path, retired_path, &fs_error);
    if (fs_error) {
      if (error != nullptr) {
        *error = "cannot retire existing snapshot generation: " + fs_error.message();
      }
      return false;
    }
  }
  RenamePublishedPath(tmp_path, final_path, &fs_error);
  if (fs_error) {
    // 发布失败：尽力把旧代放回（回滚），失败与否由 CleanupBroken 兜底。
    if (!retired_path.empty()) {
      std::error_code ignored;
      RenamePublishedPath(retired_path, final_path, &ignored);
    }
    if (error != nullptr) {
      *error = "cannot publish snapshot generation: " + fs_error.message();
    }
    return false;
  }
  // rename 目录项落盘后才能让"这一代出现了"对掉电可见。
  SyncDirectory(dir_);
  if (!retired_path.empty()) {
    std::error_code ignored;
    RemoveAllPublishedPath(retired_path, &ignored);
  }
  return true;
}

auto SnapshotStore::Scan() const -> std::vector<Generation> {
  std::vector<Generation> generations;
  std::error_code error;
  if (!std::filesystem::exists(dir_, error)) {
    return generations;
  }
  for (const auto &entry : std::filesystem::directory_iterator(dir_, error)) {
    if (!entry.is_directory()) {
      continue;
    }
    const auto name = entry.path().filename().string();
    if (name.rfind("snap-", 0) != 0) {
      continue;
    }
    const auto suffix = name.substr(5);
    if (suffix.find(".tmp") != std::string::npos) {
      continue;  // 半截的临时目录不算一代
    }
    char *end = nullptr;
    const long index = std::strtol(suffix.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || index <= 0) {
      continue;
    }
    // 方向一 C4（doc34 §4 共同背景）：`Scan()` 只认 `snap-<数字>/MANIFEST` 完整目录。
    // 缺 MANIFEST 的目录是"发布不完整"的形态（不是正式代），必须在这里就被剔除：
    // 否则 LatestIndex() 会把半截代当成最新代，TakeSnapshot 的幂等早退会错误跳过发布，
    // RecoverFromWal 也会在 LatestStatePath/Load 上失败——半截形态只允许被拒绝/清理。
    if (!std::filesystem::exists(entry.path() / "MANIFEST", error)) {
      continue;
    }
    generations.push_back(Generation{static_cast<int>(index), entry.path().string()});
  }
  std::sort(generations.begin(), generations.end(),
            [](const Generation &a, const Generation &b) { return a.index < b.index; });
  return generations;
}

auto SnapshotStore::Save(int last_index, int last_term, const std::vector<char> &state, std::string *error) -> bool {
  if (last_index <= 0) {
    if (error != nullptr) {
      *error = "snapshot index must be positive";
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

  std::error_code fs_error;
  std::filesystem::create_directories(dir_, fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create snapshot dir: " + dir_;
    }
    return false;
  }

  const auto final_path = (std::filesystem::path(dir_) / ("snap-" + std::to_string(last_index))).string();
  const auto tmp_path = final_path + ".tmp";
  RemoveAllPublishedPath(tmp_path, &fs_error);
  std::filesystem::create_directories(tmp_path, fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create tmp snapshot dir";
    }
    return false;
  }

  const auto state_path = (std::filesystem::path(tmp_path) / "state.bin").string();
  const auto manifest_path = (std::filesystem::path(tmp_path) / "MANIFEST").string();
  const uint32_t crc = Crc32(state.data(), state.size());

  if (!WriteFileSynced(state_path, state.data(), state.size())) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write state.bin";
    }
    return false;
  }
  // 方向一 C4 / doc34 S-2a：tmp 里有 state.bin、MANIFEST 未写 → 崩溃只能是"半截 tmp"。
  NotifyTestStage(SnapshotStoreTestStage::kStateWritten);
  std::ostringstream manifest;
  manifest << "version=" << kManifestVersion << "\n";
  manifest << "last_index=" << last_index << "\n";
  manifest << "last_term=" << last_term << "\n";
  manifest << "state_bytes=" << state.size() << "\n";
  manifest << "state_crc=" << HexCrc(crc) << "\n";
  const std::string text = manifest.str();
  if (!WriteFileSynced(manifest_path, text.data(), text.size())) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write MANIFEST";
    }
    return false;
  }
  SyncDirectory(tmp_path);  // state.bin/MANIFEST 的目录项先落盘
  // 方向一 C4 / doc34 S-2b：MANIFEST 已落盘、rename 未执行 → 崩溃后 Scan 只能看到 .tmp。
  NotifyTestStage(SnapshotStoreTestStage::kManifestWritten);

  if (!PublishLocked(tmp_path, final_path, error)) {
    DiscardPath(tmp_path);  // 发布失败不得留下正式代；旧代由 PublishLocked 回滚/保留
    return false;
  }
  // 方向一 C4 / doc34 S-3：新代已 rename + fsync 父目录、旧代尚未清理。
  NotifyTestStage(SnapshotStoreTestStage::kPublished);

  // 只有"新代已完整可见"之后才清理旧代：清理失败不影响本次 Save 的正确性（下次 Save 再清）。
  CleanupOlderThan(Scan());
  return true;
}

auto SnapshotStore::ParseManifest(const Generation &generation, int *last_index, int *last_term,
                                  std::uint64_t *state_bytes, std::uint32_t *state_crc, int *manifest_version,
                                  std::uint64_t *config_bytes, std::uint32_t *config_crc, std::string *error) const
    -> bool {
  const auto manifest_path = (std::filesystem::path(generation.path) / "MANIFEST").string();
  std::ifstream input(manifest_path);
  if (!input) {
    if (error != nullptr) {
      *error = "missing MANIFEST: " + manifest_path;
    }
    return false;
  }
  int version = 0;
  int index = 0;
  int term = 0;
  std::uint64_t bytes = 0;
  uint32_t crc = 0;
  bool have_crc = false;
  std::uint64_t config_size = 0;
  uint32_t config_checksum = 0;
  bool have_config_size = false;
  bool have_config_crc = false;
  std::string line;
  while (std::getline(input, line)) {
    const auto equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    const auto key = line.substr(0, equals);
    const auto value = line.substr(equals + 1);
    if (key == "version") {
      version = std::atoi(value.c_str());
    } else if (key == "last_index") {
      index = std::atoi(value.c_str());
    } else if (key == "last_term") {
      term = std::atoi(value.c_str());
    } else if (key == "state_bytes") {
      bytes = std::strtoull(value.c_str(), nullptr, 10);
    } else if (key == "state_crc") {
      crc = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 16));
      have_crc = true;
    } else if (key == "config_bytes") {
      config_size = std::strtoull(value.c_str(), nullptr, 10);
      have_config_size = true;
    } else if (key == "config_crc") {
      config_checksum = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 16));
      have_config_crc = true;
    }
  }
  if (version != kManifestVersion && version != kManifestVersionWithConfig) {
    if (error != nullptr) {
      *error = "unsupported snapshot manifest version";
    }
    return false;
  }
  if (index != generation.index || index <= 0) {
    if (error != nullptr) {
      *error = "MANIFEST index does not match directory name";
    }
    return false;
  }
  if (!have_crc) {
    if (error != nullptr) {
      *error = "MANIFEST has no state_crc";
    }
    return false;
  }
  if (version == kManifestVersionWithConfig) {
    if (!have_config_size || !have_config_crc || config_size == 0) {
      if (error != nullptr) {
        *error = "MANIFEST version 3 requires config_bytes and config_crc";
      }
      return false;
    }
  } else if (have_config_size || have_config_crc) {
    if (error != nullptr) {
      *error = "config fields require snapshot MANIFEST version 3";
    }
    return false;
  }
  if (last_index != nullptr) {
    *last_index = index;
  }
  if (last_term != nullptr) {
    *last_term = term;
  }
  if (state_bytes != nullptr) {
    *state_bytes = bytes;
  }
  if (state_crc != nullptr) {
    *state_crc = crc;
  }
  if (manifest_version != nullptr) {
    *manifest_version = version;
  }
  if (config_bytes != nullptr) {
    *config_bytes = config_size;
  }
  if (config_crc != nullptr) {
    *config_crc = config_checksum;
  }
  return true;
}

auto SnapshotStore::ReadGeneration(const Generation &generation, int *last_index, int *last_term,
                                   std::vector<char> *state, std::vector<char> *config, bool *has_config,
                                   std::string *error) const -> bool {
  int index = 0;
  int term = 0;
  int version = 0;
  std::uint64_t state_bytes = 0;
  uint32_t expected_crc = 0;
  std::uint64_t config_size = 0;
  uint32_t config_crc_value = 0;
  if (!ParseManifest(generation, &index, &term, &state_bytes, &expected_crc, &version, &config_size, &config_crc_value,
                     error)) {
    return false;
  }

  const auto state_path = (std::filesystem::path(generation.path) / "state.bin").string();
  if (FileSize(state_path) != state_bytes) {
    if (error != nullptr) {
      *error = "state.bin size does not match MANIFEST";
    }
    return false;
  }
  std::vector<char> buffer(state_bytes);
  std::FILE *file = std::fopen(state_path.c_str(), "rb");
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot open state.bin";
    }
    return false;
  }
  const auto read_bytes = std::fread(buffer.data(), 1, buffer.size(), file);
  std::fclose(file);
  if (read_bytes != buffer.size()) {
    if (error != nullptr) {
      *error = "short read on state.bin";
    }
    return false;
  }
  if (Crc32(buffer.data(), buffer.size()) != expected_crc) {
    if (error != nullptr) {
      *error = "state.bin crc mismatch";
    }
    return false;
  }
  const bool with_config = version == kManifestVersionWithConfig;
  if (with_config && !ReadConfigBytes(generation, config_size, config_crc_value, config, error)) {
    return false;
  }
  *last_index = index;
  *last_term = term;
  state->swap(buffer);
  if (has_config != nullptr) {
    *has_config = with_config;
  }
  return true;
}

auto SnapshotStore::ValidateGeneration(const Generation &generation, SnapshotSelection *selection,
                                       std::string *error) const -> bool {
  // 方向一 C4：与 ReadGeneration 同一套校验规则，但 state.bin 只是**流式**过一遍 CRC，
  // 不整份读进内存（大库恢复时内存占用不随快照大小翻倍）。
  int index = 0;
  int term = 0;
  int version = 0;
  std::uint64_t state_bytes = 0;
  uint32_t expected_crc = 0;
  std::uint64_t config_size = 0;
  uint32_t config_crc_value = 0;
  if (!ParseManifest(generation, &index, &term, &state_bytes, &expected_crc, &version, &config_size, &config_crc_value,
                     error)) {
    return false;
  }
  const auto path = (std::filesystem::path(generation.path) / "state.bin").string();
  if (FileSize(path) != state_bytes) {
    if (error != nullptr) {
      *error = "state.bin size does not match MANIFEST";
    }
    return false;
  }
  std::FILE *file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot open state.bin";
    }
    return false;
  }
  uint32_t crc = Crc32Init();
  std::vector<char> buffer(1U << 20U);
  std::uint64_t remaining = state_bytes;
  bool read_ok = true;
  while (remaining > 0) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), remaining));
    if (std::fread(buffer.data(), 1, want, file) != want) {
      read_ok = false;
      break;
    }
    crc = Crc32Update(crc, buffer.data(), want);
    remaining -= want;
  }
  std::fclose(file);
  if (!read_ok) {
    if (error != nullptr) {
      *error = "short read on state.bin";
    }
    return false;
  }
  if (Crc32Final(crc) != expected_crc) {
    if (error != nullptr) {
      *error = "state.bin crc mismatch";
    }
    return false;
  }
  const bool with_config = version == kManifestVersionWithConfig;
  if (with_config && !ValidateConfigBlob(generation, config_size, config_crc_value, error)) {
    return false;
  }
  if (selection != nullptr) {
    selection->last_index = index;
    selection->last_term = term;
    selection->state_path = path;
    selection->has_config = with_config;
    selection->config_path = with_config ? (std::filesystem::path(generation.path) / "CONFIG").string() : "";
  }
  return true;
}

auto SnapshotStore::SaveFromFile(int last_index, int last_term, const std::string &state_path, std::string *error)
    -> bool {
  if (last_index <= 0) {
    if (error != nullptr) {
      *error = "snapshot index must be positive";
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
  std::ifstream input(state_path, std::ios::binary | std::ios::ate);
  if (!input) {
    if (error != nullptr) {
      *error = "cannot open state file";
    }
    return false;
  }
  const auto state_size = static_cast<std::uint64_t>(input.tellg());
  input.seekg(0);

  std::error_code fs_error;
  std::filesystem::create_directories(dir_, fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create snapshot dir: " + dir_;
    }
    return false;
  }
  const auto final_path = (std::filesystem::path(dir_) / ("snap-" + std::to_string(last_index))).string();
  const auto tmp_path = final_path + ".tmp";
  RemoveAllPublishedPath(tmp_path, &fs_error);
  std::filesystem::create_directories(tmp_path, fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create tmp snapshot dir";
    }
    return false;
  }
  const auto state_out = (std::filesystem::path(tmp_path) / "state.bin").string();
  std::ofstream output(state_out, std::ios::binary | std::ios::trunc);
  if (!output) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write state.bin";
    }
    return false;
  }
  std::uint32_t crc = 0xFFFFFFFFU;
  auto crc_update = [&crc](const char *data, std::size_t length) {
    for (std::size_t i = 0; i < length; i++) {
      crc ^= static_cast<std::uint8_t>(data[i]);
      for (int bit = 0; bit < 8; bit++) {
        const std::uint32_t mask = static_cast<std::uint32_t>(-(static_cast<std::int32_t>(crc & 1U)));
        crc = (crc >> 1U) ^ (0xEDB88320U & mask);
      }
    }
  };
  std::vector<char> buffer(1U << 20U);
  std::uint64_t copied = 0;
  while (copied < state_size) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), state_size - copied));
    input.read(buffer.data(), static_cast<std::streamsize>(want));
    if (input.gcount() != static_cast<std::streamsize>(want)) {
      DiscardPath(tmp_path);
      if (error != nullptr) {
        *error = "cannot read state file";
      }
      return false;
    }
    crc_update(buffer.data(), want);
    output.write(buffer.data(), static_cast<std::streamsize>(want));
    copied += want;
  }
  output.flush();
  if (!output) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write state.bin";
    }
    return false;
  }
  output.close();
  {
#if defined(_WIN32)
    // Windows 上 _commit/FlushFileBuffers 要求句柄可写，对 "rb" 只读句柄会返回 EBADF；
    // 这里用可写句柄重开再同步。Linux 分支保持 "rb" 原样（fsync 对只读 fd 合法，语义等价）。
    std::FILE *state_file = std::fopen(state_out.c_str(), "r+b");
#else
    std::FILE *state_file = std::fopen(state_out.c_str(), "rb");
#endif
    const bool synced = state_file != nullptr && file::SyncFile(state_file);
    if (state_file != nullptr) {
      std::fclose(state_file);
    }
    if (!synced) {
      DiscardPath(tmp_path);
      if (error != nullptr) {
        *error = "cannot fsync state.bin";
      }
      return false;
    }
  }
  // 方向一 C4 / doc34 S-2a：tmp 里 state.bin 已 write+fsync、MANIFEST 未写。
  NotifyTestStage(SnapshotStoreTestStage::kStateWritten);
  std::ostringstream manifest;
  manifest << "version=" << kManifestVersion << "\n";
  manifest << "last_index=" << last_index << "\n";
  manifest << "last_term=" << last_term << "\n";
  manifest << "state_bytes=" << state_size << "\n";
  manifest << "state_crc=" << HexCrc(~crc) << "\n";
  const std::string text = manifest.str();
  const auto manifest_path = (std::filesystem::path(tmp_path) / "MANIFEST").string();
  if (!WriteFileSynced(manifest_path, text.data(), text.size())) {
    DiscardPath(tmp_path);
    if (error != nullptr) {
      *error = "cannot write MANIFEST";
    }
    return false;
  }
  SyncDirectory(tmp_path);
  // 方向一 C4 / doc34 S-2b：MANIFEST 已 write+fsync、tmp 目录已 fsync，rename 未执行。
  NotifyTestStage(SnapshotStoreTestStage::kManifestWritten);
  if (!PublishLocked(tmp_path, final_path, error)) {
    DiscardPath(tmp_path);
    return false;
  }
  // 方向一 C4 / doc34 S-3：rename 已成功、旧代尚未清理。
  NotifyTestStage(SnapshotStoreTestStage::kPublished);
  CleanupOlderThan(Scan());
  return true;
}

auto SnapshotStore::LatestStatePath(int *last_index, int *last_term, std::string *state_path, std::string *error) const
    -> bool {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  if (generations.empty()) {
    if (error != nullptr) {
      *error = "no snapshot generation";
    }
    return false;
  }
  const auto &generation = generations.back();
  const auto manifest_path = (std::filesystem::path(generation.path) / "MANIFEST").string();
  std::ifstream manifest(manifest_path);
  int index = 0;
  int term = 0;
  std::uint64_t bytes = 0;
  std::string line;
  while (std::getline(manifest, line)) {
    if (line.rfind("last_index=", 0) == 0) {
      index = std::atoi(line.c_str() + 11);
    } else if (line.rfind("last_term=", 0) == 0) {
      term = std::atoi(line.c_str() + 10);
    } else if (line.rfind("state_bytes=", 0) == 0) {
      bytes = std::strtoull(line.c_str() + 12, nullptr, 10);
    }
  }
  const auto path = (std::filesystem::path(generation.path) / "state.bin").string();
  if (index != generation.index || bytes == 0 || !std::filesystem::exists(path)) {
    if (error != nullptr) {
      *error = "invalid latest snapshot generation";
    }
    return false;
  }
  if (last_index != nullptr) {
    *last_index = index;
  }
  if (last_term != nullptr) {
    *last_term = term;
  }
  if (state_path != nullptr) {
    *state_path = path;
  }
  return true;
}

auto SnapshotStore::Load(int *last_index, int *last_term, std::vector<char> *state, std::string *error) -> bool {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  if (generations.empty()) {
    if (error != nullptr) {
      *error = "no snapshot generation in " + dir_;
    }
    return false;
  }
  // 只认最新一代：最新一代坏了就报错，绝不悄悄退回旧快照（那会重放已经压缩掉的日志）。
  return ReadGeneration(generations.back(), last_index, last_term, state, nullptr, nullptr, error);
}

auto SnapshotStore::SelectLatestValid(SnapshotSelection *selection, std::string *error) const -> bool {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  if (generations.empty()) {
    if (error != nullptr) {
      *error = "no snapshot generation in " + dir_;
    }
    return false;
  }
  // 方向一 C4（恢复确定性）：从新到旧校验，**最新完整代**胜出；损坏的代逐个回退。
  std::string last_error;
  for (auto it = generations.rbegin(); it != generations.rend(); ++it) {
    SnapshotSelection candidate;
    std::string generation_error;
    if (ValidateGeneration(*it, &candidate, &generation_error)) {
      if (selection != nullptr) {
        *selection = std::move(candidate);
        selection->generations_seen = generations.size();
        selection->generations_rejected = static_cast<std::size_t>(std::distance(generations.rbegin(), it));
      }
      return true;
    }
    last_error = "rejected snapshot generation snap-" + std::to_string(it->index) + ": " + generation_error;
  }
  if (error != nullptr) {
    *error = "no complete snapshot generation in " + dir_ + " (" + std::to_string(generations.size()) +
             " checked, last: " + last_error + ")";
  }
  if (selection != nullptr) {
    // 失败时也回填计数：调用方要把"检查了几代、全部被拒"写进恢复诊断（FENCE 证据）。
    selection->generations_seen = generations.size();
    selection->generations_rejected = generations.size();
  }
  return false;
}

auto SnapshotStore::LatestIndex() const -> int {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  return generations.empty() ? 0 : generations.back().index;
}

auto SnapshotStore::GenerationCount() const -> std::size_t {
  std::scoped_lock lock(latch_);
  return Scan().size();
}

auto SnapshotStore::SizeBytes() const -> std::uint64_t {
  std::scoped_lock lock(latch_);
  const auto generations = Scan();
  if (generations.empty()) {
    return 0;
  }
  const auto &latest = generations.back();
  return FileSize((std::filesystem::path(latest.path) / "state.bin").string()) +
         FileSize((std::filesystem::path(latest.path) / "MANIFEST").string());
}

void SnapshotStore::CleanupOlderThan(const std::vector<Generation> &generations) {
  if (generations.size() <= keep_generations_) {
    return;
  }
  const std::size_t drop = generations.size() - keep_generations_;
  for (std::size_t i = 0; i < drop; i++) {
    std::error_code ignored;
    std::filesystem::remove_all(generations[i].path, ignored);
  }
}

auto SnapshotStore::CleanupBroken() -> std::size_t {
  std::scoped_lock lock(latch_);
  std::size_t removed = 0;
  std::error_code error;
  if (!std::filesystem::exists(dir_, error)) {
    return 0;
  }
  for (const auto &entry : std::filesystem::directory_iterator(dir_, error)) {
    const auto name = entry.path().filename().string();
    if (entry.is_directory()) {
      if (name.rfind("snap-", 0) != 0) {
        continue;
      }
      // 方向一 C4 半截形态矩阵：`snap-N.tmp`（发布中崩溃）、`snap-N.retired-*`（换代号崩溃）、
      // 缺 MANIFEST 的目录（发布不完整）。三者都不是正式代，统一清掉。
      const bool is_tmp = name.find(".tmp") != std::string::npos;
      const bool is_retired = name.find(".retired") != std::string::npos;
      const bool has_manifest = std::filesystem::exists(entry.path() / "MANIFEST", error);
      if (is_tmp || is_retired || !has_manifest) {
        std::error_code ignored;
        std::filesystem::remove_all(entry.path(), ignored);
        removed++;
      }
      continue;
    }
    // 生成快照时的临时文件：`take-<index>.bin`（SerializeToFile 中途崩）与
    // `incoming-<index>.part`（分块安装 staging 中途崩）。它们永远不会被 Scan 当成快照，
    // 但会占空间；CleanupBroken 一并回收（只删文件，不碰正式代目录）。
    const bool is_take = name.rfind("take-", 0) == 0 && entry.path().extension() == ".bin";
    const bool is_incoming = name.rfind("incoming-", 0) == 0 && entry.path().extension() == ".part";
    if (is_take || is_incoming) {
      std::error_code ignored;
      std::filesystem::remove(entry.path(), ignored);
      if (!ignored) {
        removed++;
      }
    }
  }
  return removed;
}

}  // namespace bustub::replication
