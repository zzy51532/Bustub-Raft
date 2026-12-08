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
#include "replication/filesystem_retry.h"
#include "replication/log.h"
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

void WalLog::NotifyTestReset(WalLogTestStage stage) {
  // 方向一 C4：I-5/S-5 崩溃点探针（默认 nullptr = 生产零行为变化）。
  if (test_reset_hook_ != nullptr) {
    test_reset_hook_(stage);
  }
}

auto WalLog::Open(std::string *error) -> bool {
  // 方向一 C4：Open 是恢复过程的一部分（段头校验 + 尾部半记录截断都发生在这里），
  // 诊断从干净状态开始记录。
  recovery_diag_ = WalRecoveryDiagnostics{};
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
  // 方向一 C4：段链校验（相邻段下标连续、无空洞/重叠）。缺段属于磁盘事实不完整，
  // 必须 fail-fast；不允许用"后面的段"把前面的空洞静默补上（那会错位整个日志）。
  if (!ValidateSegmentChain(error)) {
    // 保留具体原因（第一段/中间段/空洞位置），不要被泛化文案覆盖——排障需要精确证据。
    const std::string reason = (error != nullptr && !error->empty()) ? *error : "wal layout invalid";
    return FailRecovery(reason, error);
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
  recovery_diag_.base_index = base_index_;
  recovery_diag_.segments = segments_.size();
  recovery_diag_.contiguous = true;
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
    // 方向一 C4：段头自带 CRC（前 16 字节）。段头损坏 = 段起始下标不可信，
    // 不能猜，直接拒绝启动（缺段/空洞策略，见 docs/整合/34 §8）。
    if (Crc32(header, 16) != GetU32(header, 16)) {
      if (error != nullptr) {
        *error = "segment header crc mismatch: " + path;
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

auto WalLog::ValidateSegmentChain(std::string *error) const -> bool {
  // 段链的几何事实（与逻辑 base 无关）：段内下标 = start_index + 记录序号，
  // 所以相邻两段必须满足 next.start == prev.start + prev.records。任何偏差都意味着
  // 中间有记录从磁盘上消失（缺段）或两段重叠（同一个下标两份记录）——两者都会让
  // 恢复出的下标错位，必须 FENCE 而不是猜。
  for (std::size_t i = 0; i < segments_.size(); i++) {
    const auto &segment = segments_[i];
    if (segment.start_index <= 0) {
      if (error != nullptr) {
        *error = "invalid wal segment start index " + std::to_string(segment.start_index) + ": " + segment.path;
      }
      return false;
    }
    if (i == 0) {
      continue;
    }
    const auto &previous = segments_[i - 1];
    if (previous.records == 0) {
      if (error != nullptr) {
        *error = "wal hole: empty segment " + previous.path + " before " + segment.path;
      }
      return false;
    }
    const int expected = previous.start_index + static_cast<int>(previous.records);
    if (segment.start_index != expected) {
      if (error != nullptr) {
        *error = "wal hole: segment " + segment.path + " starts at " + std::to_string(segment.start_index) +
                 ", expected " + std::to_string(expected) + " (previous segment " + previous.path + " ends at " +
                 std::to_string(expected - 1) + ")";
      }
      return false;
    }
  }
  return true;
}

auto WalLog::ValidateSegmentLayout(int base_index, std::string *error) const -> bool {
  if (!ValidateSegmentChain(error)) {
    return false;
  }
  if (segments_.empty()) {
    return true;
  }
  // 相对逻辑 base：第一段必须覆盖到 base+1（start <= base+1），否则 base+1 所在的段
  // 已经从磁盘消失 = 缺段，恢复出来的尾部会从中间开始，下标全部错位。
  // start <= base 是合法的：更老的记录已经被快照覆盖，Recover 会按 base 跳过。
  const auto &first = segments_.front();
  if (first.start_index > base_index + 1) {
    if (error != nullptr) {
      *error = "wal hole: first segment starts at " + std::to_string(first.start_index) + " but recovery needs " +
               std::to_string(base_index + 1) + " (base=" + std::to_string(base_index) + ", segment " + first.path + ")";
    }
    return false;
  }
  return true;
}

auto WalLog::FailRecovery(const std::string &reason, std::string *error) -> bool {
  recovery_diag_.contiguous = false;
  recovery_diag_.error = reason;
  if (error != nullptr) {
    *error = reason;
  }
  Logger::Event(LogLevel::kError, "wal_recover_reject", {{"reason", reason}});
  return false;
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
    // 方向一 C4：这是恢复允许的**唯一**截断点（尾部）；记录被截掉多少字节必须可观测。
    std::error_code size_error;
    const auto old_size = std::filesystem::file_size(segment.path, size_error);
    if (TruncateFile(file, offset)) {
      std::fflush(file);
      SyncFile(file);
      if (!size_error && old_size > offset) {
        const auto dropped = static_cast<std::uint64_t>(old_size - offset);
        recovery_diag_.truncated_bytes += dropped;
        recovery_diag_.truncated_segments++;
        // "记录 CRC 错截断到前一条并记录"：合法路径也要留证据（不静默丢数据）。
        Logger::Event(LogLevel::kWarn, "wal_torn_tail",
                      {{"segment", segment.path},
                       {"records", std::to_string(count)},
                       {"dropped_bytes", std::to_string(dropped)}});
      }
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
  recovery_diag_.base_index = base_index_;
  recovery_diag_.segments = segments_.size();
  recovery_diag_.records_recovered = 0;
  recovery_diag_.contiguous = true;
  recovery_diag_.error.clear();
  int expected_index = base_index_ + 1;
  for (std::size_t i = 0; i < segments_.size(); ++i) {
    auto &segment = segments_[i];
    const bool is_last = (i + 1 == segments_.size());
    std::vector<WalEntry> segment_entries;
    if (!ScanSegmentFile(segment, &segment_entries, is_last, error)) {
      recovery_diag_.error = error != nullptr ? *error : "cannot scan wal segment";
      return false;
    }
    total_records_ += segment.records;
    for (std::size_t j = 0; j < segment_entries.size(); ++j) {
      const int index = segment.start_index + static_cast<int>(j);
      if (index <= base_index_) {
        continue;  // 已经被快照覆盖
      }
      // 方向一 C4：从 snapshot+1 开始扫描，采集到的每一条都必须是**紧接着**的上一条
      // （第一条紧接 base）。这里用隐式下标显式重建期望序列：任何缺段/空洞/重叠都会
      // 在这一步暴露，绝不静默把后面的记录接到前面（那会让整段日志错位）。
      if (index != expected_index) {
        recovery_diag_.contiguous = false;
        recovery_diag_.error = "wal index hole: recovered index " + std::to_string(index) + " but expected " +
                               std::to_string(expected_index) + " (base=" + std::to_string(base_index_) +
                               ", segment " + segment.path + ")";
        Logger::Event(LogLevel::kError, "wal_recover_reject", {{"reason", recovery_diag_.error}});
        if (error != nullptr) {
          *error = recovery_diag_.error;
        }
        return false;
      }
      entries->push_back(std::move(segment_entries[j]));
      expected_index++;
    }
  }
  // 尾部为空时上面的逐条检查不会触发：仍然要校验"第一段覆盖到 base+1"（缺段）与段链。
  if (!ValidateSegmentLayout(base_index_, error)) {
    recovery_diag_.contiguous = false;
    recovery_diag_.error = error != nullptr ? *error : "wal layout invalid";
    Logger::Event(LogLevel::kError, "wal_recover_reject",
                  {{"reason", recovery_diag_.error}, {"base", std::to_string(base_index_)}});
    return false;
  }
  // `Recover` 不解释 term（term 单调性由 RaftNode 的恢复流程校验，因为 base_term 只在
  // 那一层可见）；这里保证 WAL 物理顺序 → 逻辑下标连续（无空洞/无重叠）。
  recovery_diag_.records_recovered = entries->size();
  if (!OpenActive(error)) {
    recovery_diag_.error = error != nullptr ? *error : "cannot open active segment";
    return false;
  }
  return true;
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
  // 方向一 P0-1：这里的删除同样不能静默忽略——残留的"更靠后"的段会在下次恢复时
  // 与已截断的目标段对不上（段链 hole），因此失败直接返回 false 交给上层处理。
  for (std::size_t i = target + 1; i < segments_.size(); ++i) {
    const auto bytes = FileSize(segments_[i].path);
    if (!RemoveSegmentFile(segments_[i].path, "rewind", error)) {
      return false;
    }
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

auto WalLog::RemoveSegmentFile(const std::string &path, const char *operation, std::string *error) -> bool {
  // 方向一 P0-1（docs/整合/37 §2 P0-1 / doc35 R35-14）：删段失败是**错误**，不是可忽略的警告。
  // 旧实现 `std::filesystem::remove(..., ignored)` 把 error_code 丢掉：Windows 上旧段被杀毒/
  // 索引器/其它进程短暂持有（sharing violation）删不掉时，Reset 仍会继续创建 base+1 的新段，
  // 磁盘上"旧段 + 新段"并存 → 下次恢复在段链校验（ValidateSegmentChain）里判 wal hole 并
  // 拒绝启动，二次重启也起不来。这里复用 filesystem_retry 的有限重试（Windows 5 次、
  // 10/20/30/40ms 递增退避；POSIX 保持单次调用语义），仍失败则返回 false + error。
  if (test_remove_failure_hook_ != nullptr && test_remove_failure_hook_(path)) {
    const std::string reason =
        "cannot remove wal segment during " + std::string(operation) + ": " + path + ": injected remove failure";
    if (error != nullptr) {
      *error = reason;
    }
    Logger::Event(LogLevel::kError, "wal_segment_remove_failed",
                  {{"operation", operation}, {"segment", path}, {"error", "injected"}});
    return false;
  }
  std::error_code remove_error;
  // remove_all 对普通文件等价 remove（段文件就是普通文件）；对目录是递归删除，语义也更安全。
  if (file::RemoveAllWithRetry(std::filesystem::path(path), &remove_error)) {
    return true;
  }
  const std::string reason =
      "cannot remove wal segment during " + std::string(operation) + ": " + path + ": " + remove_error.message();
  if (error != nullptr) {
    *error = reason;
  }
  Logger::Event(LogLevel::kError, "wal_segment_remove_failed",
                {{"operation", operation}, {"segment", path}, {"error", remove_error.message()}});
  return false;
}

auto WalLog::Reset(std::string *error) -> bool {
  CloseActive();
  // 方向一 P0-1：先把旧段**全部**删干净，再创建新段。任何一个旧段删不掉都直接返回失败：
  // 绝不继续 CreateSegment（那会在磁盘上留下"旧段 + 新段"的 wal hole），也绝不静默清空
  // 内存段表假装成功。调用方（RaftNode 恢复 rebase / 安装快照）收到 false 后必须 FENCE
  // 或拒绝安装；本函数返回后磁盘上至多只剩"旧段链的一个前缀"，仍是连续的，重启可恢复。
  for (const auto &segment : segments_) {
    if (!RemoveSegmentFile(segment.path, "reset", error)) {
      return false;
    }
  }
  segments_.clear();
  total_records_ = 0;
  tracked_bytes_ = 0;
  tracked_segments_ = 0;
  // 方向一 C4 / doc34 I-5：旧段已全部删除、新段尚未建立（"半重置"最危险的窗口）。
  NotifyTestReset(WalLogTestStage::kResetSegmentsRemoved);
  if (!CreateSegment(base_index_ + 1, error)) {
    return false;
  }
  // 方向一 C4 / doc34 I-5：新段已建立（已 fsync）、CURRENT manifest 尚未更新。
  NotifyTestReset(WalLogTestStage::kResetNewSegmentCreated);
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
      const auto bytes = FileSize(segment.path);
      // 方向一 P0-1：删旧段失败不得静默忽略（Retry 见 RemoveSegmentFile），
      // 失败时 base/manifest 不前移，上层会收到 false 并拒绝这次回收。
      if (!RemoveSegmentFile(segment.path, "truncate", error)) {
        return false;
      }
      tracked_bytes_ -= std::min<std::uint64_t>(tracked_bytes_.load(), bytes);
      total_records_ -= segment.records;
      continue;
    }
    kept.push_back(segment);
  }
  // 方向一 C4 / doc34 S-5：部分旧段已从磁盘删除、base/manifest 尚未更新
  // （崩溃后以"快照 base + 目录真实段"恢复；manifest 只提供 base_index，不提供段列表）。
  NotifyTestReset(WalLogTestStage::kTruncateSegmentsRemoved);
  segments_ = std::move(kept);
  tracked_segments_ = segments_.size();
  base_index_ = new_base;
  return SaveManifest(error);
}

auto WalLog::SizeBytes() const -> std::uint64_t { return tracked_bytes_.load(std::memory_order_relaxed); }

}  // namespace bustub::replication
