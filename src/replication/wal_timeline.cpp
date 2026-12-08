//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_timeline.cpp
//
// Identification: src/replication/wal_timeline.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/wal_timeline.h"

#include <algorithm>
#include <chrono>  // NOLINT
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <utility>

#include "replication/file_util.h"

namespace bustub::replication {

namespace {

/** 扫描报告最多保留多少条诊断文本（避免坏文件把内存撑大）。 */
constexpr std::size_t kMaxReportErrors = 8;

/** 去掉行首尾空白（含 `\r`，兼容 Windows 换行）。 */
auto TrimLine(const std::string &line) -> std::string {
  const auto begin = line.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return "";
  }
  const auto end = line.find_last_not_of(" \t\r\n");
  return line.substr(begin, end - begin + 1);
}

void AddReportError(WalTimelineScanReport *report, std::string message) {
  if (report == nullptr) {
    return;
  }
  if (report->errors.size() < kMaxReportErrors) {
    report->errors.push_back(std::move(message));
  }
}

/**
 * 从一行里抠出 `"key":<int>`（不依赖 JSON 库：本仓库没有 JSON 依赖，时间线只写三个
 * 整数，手写解析足够；字段顺序无关，未知字段忽略，便于以后加字段不破坏旧文件）。
 */
auto ExtractIntField(const std::string &line, const char *key, std::int64_t *value) -> bool {
  const std::string needle = std::string("\"") + key + "\"";
  auto position = line.find(needle);
  if (position == std::string::npos) {
    return false;
  }
  position += needle.size();
  while (position < line.size() && std::isspace(static_cast<unsigned char>(line[position])) != 0) {
    position++;
  }
  if (position >= line.size() || line[position] != ':') {
    return false;
  }
  position++;
  while (position < line.size() && std::isspace(static_cast<unsigned char>(line[position])) != 0) {
    position++;
  }
  bool negative = false;
  if (position < line.size() && (line[position] == '-' || line[position] == '+')) {
    negative = line[position] == '-';
    position++;
  }
  const auto digits_begin = position;
  std::int64_t parsed = 0;
  const auto max_value = std::numeric_limits<std::int64_t>::max();
  while (position < line.size() && std::isdigit(static_cast<unsigned char>(line[position])) != 0) {
    const auto digit = static_cast<std::int64_t>(line[position] - '0');
    if (parsed > (max_value - digit) / 10) {
      return false;  // 溢出：按损坏行处理，绝不静默截断成另一个数
    }
    parsed = parsed * 10 + digit;
    position++;
  }
  if (position == digits_begin) {
    return false;
  }
  *value = negative ? -parsed : parsed;
  return true;
}

/** 解析一行 JSONL；三个字段缺一不可（多余的未知字段允许，向前兼容）。 */
auto ParseRecordLine(const std::string &line, WalTimelineRecord *record) -> bool {
  if (line.empty() || line.front() != '{' || line.back() != '}') {
    return false;
  }
  return ExtractIntField(line, "index", &record->index) && ExtractIntField(line, "term", &record->term) &&
         ExtractIntField(line, "ts_ms", &record->ts_ms);
}

/** 序列化一行（不含换行）。 */
auto FormatRecordLine(const WalTimelineRecord &record) -> std::string {
  return "{\"index\":" + std::to_string(record.index) + ",\"term\":" + std::to_string(record.term) +
         ",\"ts_ms\":" + std::to_string(record.ts_ms) + "}";
}

}  // namespace

auto ValidateTimelineText(const std::string &text, WalTimelineFileInfo *info, std::string *error) -> bool {
  WalTimelineFileInfo parsed;
  std::int64_t last_index = 0;
  std::int64_t last_ts = std::numeric_limits<std::int64_t>::min();
  std::size_t line_number = 0;
  std::size_t position = 0;
  auto fail = [&](const std::string &detail) {
    if (error != nullptr) {
      *error = "corrupt wal timeline line " + std::to_string(line_number) + ": " + detail;
    }
    return false;
  };
  while (position < text.size()) {
    const auto newline = text.find('\n', position);
    const std::string raw = newline == std::string::npos ? text.substr(position) : text.substr(position, newline - position);
    position = newline == std::string::npos ? text.size() : newline + 1;
    line_number++;
    const auto line = TrimLine(raw);  // 去掉 `\r` 与首尾空白（兼容 CRLF）
    if (line.empty()) {
      continue;  // 空行不改变语义（末尾换行/手工整理都允许）
    }
    WalTimelineRecord record;
    if (!ParseRecordLine(line, &record)) {
      return fail("expected a JSON object with integer index/term/ts_ms fields");
    }
    if (record.index < 1) {
      return fail("index must be positive");
    }
    if (parsed.records != 0 && record.index <= last_index) {
      return fail("index must be strictly increasing (previous index is " + std::to_string(last_index) + ")");
    }
    if (record.ts_ms < last_ts) {
      return fail("ts_ms must be non-decreasing (previous ts_ms is " + std::to_string(last_ts) + ")");
    }
    if (parsed.records == 0) {
      parsed.first_index = record.index;
    }
    parsed.last_index = record.index;
    parsed.records++;
    last_index = record.index;
    last_ts = record.ts_ms;
  }
  parsed.bytes = static_cast<std::uint64_t>(text.size());
  if (info != nullptr) {
    *info = parsed;
  }
  return true;
}

WalTimeline::WalTimeline(std::string path, bool fsync) : path_(std::move(path)), fsync_(fsync) {}

WalTimeline::~WalTimeline() {
  std::scoped_lock lock(mutex_);
  CloseLocked();
}

auto WalTimeline::PathForWalDir(const std::string &wal_dir) -> std::string {
  if (wal_dir.empty()) {
    return kTimelineFileName;
  }
  return (std::filesystem::path(wal_dir) / kTimelineFileName).string();
}

auto WalTimeline::NowMs() -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

void WalTimeline::CloseLocked() {
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

auto WalTimeline::EnsureOpenLocked(std::string *error) -> bool {
  if (file_ != nullptr) {
    return true;
  }
  file_ = std::fopen(path_.c_str(), "ab");
  if (file_ == nullptr) {
    const auto message = "cannot open wal timeline for append: " + path_;
    last_error_ = message;
    if (error != nullptr) {
      *error = message;
    }
    return false;
  }
  return true;
}

auto WalTimeline::Open(std::string *error) -> bool {
  std::scoped_lock lock(mutex_);
  CloseLocked();
  records_.clear();
  last_report_ = WalTimelineScanReport{};
  if (path_.empty()) {
    const std::string message = "wal timeline path is empty";
    last_error_ = message;
    error_count_++;
    if (error != nullptr) {
      *error = message;
    }
    return false;
  }
  const auto parent = std::filesystem::path(path_).parent_path();
  if (!parent.empty()) {
    std::error_code create_error;
    std::filesystem::create_directories(parent, create_error);
    if (create_error) {
      const std::string message = "cannot create wal timeline directory " + parent.string() + ": " +
                                  create_error.message();
      last_error_ = message;
      error_count_++;
      if (error != nullptr) {
        *error = message;
      }
      return false;
    }
  }
  std::vector<WalTimelineRecord> loaded;
  WalTimelineScanReport report;
  std::string load_error;
  if (!LoadLocked(&loaded, &report, &load_error)) {
    last_error_ = load_error;
    error_count_++;
    if (error != nullptr) {
      *error = load_error;
    }
    return false;
  }
  records_ = std::move(loaded);
  last_report_ = std::move(report);
  if (!EnsureOpenLocked(error)) {
    error_count_++;
    return false;
  }
  return true;
}

auto WalTimeline::LoadLocked(std::vector<WalTimelineRecord> *records, WalTimelineScanReport *report,
                             std::string *error) -> bool {
  records->clear();
  *report = WalTimelineScanReport{};
  std::ifstream input(path_, std::ios::in | std::ios::binary);
  if (!input) {
    std::error_code exists_error;
    const bool exists = std::filesystem::exists(path_, exists_error);
    if (!exists || exists_error) {
      return true;  // 文件还不存在：空时间线（首次 append 时创建）
    }
    if (error != nullptr) {
      *error = "cannot open wal timeline for read: " + path_;
    }
    return false;
  }
  const std::string content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  input.close();

  std::int64_t last_index = std::numeric_limits<std::int64_t>::min();
  std::int64_t last_ts = std::numeric_limits<std::int64_t>::min();
  std::size_t line_number = 0;
  std::size_t position = 0;
  std::size_t last_newline_end = 0;
  bool has_tail = false;
  bool tail_parse_ok = false;
  while (position < content.size()) {
    const auto newline = content.find('\n', position);
    std::string raw;
    if (newline == std::string::npos) {
      raw = content.substr(position);
      position = content.size();
      has_tail = true;
    } else {
      raw = content.substr(position, newline - position);
      position = newline + 1;
      last_newline_end = position;
    }
    line_number++;
    report->total_lines++;
    const auto line = TrimLine(raw);
    if (line.empty()) {
      report->blank_lines++;
      if (has_tail && newline == std::string::npos) {
        tail_parse_ok = false;
      }
      continue;
    }
    WalTimelineRecord record;
    const bool parsed = ParseRecordLine(line, &record);
    if (has_tail && newline == std::string::npos) {
      tail_parse_ok = parsed;
    }
    if (!parsed) {
      report->corrupt_lines++;
      AddReportError(report, "corrupt line " + std::to_string(line_number));
      continue;
    }
    if (record.index == last_index) {
      report->duplicate_index++;
      AddReportError(report, "duplicate index " + std::to_string(record.index) + " at line " +
                                 std::to_string(line_number));
      continue;
    }
    if (record.index < last_index) {
      report->non_monotonic++;
      AddReportError(report, "non-monotonic index " + std::to_string(record.index) + " at line " +
                                 std::to_string(line_number));
      continue;
    }
    if (record.ts_ms < last_ts) {
      // 墙上时钟回拨/手工编辑过：内存索引抬高到下一条，保证二分查找前提（文件不改）。
      record.ts_ms = last_ts;
    }
    last_index = record.index;
    last_ts = record.ts_ms;
    report->valid_records++;
    records->push_back(record);
  }

  if (!content.empty() && content.back() != '\n') {
    // 末尾缺换行：可解析 → 补一个换行（否则后续 append 会和它粘成一行）；
    // 解析不了（崩溃写了半行）→ 截掉这半个记录，文件恢复成"最后一个完整行"结尾。
    if (tail_parse_ok) {
      std::ofstream append_file(path_, std::ios::out | std::ios::app | std::ios::binary);
      append_file.put('\n');
      append_file.flush();
    } else {
      std::error_code resize_error;
      std::filesystem::resize_file(path_, last_newline_end, resize_error);
      if (resize_error) {
        AddReportError(report, "cannot truncate torn tail: " + resize_error.message());
      }
    }
  }
  return true;
}

auto WalTimeline::Load(std::vector<WalTimelineRecord> *records, std::string *error) -> bool {
  std::scoped_lock lock(mutex_);
  std::vector<WalTimelineRecord> loaded;
  WalTimelineScanReport report;
  if (!LoadLocked(&loaded, &report, error)) {
    return false;
  }
  records_ = std::move(loaded);
  last_report_ = std::move(report);
  if (records != nullptr) {
    *records = records_;
  }
  return true;
}

auto WalTimeline::Scan(std::vector<WalTimelineRecord> *records, WalTimelineScanReport *report, std::string *error)
    -> bool {
  std::scoped_lock lock(mutex_);
  std::vector<WalTimelineRecord> loaded;
  WalTimelineScanReport scanned;
  if (!LoadLocked(&loaded, &scanned, error)) {
    return false;
  }
  records_ = std::move(loaded);
  last_report_ = scanned;
  if (report != nullptr) {
    *report = std::move(scanned);
  }
  if (records != nullptr) {
    *records = records_;
  }
  return true;
}

auto WalTimeline::Append(const WalTimelineRecord &record, std::string *error) -> bool {
  std::scoped_lock lock(mutex_);
  return AppendLocked(record, error);
}

auto WalTimeline::Append(std::int64_t index, std::int64_t term, std::int64_t ts_ms, std::string *error) -> bool {
  WalTimelineRecord record;
  record.index = index;
  record.term = term;
  record.ts_ms = ts_ms;
  return Append(record, error);
}

auto WalTimeline::AppendLocked(const WalTimelineRecord &record, std::string *error) -> bool {
  auto fail = [&](const std::string &message) {
    last_error_ = message;
    error_count_++;
    if (error != nullptr) {
      *error = message;
    }
    return false;
  };
  if (!EnsureOpenLocked(error)) {
    error_count_++;
    return false;
  }
  WalTimelineRecord stored = record;
  if (!records_.empty()) {
    const auto &last = records_.back();
    if (stored.index == last.index) {
      return fail("duplicate index " + std::to_string(stored.index) + " (last timeline index is the same)");
    }
    if (stored.index < last.index) {
      return fail("non-monotonic index " + std::to_string(stored.index) + " (last timeline index is " +
                  std::to_string(last.index) + ")");
    }
    if (stored.ts_ms < last.ts_ms) {
      stored.ts_ms = last.ts_ms;  // 时钟回拨：抬到上一条，保持 ts 非降序
    }
  }
  const auto line = FormatRecordLine(stored) + "\n";
  if (std::fwrite(line.data(), 1, line.size(), file_) != line.size() || std::fflush(file_) != 0) {
    CloseLocked();
    return fail("wal timeline write failed: " + path_);
  }
  if (fsync_ && !file::SyncFile(file_)) {
    // 记录已经写进文件（只是不保证落盘）：仍更新内存索引，避免下一条撞 index；
    // 但按"未完全成功"计数并告警（sidecar 失败绝不回滚 WAL 提交）。
    records_.push_back(stored);
    return fail("wal timeline fsync failed: " + path_);
  }
  records_.push_back(stored);
  append_count_++;
  return true;
}

auto WalTimeline::TruncateAfter(std::int64_t max_index, std::string *error) -> bool {
  std::scoped_lock lock(mutex_);
  std::size_t keep = 0;
  while (keep < records_.size() && records_[keep].index <= max_index) {
    keep++;
  }
  if (keep == records_.size()) {
    return true;  // 没有超出的尾部
  }
  std::string content;
  content.reserve(keep * 48);
  for (std::size_t index = 0; index < keep; index++) {
    content += FormatRecordLine(records_[index]);
    content += '\n';
  }
  CloseLocked();  // Windows 上不能 rename 一个仍打开的文件
  if (!file::WriteFileAtomic(path_, content)) {
    const auto message = "cannot rewrite wal timeline after truncate: " + path_;
    last_error_ = message;
    error_count_++;
    if (error != nullptr) {
      *error = message;
    }
    std::string reopen_error;
    EnsureOpenLocked(&reopen_error);  // 尽力恢复：旧文件还在，继续以旧尾部追加（会撞 index → 只告警）
    return false;
  }
  records_.resize(keep);
  last_report_ = WalTimelineScanReport{};
  if (!EnsureOpenLocked(error)) {
    error_count_++;
    return false;
  }
  return true;
}

auto WalTimeline::LookupRecordAtOrBefore(std::int64_t ts_ms, WalTimelineRecord *record) const -> bool {
  std::scoped_lock lock(mutex_);
  if (records_.empty()) {
    return false;
  }
  const auto it = std::upper_bound(records_.begin(), records_.end(), ts_ms,
                                   [](std::int64_t ts, const WalTimelineRecord &candidate) {
                                     return ts < candidate.ts_ms;
                                   });
  if (it == records_.begin()) {
    return false;  // 所有记录都晚于 ts_ms
  }
  if (record != nullptr) {
    *record = *(it - 1);
  }
  return true;
}

auto WalTimeline::LookupIndexAtOrBefore(std::int64_t ts_ms, std::int64_t *index) const -> bool {
  WalTimelineRecord record;
  if (!LookupRecordAtOrBefore(ts_ms, &record)) {
    return false;
  }
  if (index != nullptr) {
    *index = record.index;
  }
  return true;
}

auto WalTimeline::LastRecord(WalTimelineRecord *record) const -> bool {
  std::scoped_lock lock(mutex_);
  if (records_.empty()) {
    return false;
  }
  if (record != nullptr) {
    *record = records_.back();
  }
  return true;
}

auto WalTimeline::Size() const -> std::size_t {
  std::scoped_lock lock(mutex_);
  return records_.size();
}

auto WalTimeline::Empty() const -> bool {
  std::scoped_lock lock(mutex_);
  return records_.empty();
}

auto WalTimeline::Path() const -> const std::string & { return path_; }

auto WalTimeline::FsyncEnabled() const -> bool {
  std::scoped_lock lock(mutex_);
  return fsync_;
}

void WalTimeline::SetFsyncEnabled(bool enabled) {
  std::scoped_lock lock(mutex_);
  fsync_ = enabled;
}

auto WalTimeline::AppendCount() const -> std::uint64_t {
  std::scoped_lock lock(mutex_);
  return append_count_;
}

auto WalTimeline::ErrorCount() const -> std::uint64_t {
  std::scoped_lock lock(mutex_);
  return error_count_;
}

auto WalTimeline::LastError() const -> std::string {
  std::scoped_lock lock(mutex_);
  return last_error_;
}

auto WalTimeline::LastScanReport() const -> WalTimelineScanReport {
  std::scoped_lock lock(mutex_);
  return last_report_;
}

}  // namespace bustub::replication
