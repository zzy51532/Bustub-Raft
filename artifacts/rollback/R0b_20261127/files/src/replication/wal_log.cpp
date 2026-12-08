//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_log.cpp
//
// Identification: src/replication/wal_log.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/wal_log.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "replication/byte_order.h"
#include "replication/crc32.h"
#include "replication/file_util.h"
#include "replication/wal_record.h"

namespace bustub::replication {

namespace {

constexpr uint32_t kSegmentMagic = 0x31534C57;  // 'W' 'L' 'S' '1'
constexpr uint8_t kSegmentVersion = 1;
constexpr std::size_t kSegmentHeaderBytes = 20;

using bytes::GetU32;
using bytes::PutU32;
using file::FileSize;
using file::SyncDirectory;
using file::SyncFile;
using file::TruncateFile;

}  // namespace

WalLog::WalLog(std::string dir) : dir_(std::move(dir)) { manifest_path_ = dir_ + "/CURRENT"; }

WalLog::~WalLog() { CloseActive(); }

void WalLog::SetSegmentLimits(std::uint64_t bytes, std::size_t entries) {
  segment_bytes_ = bytes == 0 ? UINT64_MAX : bytes;
  segment_entries_ = entries == 0 ? static_cast<std::size_t>(-1) : entries;
}

auto WalLog::Open(std::string *error) -> bool {
  std::error_code fs_error;
  std::filesystem::create_directories(dir_, fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create wal dir: " + dir_;
    }
    return false;
  }
  // manifest 只提供 base_index；段列表一律以目录里的真实文件为准，
  // 这样"manifest 写了一半就崩"也不会丢日志。
  if (std::filesystem::exists(manifest_path_) && !LoadManifest(error)) {
    return false;
  }
  if (!ScanDirectory(error)) {
    return false;
  }

  total_records_ = 0;
  for (const auto &segment : segments_) {
    total_records_ += segment.records;
  }
  if (segments_.empty()) {
    if (!CreateSegment(base_index_ + 1, error)) {
      return false;
    }
  } else if (!OpenActive(error)) {
    return false;
  }
  std::uint64_t tracked = 0;
  for (const auto &segment : segments_) {
    tracked += FileSize(segment.path);
  }
  tracked_bytes_ = tracked;
  tracked_segments_ = segments_.size();
  return SaveManifest(error);
}

auto WalLog::LoadManifest(std::string *error) -> bool {
  std::ifstream input(manifest_path_);
  if (!input) {
    if (error != nullptr) {
      *error = "cannot open manifest";
    }
    return false;
  }
  std::string line;
  while (std::getline(input, line)) {
    if (line.rfind("base_index=", 0) == 0) {
      base_index_ = std::atoi(line.c_str() + 11);
    }
  }
  return true;
}

auto WalLog::SaveManifest(std::string *error) -> bool {
  std::ostringstream out;
  out << "version=1\n";
  out << "base_index=" << base_index_ << "\n";
  for (const auto &segment : segments_) {
    // 只记录"从哪开始、文件在哪"：记录数恢复时重新扫描得到，不写进 manifest，
    // 免得 manifest 里的旧数字骗人（每次 append 都同步 manifest 太贵）。
    out << "segment=" << segment.start_index << ":" << segment.path << "\n";
  }
  const std::string content = out.str();
  const std::string tmp_path = manifest_path_ + ".tmp";
  std::FILE *file = std::fopen(tmp_path.c_str(), "wb");
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot write manifest";
    }
    return false;
  }
  const bool written = std::fwrite(content.data(), 1, content.size(), file) == content.size();
  const bool flushed = written && std::fflush(file) == 0;
  const bool synced = flushed && SyncFile(file);
  std::fclose(file);
  if (!synced) {
    if (error != nullptr) {
      *error = "manifest fsync failed";
    }
    return false;
  }
  // Windows 上 rename 不能覆盖已存在的目标，先删再改名。
  std::error_code ignored;
  std::filesystem::remove(manifest_path_, ignored);
  std::filesystem::rename(tmp_path, manifest_path_, ignored);
  if (ignored) {
    if (error != nullptr) {
      *error = "manifest rename failed";
    }
    return false;
  }
  SyncDirectory(dir_);
  return true;
}

auto WalLog::ScanDirectory(std::string *error) -> bool {
  std::vector<std::string> files;
  std::error_code fs_error;
  for (const auto &entry : std::filesystem::directory_iterator(dir_, fs_error)) {
    const auto name = entry.path().filename().string();
    if (name.rfind("wal-", 0) == 0 && entry.path().extension() == ".log") {
      files.push_back(entry.path().string());
    }
  }
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot scan wal dir";
    }
    return false;
  }
  std::sort(files.begin(), files.end());

  segments_.clear();
  for (std::size_t i = 0; i < files.size(); ++i) {
    const auto &path = files[i];
    std::FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
      continue;
    }
    char header[kSegmentHeaderBytes];
    const std::size_t read_bytes = std::fread(header, 1, sizeof(header), file);
    std::fclose(file);
    if (read_bytes != sizeof(header)) {
      continue;  // 空文件/半截文件：视为垃圾，不参与恢复
    }
    if (GetU32(header, 0) != kSegmentMagic || static_cast<uint8_t>(header[4]) != kSegmentVersion) {
      if (error != nullptr) {
        *error = "bad segment header: " + path;
      }
      return false;
    }
    Segment segment;
    segment.start_index = static_cast<int>(GetU32(header, 8));
    segment.path = path;
    // 只有最后一段允许截断（崩溃尾巴在那里）；中间段坏掉说明磁盘出过问题，
    // 必须拒绝启动，而不是悄悄把一段日志当成"没写过"。
    const bool is_last = (i + 1 == files.size());
    if (!ScanSegmentFile(segment, nullptr, is_last, error)) {
      return false;
    }
    segments_.push_back(segment);
  }
  return true;
}

auto WalLog::ScanSegmentFile(Segment &segment, std::vector<WalEntry> *entries, bool allow_truncate, std::string *error)
    -> bool {
  std::FILE *file = std::fopen(segment.path.c_str(), "r+b");
  if (file == nullptr) {
    file = std::fopen(segment.path.c_str(), "rb");
  }
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot open segment " + segment.path;
    }
    return false;
  }
  std::fseek(file, static_cast<long>(kSegmentHeaderBytes), SEEK_SET);

  std::uint64_t offset = kSegmentHeaderBytes;
  std::size_t count = 0;
  bool truncated = false;
  while (true) {
    std::array<char, wal::kHeaderBytes> header{};
    const std::size_t read_bytes = std::fread(header.data(), 1, header.size(), file);
    if (read_bytes == 0) {
      break;
    }
    wal::RecordHeader meta;
    if (read_bytes != header.size() || !wal::ParseRecordHeader(header.data(), header.size(), wal::kFormatWalR, &meta)) {
      truncated = true;
      break;
    }
    std::vector<char> record(header.begin(), header.end());
    record.resize(wal::RecordBytes(meta));
    if (std::fread(record.data() + wal::kHeaderBytes, 1, meta.payload_size + 4, file) !=
        static_cast<std::size_t>(meta.payload_size) + 4) {
      truncated = true;
      break;
    }
    WalEntry entry;
    if (!wal::DecodeRecord(record.data(), record.size(), wal::kFormatWalR, &entry)) {
      truncated = true;
      break;
    }
    if (entries != nullptr) {
      entries->push_back(std::move(entry));
    }
    offset += record.size();
    count++;
  }

  if (truncated) {
    if (!allow_truncate) {
      std::fclose(file);
      if (error != nullptr) {
        *error = "corrupt segment " + segment.path;
      }
      return false;
    }
    // 崩溃留下的半条记录：截掉，保证下次恢复从干净边界开始。
    if (TruncateFile(file, offset)) {
      std::fflush(file);
      SyncFile(file);
    }
  }
  std::fclose(file);
  segment.records = count;
  return true;
}

auto WalLog::CreateSegment(int start_index, std::string *error) -> bool {
  Segment segment;
  segment.start_index = start_index;
  segment.records = 0;
  std::ostringstream name;
  name << "wal-";
  name.width(9);
  name.fill('0');
  name << start_index << ".log";
  // 用 filesystem 拼路径，Windows 上不会出 "dir/name" 这种混合分隔符。
  segment.path = (std::filesystem::path(dir_) / name.str()).string();

  std::FILE *file = std::fopen(segment.path.c_str(), "wb");
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot create segment " + segment.path;
    }
    return false;
  }
  std::array<char, kSegmentHeaderBytes> header{};
  PutU32(header.data(), 0, kSegmentMagic);
  header[4] = static_cast<char>(kSegmentVersion);
  PutU32(header.data(), 8, static_cast<uint32_t>(start_index));
  PutU32(header.data(), 12, 0);
  PutU32(header.data(), 16, Crc32(header.data(), 16));
  const bool ok =
      std::fwrite(header.data(), 1, header.size(), file) == header.size() && std::fflush(file) == 0 && SyncFile(file);
  std::fclose(file);
  if (!ok) {
    if (error != nullptr) {
      *error = "cannot fsync new segment";
    }
    return false;
  }
  fsync_count_++;
  segments_.push_back(segment);
  tracked_bytes_ += kSegmentHeaderBytes;
  tracked_segments_ = segments_.size();
  return OpenActive(error);
}

auto WalLog::OpenActive(std::string *error) -> bool {
  CloseActive();
  if (segments_.empty()) {
    if (error != nullptr) {
      *error = "no segment";
    }
    return false;
  }
  active_ = std::fopen(segments_.back().path.c_str(), "r+b");
  if (active_ == nullptr) {
    if (error != nullptr) {
      *error = "cannot open active segment";
    }
    return false;
  }
  std::fseek(active_, 0, SEEK_END);
  active_bytes_ = static_cast<std::uint64_t>(std::ftell(active_));
  active_records_ = segments_.back().records;
  return true;
}

auto WalLog::CloseActive() -> bool {
  if (active_ == nullptr) {
    return true;
  }
  std::fflush(active_);
  std::fclose(active_);
  active_ = nullptr;
  return true;
}

auto WalLog::Append(const WalEntry &entry, std::string *error) -> bool {
  return AppendBatch(std::vector<WalEntry>{entry}, error);
}

auto WalLog::AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool {
  if (entries.empty()) {
    return true;
  }
  if (active_ == nullptr && !OpenActive(error)) {
    return false;
  }
  for (const auto &entry : entries) {
    // 懒切段：写之前先看当前段满没满。这样不会留下"空的下一个段"，
    // 段数正好等于 ceil(条数/每段条数)，运维上看文件就能对上账。
    if (active_records_ >= segment_entries_ || active_bytes_ >= segment_bytes_) {
      if (!Rotate(error)) {
        return false;
      }
    }
    std::vector<char> record;
    if (!wal::EncodeRecord(entry, wal::kFormatWalR, &record)) {
      if (error != nullptr) {
        *error = "payload too large";
      }
      return false;
    }

    if (std::fwrite(record.data(), 1, record.size(), active_) != record.size() || std::fflush(active_) != 0 ||
        !SyncFile(active_)) {
      if (error != nullptr) {
        *error = "segment write failed";
      }
      return false;
    }
    fsync_count_++;
    active_bytes_ += record.size();
    active_records_++;
    total_records_++;
    tracked_bytes_ += record.size();
    segments_.back().records = active_records_;
  }
  // manifest 不做每条同步：它只缓存 base_index，段列表恢复时以目录为准，
  // 所以这里省下的是"每条一次 manifest fsync"的固定开销。
  return true;
}

auto WalLog::Rotate(std::string *error) -> bool {
  CloseActive();
  const auto &last = segments_.back();
  const int next_start = last.start_index + static_cast<int>(last.records);
  if (!CreateSegment(next_start, error)) {
    return false;
  }
  if (!SaveManifest(error)) {
    return false;
  }
  SyncDirectory(dir_);
  return true;
}

auto WalLog::Recover(std::vector<WalEntry> *entries, std::string *error) -> bool {
  entries->clear();
  total_records_ = 0;
  for (std::size_t i = 0; i < segments_.size(); ++i) {
    auto &segment = segments_[i];
    const bool is_last = (i + 1 == segments_.size());
    std::vector<WalEntry> segment_entries;
    if (!ScanSegmentFile(segment, &segment_entries, is_last, error)) {
      return false;
    }
    total_records_ += segment.records;
    for (std::size_t j = 0; j < segment_entries.size(); ++j) {
      const int index = segment.start_index + static_cast<int>(j);
      if (index <= base_index_) {
        continue;  // 已经被快照覆盖
      }
      entries->push_back(std::move(segment_entries[j]));
    }
  }
  return OpenActive(error);
}

auto WalLog::RewindTo(std::size_t records, std::string *error) -> bool {
  if (records == 0) {
    return Reset(error);  // 全丢：等价于"从快照边界重新开始"
  }
  // 语义：保留 base+1 .. base+records 这段（Recover 返回的就是 base 之后的记录）。
  const int last_kept = base_index_ + static_cast<int>(records);

  // 先按磁盘真实内容刷新每段记录数（manifest 里的计数只是提示）。
  total_records_ = 0;
  for (std::size_t i = 0; i < segments_.size(); ++i) {
    auto &segment = segments_[i];
    if (!ScanSegmentFile(segment, nullptr, i + 1 == segments_.size(), error)) {
      return false;
    }
    total_records_ += segment.records;
  }

  std::size_t target = segments_.size();
  for (std::size_t i = 0; i < segments_.size(); ++i) {
    const int start = segments_[i].start_index;
    const int end = start + static_cast<int>(segments_[i].records) - 1;
    if (segments_[i].records > 0 && last_kept >= start && last_kept <= end) {
      target = i;
      break;
    }
  }
  if (target == segments_.size()) {
    // 目标落在第一段之前（全部记录都 <= base）或超出末尾。
    if (last_kept < (segments_.empty() ? 0 : segments_.front().start_index)) {
      return Reset(error);
    }
    if (error != nullptr) {
      *error = "fewer records than requested";
    }
    return false;
  }

  // 先关掉活动段：后面可能删除它（Windows 上打开着的文件删不掉）。
  CloseActive();
  // 只截断目标段，前面的段一个字节都不动。
  const auto keep = static_cast<std::size_t>(last_kept - segments_[target].start_index + 1);
  if (!TruncateSegmentTo(segments_[target], keep, error)) {
    return false;
  }
  // 目标段之后的整段删除。
  for (std::size_t i = target + 1; i < segments_.size(); ++i) {
    std::error_code ignored;
    const auto bytes = FileSize(segments_[i].path);
    std::filesystem::remove(segments_[i].path, ignored);
    tracked_bytes_ -= std::min<std::uint64_t>(tracked_bytes_.load(), bytes);
  }
  segments_.resize(target + 1);
  tracked_segments_ = segments_.size();

  total_records_ = 0;
  for (const auto &segment : segments_) {
    total_records_ += segment.records;
  }
  if (!OpenActive(error)) {
    return false;
  }
  return SaveManifest(error);
}

auto WalLog::TruncateSegmentTo(Segment &segment, std::size_t keep, std::string *error) -> bool {
  const auto old_size = FileSize(segment.path);
  std::FILE *file = std::fopen(segment.path.c_str(), "r+b");
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot open segment for truncate: " + segment.path;
    }
    return false;
  }
  std::fseek(file, static_cast<long>(kSegmentHeaderBytes), SEEK_SET);
  std::uint64_t offset = kSegmentHeaderBytes;
  std::size_t count = 0;
  while (count < keep) {
    std::array<char, wal::kHeaderBytes> header{};
    if (std::fread(header.data(), 1, header.size(), file) != header.size()) {
      std::fclose(file);
      if (error != nullptr) {
        *error = "segment is shorter than requested rewind point";
      }
      return false;
    }
    wal::RecordHeader meta;
    if (!wal::ParseRecordHeader(header.data(), header.size(), wal::kFormatWalR, &meta)) {
      std::fclose(file);
      if (error != nullptr) {
        *error = "bad record header during truncate: " + segment.path;
      }
      return false;
    }
    offset += header.size() + meta.payload_size + 4;
    std::fseek(file, static_cast<long>(offset), SEEK_SET);
    count++;
  }
  const bool ok = TruncateFile(file, offset) && std::fflush(file) == 0 && SyncFile(file);
  std::fclose(file);
  if (!ok) {
    if (error != nullptr) {
      *error = "cannot truncate segment: " + segment.path;
    }
    return false;
  }
  tracked_bytes_ -= std::min<std::uint64_t>(tracked_bytes_.load(), old_size - offset);
  segment.records = keep;
  return true;
}

auto WalLog::Reset(std::string *error) -> bool {
  CloseActive();
  for (const auto &segment : segments_) {
    std::error_code ignored;
    std::filesystem::remove(segment.path, ignored);
  }
  segments_.clear();
  total_records_ = 0;
  tracked_bytes_ = 0;
  tracked_segments_ = 0;
  if (!CreateSegment(base_index_ + 1, error)) {
    return false;
  }
  return SaveManifest(error);
}

void WalLog::SetBaseIndex(int index) { base_index_ = index; }

auto WalLog::TruncateBefore(int index, std::string *error) -> bool {
  // 能被回收，就意味着 `<= index` 的内容已经进了快照：基准下标一起前移。
  // 但 base_index 只能在归档/删除全部成功后再前移；否则 archive 失败会留下
  // "日志段还在、base 已经跳过"的假象。
  const int new_base = std::max(base_index_, index);
  if (segments_.size() <= 1) {
    base_index_ = new_base;
    return SaveManifest(error);  // 活动段永远保留
  }
  std::vector<Segment> kept;
  for (std::size_t i = 0; i < segments_.size(); ++i) {
    const auto &segment = segments_[i];
    const bool is_active = (i + 1 == segments_.size());
    const int end_index = segment.start_index + static_cast<int>(segment.records) - 1;
    if (!is_active && end_index <= index) {
      if (!archive_dir_.empty()) {
        std::error_code archive_error;
        std::filesystem::create_directories(archive_dir_, archive_error);
        if (archive_error) {
          if (error != nullptr) {
            *error = "cannot create archive dir: " + archive_dir_;
          }
          return false;
        }
        const auto destination =
            std::filesystem::path(archive_dir_) / std::filesystem::path(segment.path).filename();
        if (!std::filesystem::exists(destination, archive_error)) {
          std::filesystem::copy_file(segment.path, destination, std::filesystem::copy_options::none, archive_error);
        }
        if (archive_error) {
          if (error != nullptr) {
            *error = "cannot archive wal segment: " + segment.path;
          }
          return false;
        }
      }
      std::error_code ignored;
      const auto bytes = FileSize(segment.path);
      std::filesystem::remove(segment.path, ignored);
      if (ignored) {
        if (error != nullptr) {
          *error = "cannot remove wal segment: " + segment.path;
        }
        return false;
      }
      tracked_bytes_ -= std::min<std::uint64_t>(tracked_bytes_.load(), bytes);
      total_records_ -= segment.records;
      continue;
    }
    kept.push_back(segment);
  }
  segments_ = std::move(kept);
  tracked_segments_ = segments_.size();
  base_index_ = new_base;
  return SaveManifest(error);
}

auto WalLog::SizeBytes() const -> std::uint64_t { return tracked_bytes_.load(std::memory_order_relaxed); }

}  // namespace bustub::replication
