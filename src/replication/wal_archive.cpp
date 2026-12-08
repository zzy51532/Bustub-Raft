//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_archive.cpp
//
// Identification: src/replication/wal_archive.cpp
//
// Phase 6：WAL 归档目录的只读读取/校验 + manifest + 对象存储搬运。
// 盘上格式的"单一实现"仍是 `wal_log.cpp`（段头）与 `wal_record.cpp`（记录），
// 本文件只按同样的字节布局做**严格解析**，不写 `WalLog`、不改 disk 格式：
//   - 段头 20B：magic 'WLS1'(0x31534C57) / version 1 / reserved 3 / start_index 4
//               / base_term 4 / header_crc32 4（覆盖前 16B）；
//   - 段内记录：`wal_record.h` 的 24B 头 + payload + CRC32（格式 'WALR'）。
//
//===----------------------------------------------------------------------===//

#include "replication/wal_archive.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "replication/byte_order.h"
#include "replication/crc32.h"
#include "replication/file_util.h"
#include "replication/object_store.h"
#include "replication/wal_record.h"

namespace bustub::replication::wal_archive {

namespace {

namespace fs = std::filesystem;

/** 单个段文件的读取上限（防御性；默认段大小 64 MiB，1 GiB 足够宽松）。 */
constexpr std::uint64_t kMaxSegmentBytes = 1ULL << 30;
/** manifest 读取上限（几十行级别；256 KiB 足够宽松）。 */
constexpr std::uint64_t kMaxManifestBytes = 256ULL * 1024ULL;
/** 归档记录下标上限（int32 范围，与 DSH 侧 Raft index 一致）。 */
constexpr std::int64_t kMaxIndex = std::numeric_limits<std::int32_t>::max();

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

auto StartsWith(const std::string &text, const char *prefix) -> bool { return text.rfind(prefix, 0) == 0; }

auto EndsWith(const std::string &text, const std::string &suffix) -> bool {
  return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

auto IsAsciiDigit(char value) -> bool { return value >= '0' && value <= '9'; }

auto JoinPath(const std::string &dir, const std::string &name) -> std::string {
  return (fs::path(dir) / name).string();
}

/** 对象键：prefix 为空时不加分隔；否则 `<prefix>/<name>`。 */
auto JoinObjectKey(const std::string &prefix, const std::string &name) -> std::string {
  return prefix.empty() ? name : prefix + "/" + name;
}

auto HexU32(std::uint32_t value) -> std::string {
  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string text(8, '0');
  for (int index = 7; index >= 0; index--) {
    text[static_cast<std::size_t>(index)] = kHexDigits[value & 0xFU];
    value >>= 4U;
  }
  return text;
}

auto IsHexString(const std::string &text, std::size_t expected_length) -> bool {
  if (text.size() != expected_length) {
    return false;
  }
  return std::all_of(text.begin(), text.end(), [](char value) {
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') || (value >= 'A' && value <= 'F');
  });
}

auto LowerAscii(std::string text) -> std::string {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](char value) { return static_cast<char>(std::tolower(static_cast<unsigned char>(value))); });
  return text;
}

/** 解析无符号十进制（要求整串都是数字、不溢出、<= max_value）。 */
auto ParseU64(const std::string &text, std::uint64_t max_value, std::uint64_t *value) -> bool {
  if (text.empty() || text.size() > 20 || !std::all_of(text.begin(), text.end(), IsAsciiDigit)) {
    return false;
  }
  errno = 0;
  char *end = nullptr;
  const unsigned long long parsed = std::strtoull(text.c_str(), &end, 10);
  if (errno == ERANGE || end == nullptr || *end != '\0' || parsed > max_value) {
    return false;
  }
  *value = static_cast<std::uint64_t>(parsed);
  return true;
}

/** 解析 8 位 hex 的 CRC32。 */
auto ParseHexU32(const std::string &text, std::uint32_t *value) -> bool {
  if (!IsHexString(text, 8)) {
    return false;
  }
  errno = 0;
  char *end = nullptr;
  const unsigned long parsed = std::strtoul(text.c_str(), &end, 16);
  if (errno == ERANGE || end == nullptr || *end != '\0' || parsed > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  *value = static_cast<std::uint32_t>(parsed);
  return true;
}

/** 解析 `key=value` 形式的 token（key 非空、value 非空）。 */
auto SplitKeyValue(const std::string &token, std::string *key, std::string *value) -> bool {
  const auto equals = token.find('=');
  if (equals == std::string::npos || equals == 0 || equals + 1 >= token.size()) {
    return false;
  }
  *key = token.substr(0, equals);
  *value = token.substr(equals + 1);
  return true;
}

/** 按空格切分（忽略连续空格；空串 = 空列表）。 */
auto SplitSpaces(const std::string &text) -> std::vector<std::string> {
  std::vector<std::string> parts;
  std::size_t start = text.find_first_not_of(' ');
  while (start != std::string::npos) {
    const auto space = text.find(' ', start);
    if (space == std::string::npos) {
      parts.push_back(text.substr(start));
      break;
    }
    parts.push_back(text.substr(start, space - start));
    start = text.find_first_not_of(' ', space + 1);
  }
  return parts;
}

//===----------------------------------------------------------------------===//
// SHA-256（FIPS 180-4）：manifest 的整段哈希。纯实现，不引入外部依赖。
//===----------------------------------------------------------------------===//

inline auto Rotr(std::uint32_t value, int bits) -> std::uint32_t {
  return (value >> static_cast<std::uint32_t>(bits)) | (value << static_cast<std::uint32_t>(32 - bits));
}

constexpr std::array<std::uint32_t, 64> kSha256Constants = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

class Sha256 {
 public:
  void Update(const std::uint8_t *data, std::size_t length) {
    total_bytes_ += length;
    std::size_t offset = 0;
    if (buffer_size_ != 0) {
      const auto take = std::min<std::size_t>(buffer_.size() - buffer_size_, length);
      std::memcpy(buffer_.data() + buffer_size_, data, take);
      buffer_size_ += take;
      offset += take;
      if (buffer_size_ == buffer_.size()) {
        Transform(buffer_.data());
        buffer_size_ = 0;
      }
    }
    while (length - offset >= buffer_.size()) {
      Transform(data + offset);
      offset += buffer_.size();
    }
    if (offset < length) {
      std::memcpy(buffer_.data(), data + offset, length - offset);
      buffer_size_ = length - offset;
    }
  }

  auto Finish() -> std::string {
    const std::uint64_t bit_length = total_bytes_ * 8U;
    const std::uint8_t padding = 0x80U;
    Update(&padding, 1);
    const std::uint8_t zero = 0;
    while (buffer_size_ != 56) {
      Update(&zero, 1);
    }
    std::uint8_t length_bytes[8];
    for (int index = 0; index < 8; index++) {
      length_bytes[index] =
          static_cast<std::uint8_t>((bit_length >> static_cast<std::uint32_t>(56 - 8 * index)) & 0xFFU);
    }
    Update(length_bytes, sizeof(length_bytes));

    std::ostringstream out;
    out << std::hex;
    for (const auto word : state_) {
      out.width(8);
      out.fill('0');
      out << word;
    }
    return out.str();
  }

 private:
  void Transform(const std::uint8_t *block) {
    std::array<std::uint32_t, 64> schedule{};
    for (std::size_t index = 0; index < 16; index++) {
      schedule[index] = (static_cast<std::uint32_t>(block[4 * index]) << 24U) |
                        (static_cast<std::uint32_t>(block[4 * index + 1]) << 16U) |
                        (static_cast<std::uint32_t>(block[4 * index + 2]) << 8U) |
                        static_cast<std::uint32_t>(block[4 * index + 3]);
    }
    for (std::size_t index = 16; index < 64; index++) {
      const auto s0 = Rotr(schedule[index - 15], 7) ^ Rotr(schedule[index - 15], 18) ^ (schedule[index - 15] >> 3U);
      const auto s1 = Rotr(schedule[index - 2], 17) ^ Rotr(schedule[index - 2], 19) ^ (schedule[index - 2] >> 10U);
      schedule[index] = schedule[index - 16] + s0 + schedule[index - 7] + s1;
    }

    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::uint32_t e = state_[4];
    std::uint32_t f = state_[5];
    std::uint32_t g = state_[6];
    std::uint32_t h = state_[7];
    for (std::size_t index = 0; index < 64; index++) {
      const auto sum1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
      const auto choice = (e & f) ^ ((~e) & g);
      const auto temp1 = h + sum1 + choice + kSha256Constants[index] + schedule[index];
      const auto sum0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
      const auto majority = (a & b) ^ (a & c) ^ (b & c);
      const auto temp2 = sum0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
  }

  std::array<std::uint32_t, 8> state_ = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                        0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  std::array<std::uint8_t, 64> buffer_{};
  std::size_t buffer_size_{0};
  std::uint64_t total_bytes_{0};
};

//===----------------------------------------------------------------------===//
// 文件读取
//===----------------------------------------------------------------------===//

auto ReadFileBytes(const std::string &path, std::vector<char> *data, std::string *error) -> bool {
  std::error_code fs_error;
  const auto size = fs::file_size(fs::path(path), fs_error);
  if (fs_error) {
    SetError(error, "cannot stat file '" + path + "': " + fs_error.message());
    return false;
  }
  if (size > kMaxSegmentBytes) {
    SetError(error, "file is larger than the " + std::to_string(kMaxSegmentBytes) + " byte archive limit: " + path);
    return false;
  }
  data->assign(static_cast<std::size_t>(size), '\0');
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    SetError(error, "cannot open file: " + path);
    return false;
  }
  if (size != 0) {
    input.read(data->data(), static_cast<std::streamsize>(size));
    if (!input || static_cast<std::uint64_t>(input.gcount()) != size) {
      data->clear();
      SetError(error, "short read: " + path);
      return false;
    }
  }
  return true;
}

/** manifest 文本读取（上限 kMaxManifestBytes）。 */
auto ReadTextFile(const std::string &path, std::string *text, std::string *error) -> bool {
  std::error_code fs_error;
  const auto size = fs::file_size(fs::path(path), fs_error);
  if (fs_error) {
    SetError(error, "cannot stat file '" + path + "': " + fs_error.message());
    return false;
  }
  if (size > kMaxManifestBytes) {
    SetError(error, "manifest is larger than the " + std::to_string(kMaxManifestBytes) + " byte limit: " + path);
    return false;
  }
  text->assign(static_cast<std::size_t>(size), '\0');
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    SetError(error, "cannot open file: " + path);
    return false;
  }
  if (size != 0) {
    input.read(text->data(), static_cast<std::streamsize>(size));
    if (!input || static_cast<std::uint64_t>(input.gcount()) != size) {
      text->clear();
      SetError(error, "short read: " + path);
      return false;
    }
  }
  return true;
}

auto FileExists(const std::string &path, bool *exists, std::string *error) -> bool {
  std::error_code fs_error;
  *exists = fs::exists(fs::path(path), fs_error);
  if (fs_error) {
    SetError(error, "cannot stat file '" + path + "': " + fs_error.message());
    return false;
  }
  return true;
}

//===----------------------------------------------------------------------===//
// 段文件命名（与 `WalLog::CreateSegment` 完全一致：wal-<9 位零填充>.log）
//===----------------------------------------------------------------------===//

auto FormatSegmentFileName(std::uint32_t start_index) -> std::string {
  std::ostringstream name;
  name << kSegmentFilePrefix;
  name.width(9);
  name.fill('0');
  name << start_index;
  name << kSegmentFileSuffix;
  return name.str();
}

/**
 * 解析并校验段文件名：必须正好是 `WalLog` 会写出的名字（`wal-` + 至少 9 位
 * 零填充的十进制 start_index + `.log`）。不合法直接报错，避免把"跑错目录的
 * 垃圾文件"当成段静默忽略。
 */
auto ParseSegmentFileName(const std::string &name, std::uint32_t *start_index, std::string *error) -> bool {
  const std::string prefix = kSegmentFilePrefix;
  const std::string suffix = kSegmentFileSuffix;
  if (!StartsWith(name, kSegmentFilePrefix) || !EndsWith(name, suffix) ||
      name.size() <= prefix.size() + suffix.size()) {
    SetError(error, "bad segment file name (expected wal-<start_index>.log): " + name);
    return false;
  }
  const auto digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
  std::uint64_t parsed = 0;
  if (!ParseU64(digits, static_cast<std::uint64_t>(kMaxIndex), &parsed)) {
    SetError(error, "bad segment file name (start_index is not a valid int32): " + name);
    return false;
  }
  const auto value = static_cast<std::uint32_t>(parsed);
  if (name != FormatSegmentFileName(value)) {
    SetError(error, "non-canonical segment file name (expected " + FormatSegmentFileName(value) + "): " + name);
    return false;
  }
  *start_index = value;
  return true;
}

//===----------------------------------------------------------------------===//
// manifest 序列化/解析
//===----------------------------------------------------------------------===//

/** 把时间线文件字节解析成 manifest 指纹（严格校验；任何坏行都拒绝）。 */
auto BuildTimelineInfo(const std::string &context, const std::vector<char> &content, TimelineInfo *info,
                       std::string *error) -> bool {
  WalTimelineFileInfo file_info;
  const std::string text(content.begin(), content.end());
  std::string validate_error;
  if (!ValidateTimelineText(text, &file_info, &validate_error)) {
    SetError(error, validate_error + " (" + context + ")");
    return false;
  }
  if (file_info.first_index < 0 || file_info.last_index < 0 || file_info.first_index > kMaxIndex ||
      file_info.last_index > kMaxIndex) {
    SetError(error, "corrupt wal timeline index range [" + std::to_string(file_info.first_index) + ", " +
                        std::to_string(file_info.last_index) + "] is outside the int32 raft index range (" +
                        context + ")");
    return false;
  }
  TimelineInfo parsed;
  parsed.file = kTimelineFileName;
  parsed.bytes = static_cast<std::uint64_t>(content.size());
  parsed.crc32 = Crc32(content.data(), content.size());
  parsed.records = file_info.records;
  parsed.first_index = static_cast<int>(file_info.first_index);
  parsed.last_index = static_cast<int>(file_info.last_index);
  parsed.sha256 = Sha256Hex(content.data(), content.size());
  *info = std::move(parsed);
  return true;
}

/**
 * 读归档目录里的 `wal_timeline.jsonl`（若存在）并严格校验，回填指纹。
 * `exists=false` = 该归档集合不含 timeline（不是错误；PITR target-time 会明确报错）。
 */
auto ReadArchiveTimeline(const std::string &archive_dir, bool *exists, std::vector<char> *content, TimelineInfo *info,
                         std::string *error) -> bool {
  *exists = false;
  const auto path = JoinPath(archive_dir, kTimelineFileName);
  std::error_code fs_error;
  const auto status = fs::symlink_status(fs::path(path), fs_error);
  if (fs_error) {
    if (fs_error == std::errc::no_such_file_or_directory) {
      return true;  // 该归档集合没有 timeline（不是错误）
    }
    SetError(error, "cannot stat wal timeline '" + path + "': " + fs_error.message());
    return false;
  }
  if (!fs::exists(status)) {
    return true;
  }
  if (!fs::is_regular_file(status)) {
    SetError(error, "wal timeline is not a regular file: " + path);
    return false;
  }
  if (!ReadFileBytes(path, content, error)) {
    return false;
  }
  if (!BuildTimelineInfo(path, *content, info, error)) {
    return false;
  }
  *exists = true;
  return true;
}

auto FormatTimelineLine(const TimelineInfo &timeline) -> std::string {
  std::ostringstream out;
  out << "timeline=" << timeline.file << " bytes=" << timeline.bytes << " crc32=" << HexU32(timeline.crc32)
      << " records=" << timeline.records << " first_index=" << timeline.first_index
      << " last_index=" << timeline.last_index << " sha256=" << timeline.sha256 << "\n";
  return out.str();
}

/** 解析一行 `timeline=...`（字段顺序固定，与 FormatTimelineLine 对称）。 */
auto ParseManifestTimelineLine(const std::string &line, TimelineInfo *timeline, std::string *error) -> bool {
  static const std::string kLinePrefix = "timeline=";
  const auto tokens = SplitSpaces(line.substr(kLinePrefix.size()));
  if (tokens.size() != 7) {
    SetError(error, "manifest: bad timeline line (expected 7 space-separated fields): " + line);
    return false;
  }
  static constexpr const char *kFieldKeys[6] = {"bytes", "crc32", "records", "first_index", "last_index", "sha256"};
  std::string values[6];
  for (std::size_t index = 0; index < 6; index++) {
    std::string key;
    if (!SplitKeyValue(tokens[index + 1], &key, &values[index]) || key != kFieldKeys[index]) {
      SetError(error,
               "manifest: bad timeline field '" + tokens[index + 1] + "' (expected " + kFieldKeys[index] + "=...)");
      return false;
    }
  }
  if (tokens[0].find('=') != std::string::npos || tokens[0] != kTimelineFileName) {
    SetError(error, "manifest: bad timeline file name '" + tokens[0] + "' (expected " + kTimelineFileName + ")");
    return false;
  }

  TimelineInfo parsed;
  parsed.file = tokens[0];
  std::uint64_t number = 0;
  if (!ParseU64(values[0], std::numeric_limits<std::uint64_t>::max(), &number)) {
    SetError(error, "manifest: bad timeline bytes: " + values[0]);
    return false;
  }
  parsed.bytes = number;
  if (!ParseHexU32(values[1], &parsed.crc32)) {
    SetError(error, "manifest: bad timeline crc32 (expected 8 hex chars): " + values[1]);
    return false;
  }
  if (!ParseU64(values[2], std::numeric_limits<std::uint64_t>::max(), &number)) {
    SetError(error, "manifest: bad timeline records count: " + values[2]);
    return false;
  }
  parsed.records = number;
  if (!ParseU64(values[3], static_cast<std::uint64_t>(kMaxIndex), &number) || number > kMaxIndex) {
    SetError(error, "manifest: bad timeline first_index: " + values[3]);
    return false;
  }
  parsed.first_index = static_cast<int>(number);
  if (!ParseU64(values[4], static_cast<std::uint64_t>(kMaxIndex), &number) || number > kMaxIndex) {
    SetError(error, "manifest: bad timeline last_index: " + values[4]);
    return false;
  }
  parsed.last_index = static_cast<int>(number);
  if (!IsHexString(values[5], 64)) {
    SetError(error, "manifest: bad timeline sha256 (expected 64 hex chars)");
    return false;
  }
  parsed.sha256 = LowerAscii(values[5]);

  if (parsed.records == 0) {
    // 空时间线（没有记录）允许非 0 字节（例如只有空行/换行的文件）；index 范围必须为 0。
    if (parsed.first_index != 0 || parsed.last_index != 0) {
      SetError(error, "manifest: an empty timeline must have index_range [0, 0]");
      return false;
    }
  } else if (parsed.bytes == 0 || parsed.first_index < 1 || parsed.last_index < parsed.first_index) {
    SetError(error, "manifest: non-empty timeline must have bytes>0 and a valid index range");
    return false;
  }
  *timeline = std::move(parsed);
  return true;
}

auto FormatManifest(const Manifest &manifest) -> std::string {
  std::ostringstream out;
  out << "format=" << manifest.format << "\n";
  out << "segment_count=" << manifest.segments.size() << "\n";
  out << "first_index=" << manifest.first_index << "\n";
  out << "last_index=" << manifest.last_index << "\n";
  out << "total_bytes=" << manifest.total_bytes << "\n";
  if (manifest.has_timeline) {
    out << FormatTimelineLine(manifest.timeline);
  }
  for (const auto &segment : manifest.segments) {
    out << "segment=" << segment.file << " start_index=" << segment.start_index << " last_index=" << segment.last_index
        << " records=" << segment.record_count << " base_term=" << segment.base_term << " bytes=" << segment.bytes
        << " crc32=" << HexU32(segment.crc32) << " sha256=" << segment.sha256 << "\n";
  }
  return out.str();
}

/** 解析一行 `segment=...`（字段顺序固定，与 FormatManifest 对称）。 */
auto ParseManifestSegmentLine(const std::string &line, SegmentInfo *segment, std::string *error) -> bool {
  static const std::string kLinePrefix = "segment=";
  if (!StartsWith(line, "segment=")) {
    SetError(error, "manifest: not a segment line: " + line);
    return false;
  }
  const auto tokens = SplitSpaces(line.substr(kLinePrefix.size()));
  if (tokens.size() != 8) {
    SetError(error, "manifest: bad segment line (expected 8 space-separated fields): " + line);
    return false;
  }
  static constexpr const char *kFieldKeys[7] = {"start_index", "last_index", "records",
                                                "base_term",   "bytes",      "crc32",
                                                "sha256"};
  std::string values[7];
  for (std::size_t index = 0; index < 7; index++) {
    std::string key;
    if (!SplitKeyValue(tokens[index + 1], &key, &values[index]) || key != kFieldKeys[index]) {
      SetError(error,
               "manifest: bad segment field '" + tokens[index + 1] + "' (expected " + kFieldKeys[index] + "=...)");
      return false;
    }
  }
  if (tokens[0].find('=') != std::string::npos) {
    SetError(error, "manifest: bad segment file name: " + tokens[0]);
    return false;
  }

  SegmentInfo parsed;
  parsed.file = tokens[0];
  std::uint32_t file_start = 0;
  if (!ParseSegmentFileName(parsed.file, &file_start, error)) {
    return false;
  }

  std::uint64_t number = 0;
  if (!ParseU64(values[0], static_cast<std::uint64_t>(kMaxIndex), &number) || number < 1) {
    SetError(error, "manifest: bad segment start_index: " + values[0]);
    return false;
  }
  parsed.start_index = static_cast<int>(number);
  if (file_start != static_cast<std::uint32_t>(parsed.start_index)) {
    SetError(error, "manifest: segment file name/start_index mismatch: " + parsed.file);
    return false;
  }
  if (!ParseU64(values[1], static_cast<std::uint64_t>(kMaxIndex), &number) || number < 1) {
    SetError(error, "manifest: bad segment last_index: " + values[1]);
    return false;
  }
  parsed.last_index = static_cast<int>(number);
  if (!ParseU64(values[2], static_cast<std::uint64_t>(kMaxIndex), &number) || number < 1) {
    SetError(error, "manifest: bad segment records count: " + values[2]);
    return false;
  }
  parsed.record_count = number;
  if (static_cast<std::int64_t>(parsed.start_index) + static_cast<std::int64_t>(parsed.record_count) - 1 !=
      parsed.last_index) {
    SetError(error, "manifest: segment index range is inconsistent: " + parsed.file);
    return false;
  }
  if (!ParseU64(values[3], std::numeric_limits<std::uint32_t>::max(), &number)) {
    SetError(error, "manifest: bad segment base_term: " + values[3]);
    return false;
  }
  parsed.base_term = static_cast<std::uint32_t>(number);
  if (!ParseU64(values[4], std::numeric_limits<std::uint64_t>::max(), &number) || number == 0) {
    SetError(error, "manifest: bad segment bytes: " + values[4]);
    return false;
  }
  parsed.bytes = number;
  if (!ParseHexU32(values[5], &parsed.crc32)) {
    SetError(error, "manifest: bad segment crc32 (expected 8 hex chars): " + values[5]);
    return false;
  }
  if (!IsHexString(values[6], 64)) {
    SetError(error, "manifest: bad segment sha256 (expected 64 hex chars)");
    return false;
  }
  parsed.sha256 = LowerAscii(values[6]);
  *segment = std::move(parsed);
  return true;
}

/**
 * 解析 manifest 文本并做结构自洽校验（字段齐全、段名合法、index 范围/连续性/
 * 总字节数自洽）。只校验"manifest 自身"，不读段文件——那是 Verify 的事。
 */
auto ParseManifestText(const std::string &text, Manifest *manifest, std::string *error) -> bool {
  Manifest parsed;
  std::vector<SegmentInfo> segments;
  bool have_format = false;
  bool have_segment_count = false;
  bool have_first = false;
  bool have_last = false;
  bool have_total = false;
  bool have_timeline = false;
  std::uint64_t segment_count = 0;

  std::size_t line_number = 0;
  std::size_t position = 0;
  while (position < text.size()) {
    auto newline = text.find('\n', position);
    std::string line = newline == std::string::npos ? text.substr(position) : text.substr(position, newline - position);
    position = newline == std::string::npos ? text.size() : newline + 1;
    line_number++;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    const std::string where = "manifest line " + std::to_string(line_number);

    if (StartsWith(line, "segment=")) {
      SegmentInfo segment;
      if (!ParseManifestSegmentLine(line, &segment, error)) {
        return false;
      }
      segments.push_back(std::move(segment));
      continue;
    }

    if (StartsWith(line, "timeline=")) {
      if (have_timeline) {
        SetError(error, where + ": duplicate timeline field");
        return false;
      }
      TimelineInfo timeline;
      if (!ParseManifestTimelineLine(line, &timeline, error)) {
        return false;
      }
      parsed.timeline = std::move(timeline);
      parsed.has_timeline = true;
      have_timeline = true;
      continue;
    }

    std::string key;
    std::string value;
    if (!SplitKeyValue(line, &key, &value)) {
      SetError(error, where + ": bad field (expected key=value): " + line);
      return false;
    }
    std::uint64_t number = 0;
    if (key == "format") {
      if (have_format) {
        SetError(error, where + ": duplicate format field");
        return false;
      }
      if (!ParseU64(value, std::numeric_limits<std::uint32_t>::max(), &number)) {
        SetError(error, where + ": bad format value: " + value);
        return false;
      }
      parsed.format = static_cast<std::uint32_t>(number);
      have_format = true;
    } else if (key == "segment_count") {
      if (have_segment_count) {
        SetError(error, where + ": duplicate segment_count field");
        return false;
      }
      if (!ParseU64(value, static_cast<std::uint64_t>(kMaxIndex), &number)) {
        SetError(error, where + ": bad segment_count value: " + value);
        return false;
      }
      segment_count = number;
      have_segment_count = true;
    } else if (key == "first_index") {
      if (have_first) {
        SetError(error, where + ": duplicate first_index field");
        return false;
      }
      if (!ParseU64(value, static_cast<std::uint64_t>(kMaxIndex), &number)) {
        SetError(error, where + ": bad first_index value: " + value);
        return false;
      }
      parsed.first_index = static_cast<int>(number);
      have_first = true;
    } else if (key == "last_index") {
      if (have_last) {
        SetError(error, where + ": duplicate last_index field");
        return false;
      }
      if (!ParseU64(value, static_cast<std::uint64_t>(kMaxIndex), &number)) {
        SetError(error, where + ": bad last_index value: " + value);
        return false;
      }
      parsed.last_index = static_cast<int>(number);
      have_last = true;
    } else if (key == "total_bytes") {
      if (have_total) {
        SetError(error, where + ": duplicate total_bytes field");
        return false;
      }
      if (!ParseU64(value, std::numeric_limits<std::uint64_t>::max(), &number)) {
        SetError(error, where + ": bad total_bytes value: " + value);
        return false;
      }
      parsed.total_bytes = number;
      have_total = true;
    } else {
      SetError(error, where + ": unknown field: " + key);
      return false;
    }
  }

  if (!have_format || !have_segment_count || !have_first || !have_last || !have_total) {
    SetError(error, "manifest is missing required fields (format/segment_count/first_index/last_index/total_bytes)");
    return false;
  }
  if (parsed.format != kManifestFormat) {
    SetError(error, "unsupported manifest format: " + std::to_string(parsed.format));
    return false;
  }
  if (segment_count != segments.size()) {
    SetError(error, "manifest segment_count=" + std::to_string(segment_count) + " but lists " +
                        std::to_string(segments.size()) + " segments");
    return false;
  }

  std::uint64_t total_bytes = 0;
  for (std::size_t index = 0; index < segments.size(); index++) {
    const auto &segment = segments[index];
    total_bytes += segment.bytes;
    if (index != 0) {
      const auto &previous = segments[index - 1];
      if (static_cast<std::int64_t>(previous.last_index) + 1 != segment.start_index) {
        SetError(error, "manifest index discontinuity: segment " + segment.file + " starts at " +
                            std::to_string(segment.start_index) + " but previous segment " + previous.file +
                            " ends at " + std::to_string(previous.last_index));
        return false;
      }
    }
  }
  if (segments.empty()) {
    if (parsed.first_index != 0 || parsed.last_index != 0) {
      SetError(error, "manifest lists no segments but has a non-empty index range");
      return false;
    }
  } else {
    if (parsed.first_index != segments.front().start_index) {
      SetError(error, "manifest first_index=" + std::to_string(parsed.first_index) + " but first segment starts at " +
                          std::to_string(segments.front().start_index));
      return false;
    }
    if (parsed.last_index != segments.back().last_index) {
      SetError(error, "manifest last_index=" + std::to_string(parsed.last_index) + " but last segment ends at " +
                          std::to_string(segments.back().last_index));
      return false;
    }
  }
  if (parsed.total_bytes != total_bytes) {
    SetError(error, "manifest total_bytes=" + std::to_string(parsed.total_bytes) + " but segments sum to " +
                        std::to_string(total_bytes));
    return false;
  }

  parsed.segments = std::move(segments);
  *manifest = std::move(parsed);
  return true;
}

//===----------------------------------------------------------------------===//
// 段扫描（严格校验）
//===----------------------------------------------------------------------===//

auto ScanSegmentFile(const std::string &dir, const std::string &name, std::uint32_t expected_start, bool want_records,
                     int min_index, int max_index, std::vector<RecordInfo> *records, SegmentInfo *segment,
                     std::string *error) -> bool {
  const auto path = JoinPath(dir, name);
  std::vector<char> content;
  if (!ReadFileBytes(path, &content, error)) {
    return false;
  }
  if (content.size() < kSegmentHeaderBytes) {
    SetError(error, "truncated segment header (" + std::to_string(content.size()) + " bytes < " +
                        std::to_string(kSegmentHeaderBytes) + "): " + path);
    return false;
  }
  const char *raw = content.data();
  if (bytes::GetU32(raw, 0) != kSegmentMagic) {
    SetError(error, "bad segment magic (expected WLS1/0x31534C57): " + path);
    return false;
  }
  if (static_cast<std::uint8_t>(raw[4]) != kSegmentVersion) {
    SetError(error, "unsupported segment version " + std::to_string(static_cast<std::uint8_t>(raw[4])) + " (expected " +
                        std::to_string(static_cast<int>(kSegmentVersion)) + "): " + path);
    return false;
  }
  if (raw[5] != 0 || raw[6] != 0 || raw[7] != 0) {
    SetError(error, "bad segment header (reserved bytes must be zero): " + path);
    return false;
  }
  const auto stored_header_crc = bytes::GetU32(raw, 16);
  const auto computed_header_crc = Crc32(raw, 16);
  if (stored_header_crc != computed_header_crc) {
    SetError(error, "segment header crc mismatch (stored " + HexU32(stored_header_crc) + ", computed " +
                        HexU32(computed_header_crc) + "): " + path);
    return false;
  }
  const auto start_value = bytes::GetU32(raw, 8);
  if (start_value == 0 || static_cast<std::int64_t>(start_value) > kMaxIndex) {
    SetError(error, "bad segment start_index " + std::to_string(start_value) + ": " + path);
    return false;
  }
  if (start_value != expected_start) {
    SetError(error, "segment start_index " + std::to_string(start_value) + " does not match file name " + name + ": " +
                        path);
    return false;
  }

  SegmentInfo scanned;
  scanned.file = name;
  scanned.path = path;
  scanned.start_index = static_cast<int>(start_value);
  scanned.base_term = bytes::GetU32(raw, 12);

  std::size_t offset = kSegmentHeaderBytes;
  std::uint64_t record_count = 0;
  while (offset < content.size()) {
    const auto index = static_cast<std::int64_t>(scanned.start_index) + static_cast<std::int64_t>(record_count);
    if (index > kMaxIndex) {
      SetError(error, "record index overflows int32 in segment: " + path);
      return false;
    }
    if (content.size() - offset < wal::kHeaderBytes) {
      SetError(error, "truncated record header at offset " + std::to_string(offset) + " (index " +
                          std::to_string(index) + "): " + path);
      return false;
    }
    wal::RecordHeader header;
    if (!wal::ParseRecordHeader(content.data() + offset, content.size() - offset, wal::kFormatWalR, &header)) {
      SetError(error, "bad record header at offset " + std::to_string(offset) + " (index " + std::to_string(index) +
                          "): " + path);
      return false;
    }
    const auto record_bytes = wal::RecordBytes(header);
    if (content.size() - offset < record_bytes) {
      SetError(error, "truncated record at offset " + std::to_string(offset) + " (index " + std::to_string(index) +
                          ", need " + std::to_string(record_bytes) + " bytes): " + path);
      return false;
    }
    const auto body_bytes = record_bytes - 4;
    const auto stored_crc = bytes::GetU32(content.data() + offset, body_bytes);
    const auto computed_crc = Crc32(content.data() + offset, body_bytes);
    if (stored_crc != computed_crc) {
      SetError(error, "record crc mismatch at index " + std::to_string(index) + " (offset " +
                          std::to_string(offset) + ", stored " + HexU32(stored_crc) + ", computed " +
                          HexU32(computed_crc) + "): " + path);
      return false;
    }
    if (want_records && index >= min_index && index <= max_index) {
      RecordInfo record;
      record.index = static_cast<int>(index);
      record.term = header.term;
      record.lsn = header.lsn;
      record.payload_size = header.payload_size;
      record.crc32 = stored_crc;
      record.file_offset = static_cast<std::uint64_t>(offset);
      record.file = name;
      record.payload.assign(content.data() + offset + wal::kHeaderBytes,
                            static_cast<std::size_t>(header.payload_size));
      records->push_back(std::move(record));
    }
    offset += record_bytes;
    record_count++;
  }
  if (record_count == 0) {
    SetError(error, "empty segment (archived segments must contain at least one record): " + path);
    return false;
  }

  scanned.record_count = record_count;
  scanned.last_index = scanned.start_index + static_cast<int>(record_count) - 1;
  scanned.bytes = static_cast<std::uint64_t>(content.size());
  scanned.crc32 = Crc32(content.data(), content.size());
  scanned.sha256 = Sha256Hex(content.data(), content.size());
  *segment = std::move(scanned);
  return true;
}

/**
 * 扫描整个归档目录（严格）。`records != nullptr` 时只收集 [min_index, max_index]
 * 区间内的记录；`segments` 必填。
 */
auto ScanArchive(const std::string &archive_dir, bool want_records, int min_index, int max_index,
                 std::vector<SegmentInfo> *segments, std::vector<RecordInfo> *records, std::string *error) -> bool {
  segments->clear();
  if (records != nullptr) {
    records->clear();
  }

  std::error_code fs_error;
  const bool exists = fs::exists(fs::path(archive_dir), fs_error);
  if (fs_error) {
    SetError(error, "cannot stat wal archive dir '" + archive_dir + "': " + fs_error.message());
    return false;
  }
  if (!exists) {
    SetError(error, "cannot open wal archive dir (does not exist): " + archive_dir);
    return false;
  }
  if (!fs::is_directory(fs::path(archive_dir), fs_error) || fs_error) {
    SetError(error, "wal archive path is not a directory: " + archive_dir);
    return false;
  }

  std::vector<std::pair<std::uint32_t, std::string>> files;
  fs::directory_iterator iterator(fs::path(archive_dir), fs_error);
  if (fs_error) {
    SetError(error, "cannot open wal archive dir '" + archive_dir + "': " + fs_error.message());
    return false;
  }
  const fs::directory_iterator end;
  while (iterator != end) {
    const auto &entry = *iterator;
    const auto name = entry.path().filename().string();
    if (StartsWith(name, kSegmentFilePrefix) && EndsWith(name, kSegmentFileSuffix)) {
      std::uint32_t start_index = 0;
      if (!ParseSegmentFileName(name, &start_index, error)) {
        return false;
      }
      std::error_code type_error;
      const auto file_status = entry.symlink_status(type_error);
      if (type_error) {
        SetError(error, "cannot stat wal archive entry '" + name + "': " + type_error.message());
        return false;
      }
      if (!fs::is_regular_file(file_status)) {
        SetError(error, "wal archive entry is not a regular file: " + name);
        return false;
      }
      files.emplace_back(start_index, name);
    }
    iterator.increment(fs_error);
    if (fs_error) {
      SetError(error, "cannot scan wal archive dir '" + archive_dir + "': " + fs_error.message());
      return false;
    }
  }

  std::sort(files.begin(), files.end(), [](const auto &left, const auto &right) { return left.first < right.first; });
  for (std::size_t index = 1; index < files.size(); index++) {
    if (files[index].first == files[index - 1].first) {
      SetError(error, "duplicate segment start index " + std::to_string(files[index].first) +
                          " in wal archive dir: " + archive_dir);
      return false;
    }
  }

  for (const auto &file : files) {
    SegmentInfo segment;
    if (!ScanSegmentFile(archive_dir, file.second, file.first, want_records, min_index, max_index, records, &segment,
                         error)) {
      return false;
    }
    segments->push_back(std::move(segment));
  }

  for (std::size_t index = 1; index < segments->size(); index++) {
    const auto &previous = (*segments)[index - 1];
    const auto &current = (*segments)[index];
    if (static_cast<std::int64_t>(previous.last_index) + 1 != current.start_index) {
      SetError(error, "index discontinuity: segment " + current.file + " starts at " +
                          std::to_string(current.start_index) + " but previous segment " + previous.file +
                          " ends at " + std::to_string(previous.last_index));
      return false;
    }
  }
  return true;
}

/** 把严格扫描结果汇总成 manifest（index 范围/总字节数）。 */
auto BuildManifest(const std::vector<SegmentInfo> &segments) -> Manifest {
  Manifest manifest;
  manifest.segments = segments;
  if (!segments.empty()) {
    manifest.first_index = segments.front().start_index;
    manifest.last_index = segments.back().last_index;
    std::uint64_t total_bytes = 0;
    for (const auto &segment : segments) {
      total_bytes += segment.bytes;
    }
    manifest.total_bytes = total_bytes;
  }
  return manifest;
}

}  // namespace

//===----------------------------------------------------------------------===//
// 公开 API
//===----------------------------------------------------------------------===//

auto Sha256Hex(const void *data, std::size_t size) -> std::string {
  Sha256 hash;
  if (data != nullptr && size != 0) {
    hash.Update(static_cast<const std::uint8_t *>(data), size);
  }
  return hash.Finish();
}

auto ListSegments(const std::string &archive_dir, std::vector<SegmentInfo> *segments, std::string *error) -> bool {
  if (segments == nullptr) {
    SetError(error, "segments output must not be null");
    return false;
  }
  segments->clear();
  if (!ScanArchive(archive_dir, false, 0, 0, segments, nullptr, error)) {
    segments->clear();
    return false;
  }
  return true;
}

auto Verify(const std::string &archive_dir, Manifest *manifest, std::string *error) -> bool {
  if (manifest == nullptr) {
    SetError(error, "manifest output must not be null");
    return false;
  }
  std::vector<SegmentInfo> segments;
  if (!ListSegments(archive_dir, &segments, error)) {
    return false;
  }
  auto computed = BuildManifest(segments);
  {
    std::vector<char> timeline_content;
    TimelineInfo timeline;
    bool timeline_exists = false;
    if (!ReadArchiveTimeline(archive_dir, &timeline_exists, &timeline_content, &timeline, error)) {
      return false;
    }
    computed.has_timeline = timeline_exists;
    if (timeline_exists) {
      computed.timeline = std::move(timeline);
    }
  }

  const auto manifest_path = JoinPath(archive_dir, kManifestFileName);
  bool exists = false;
  if (!FileExists(manifest_path, &exists, error)) {
    return false;
  }
  if (exists) {
    std::string text;
    if (!ReadTextFile(manifest_path, &text, error)) {
      return false;
    }
    Manifest stored;
    if (!ParseManifestText(text, &stored, error)) {
      *error = "invalid manifest '" + manifest_path + "': " + *error;
      return false;
    }
    if (FormatManifest(stored) != FormatManifest(computed)) {
      SetError(error, "manifest mismatch: '" + manifest_path +
                          "' does not describe the segment files on disk (stale or tampered)");
      return false;
    }
  }
  *manifest = std::move(computed);
  return true;
}

auto ParseManifest(const std::string &text, Manifest *manifest, std::string *error) -> bool {
  if (manifest == nullptr) {
    SetError(error, "manifest output must not be null");
    return false;
  }
  return ParseManifestText(text, manifest, error);
}

auto ScanRecords(const std::string &archive_dir, int min_index, int max_index, std::vector<RecordInfo> *records,
                 std::string *error) -> bool {
  if (records == nullptr) {
    SetError(error, "records output must not be null");
    return false;
  }
  records->clear();
  if (min_index < 1 || max_index < min_index) {
    SetError(error, "invalid record index range [" + std::to_string(min_index) + ", " + std::to_string(max_index) +
                        "] (expected 1 <= min_index <= max_index)");
    return false;
  }
  std::vector<SegmentInfo> segments;
  if (!ScanArchive(archive_dir, true, min_index, max_index, &segments, records, error)) {
    records->clear();
    return false;
  }
  if (segments.empty()) {
    records->clear();
    SetError(error, "wal archive is empty (no segments): " + archive_dir);
    return false;
  }
  if (min_index < segments.front().start_index || max_index > segments.back().last_index) {
    records->clear();
    SetError(error, "record index range [" + std::to_string(min_index) + ", " + std::to_string(max_index) +
                        "] is not covered by wal archive [" + std::to_string(segments.front().start_index) + ", " +
                        std::to_string(segments.back().last_index) + "]: " + archive_dir);
    return false;
  }
  return true;
}

auto CopyTo(const std::string &archive_dir, ObjectStore *store, const std::string &prefix, std::string *error) -> bool {
  return CopyTo(archive_dir, std::string(), store, prefix, error);
}

auto CopyTo(const std::string &archive_dir, const std::string &timeline_source_path, ObjectStore *store,
            const std::string &prefix, std::string *error) -> bool {
  if (store == nullptr) {
    SetError(error, "object store must not be null");
    return false;
  }
  if (!prefix.empty()) {
    std::string normalized;
    if (!ValidateObjectKey(prefix, &normalized, error)) {
      return false;
    }
  }

  // 0) 先把节点 WAL 目录里的 timeline 严格校验并原子复制进归档目录。
  //    校验失败 → 一个对象都不上传（manifest 不会发布，半上传不成立）。
  if (!timeline_source_path.empty()) {
    std::error_code source_error;
    const auto source_status = fs::symlink_status(fs::path(timeline_source_path), source_error);
    const bool source_missing = source_error == std::errc::no_such_file_or_directory;
    if (source_error && !source_missing) {
      SetError(error, "cannot stat wal timeline source '" + timeline_source_path + "': " + source_error.message());
      return false;
    }
    if (!source_missing && fs::exists(source_status)) {  // 不存在 = 本次归档"没有 timeline"（不报错）
      if (!fs::is_regular_file(source_status)) {
        SetError(error, "wal timeline source is not a regular file: " + timeline_source_path);
        return false;
      }
      std::vector<char> timeline_content;
      if (!ReadFileBytes(timeline_source_path, &timeline_content, error)) {
        return false;
      }
      TimelineInfo staged_info;
      if (!BuildTimelineInfo(timeline_source_path, timeline_content, &staged_info, error)) {
        return false;
      }
      const auto staged_path = JoinPath(archive_dir, kTimelineFileName);
      if (!file::WriteFileAtomic(staged_path, timeline_content.data(), timeline_content.size())) {
        SetError(error, "cannot stage wal timeline into the archive directory: " + staged_path);
        return false;
      }
    }
  }

  // 严格扫描本地归档（这里**不**比对旧 manifest：本次 CopyTo 的职责之一就是刷新它）。
  std::vector<SegmentInfo> segments;
  if (!ListSegments(archive_dir, &segments, error)) {
    return false;
  }
  if (segments.empty()) {
    SetError(error, "wal archive is empty (nothing to copy): " + archive_dir);
    return false;
  }
  auto manifest = BuildManifest(segments);
  {
    std::vector<char> timeline_content;
    TimelineInfo timeline;
    bool timeline_exists = false;
    if (!ReadArchiveTimeline(archive_dir, &timeline_exists, &timeline_content, &timeline, error)) {
      return false;
    }
    if (timeline_exists) {
      manifest.has_timeline = true;
      manifest.timeline = std::move(timeline);
    }
  }
  const std::string manifest_text = FormatManifest(manifest);

  // 1) 本地 manifest 原子写（tmp → fsync → rename → fsync 父目录）。
  const auto local_manifest = JoinPath(archive_dir, kManifestFileName);
  if (!file::WriteFileAtomic(local_manifest, manifest_text)) {
    SetError(error, "cannot write wal archive manifest atomically: " + local_manifest);
    return false;
  }

  // 2) 逐段上传，并核对"上传字节数/CRC32 == 本地严格扫描值"。
  for (const auto &segment : segments) {
    const auto key = JoinObjectKey(prefix, segment.file);
    ObjectFileInfo info;
    std::string put_error;
    if (!store->PutFile(key, segment.path, &info, &put_error)) {
      SetError(error, "cannot upload wal segment '" + key + "': " + put_error);
      return false;
    }
    if (info.bytes != segment.bytes || info.crc32 != segment.crc32) {
      SetError(error, "uploaded wal segment integrity mismatch: '" + key + "' (uploaded " +
                          std::to_string(info.bytes) + " bytes / crc32 " + HexU32(info.crc32) + ", expected " +
                          std::to_string(segment.bytes) + " bytes / crc32 " + HexU32(segment.crc32) + ")");
      return false;
    }
  }

  // 3) timeline 在 manifest 之前上传（它是归档集合的一部分；manifest 最后发布）。
  if (manifest.has_timeline) {
    const auto timeline_key = JoinObjectKey(prefix, kTimelineFileName);
    ObjectFileInfo info;
    std::string put_error;
    const auto timeline_path = JoinPath(archive_dir, kTimelineFileName);
    if (!store->PutFile(timeline_key, timeline_path, &info, &put_error)) {
      SetError(error, "cannot upload wal timeline '" + timeline_key + "': " + put_error);
      return false;
    }
    if (info.bytes != manifest.timeline.bytes || info.crc32 != manifest.timeline.crc32) {
      SetError(error, "uploaded wal timeline integrity mismatch: '" + timeline_key + "' (uploaded " +
                          std::to_string(info.bytes) + " bytes / crc32 " + HexU32(info.crc32) + ", expected " +
                          std::to_string(manifest.timeline.bytes) + " bytes / crc32 " +
                          HexU32(manifest.timeline.crc32) + ")");
      return false;
    }
  }

  // 4) manifest 最后写：远端"出现 manifest"= 整份归档（段 + timeline）已完整上传。
  const auto manifest_key = JoinObjectKey(prefix, kManifestFileName);
  std::string put_error;
  if (!store->Put(manifest_key, manifest_text.data(), manifest_text.size(), &put_error)) {
    SetError(error, "cannot upload wal archive manifest '" + manifest_key + "': " + put_error);
    return false;
  }
  return true;
}

auto FetchFrom(ObjectStore *store, const std::string &prefix, const std::string &local_dir, std::string *error)
    -> bool {
  if (store == nullptr) {
    SetError(error, "object store must not be null");
    return false;
  }
  if (local_dir.empty()) {
    SetError(error, "local output directory must not be empty");
    return false;
  }
  if (!prefix.empty()) {
    std::string normalized;
    if (!ValidateObjectKey(prefix, &normalized, error)) {
      return false;
    }
  }

  std::error_code fs_error;
  const bool local_exists = fs::exists(fs::path(local_dir), fs_error);
  if (fs_error) {
    SetError(error, "cannot stat local output directory '" + local_dir + "': " + fs_error.message());
    return false;
  }
  if (local_exists) {
    if (!fs::is_directory(fs::path(local_dir), fs_error) || fs_error) {
      SetError(error, "local output path is not a directory: " + local_dir);
      return false;
    }
    const bool empty = fs::is_empty(fs::path(local_dir), fs_error);
    if (fs_error) {
      SetError(error, "cannot inspect local output directory '" + local_dir + "': " + fs_error.message());
      return false;
    }
    if (!empty) {
      SetError(error, "local output directory must be empty: " + local_dir);
      return false;
    }
  } else {
    std::filesystem::create_directories(fs::path(local_dir), fs_error);
    if (fs_error) {
      SetError(error, "cannot create local output directory '" + local_dir + "': " + fs_error.message());
      return false;
    }
  }

  // 1) 读远端 manifest（它是整份归档的索引）。
  const auto manifest_key = JoinObjectKey(prefix, kManifestFileName);
  std::string manifest_text;
  std::string get_error;
  if (!store->Get(manifest_key, &manifest_text, &get_error)) {
    SetError(error, "cannot fetch wal archive manifest '" + manifest_key + "': " + get_error);
    return false;
  }
  Manifest manifest;
  if (!ParseManifestText(manifest_text, &manifest, error)) {
    *error = "invalid remote wal archive manifest '" + manifest_key + "': " + *error;
    return false;
  }
  if (manifest.segments.empty()) {
    SetError(error, "remote wal archive manifest lists no segments: " + manifest_key);
    return false;
  }

  // 2) 逐段下载并核对 size/CRC32/SHA-256。
  for (const auto &segment : manifest.segments) {
    const auto key = JoinObjectKey(prefix, segment.file);
    const auto local_path = JoinPath(local_dir, segment.file);
    ObjectFileInfo info;
    std::string download_error;
    if (!store->GetFile(key, local_path, &info, &download_error)) {
      SetError(error, "cannot download wal segment '" + key + "': " + download_error);
      return false;
    }
    if (info.bytes != segment.bytes || info.crc32 != segment.crc32) {
      SetError(error, "downloaded wal segment integrity mismatch (transfer): '" + key + "' (downloaded " +
                          std::to_string(info.bytes) + " bytes / crc32 " + HexU32(info.crc32) + ", manifest says " +
                          std::to_string(segment.bytes) + " bytes / crc32 " + HexU32(segment.crc32) + ")");
      return false;
    }
    std::vector<char> content;
    if (!ReadFileBytes(local_path, &content, error)) {
      return false;
    }
    if (static_cast<std::uint64_t>(content.size()) != segment.bytes) {
      SetError(error, "downloaded wal segment size mismatch: '" + key + "' (" +
                          std::to_string(content.size()) + " bytes, manifest says " +
                          std::to_string(segment.bytes) + ")");
      return false;
    }
    const auto crc32 = Crc32(content.data(), content.size());
    if (crc32 != segment.crc32) {
      SetError(error, "checksum mismatch: wal segment '" + key + "' crc32 is " + HexU32(crc32) + ", manifest says " +
                          HexU32(segment.crc32));
      return false;
    }
    const auto sha256 = Sha256Hex(content.data(), content.size());
    if (sha256 != segment.sha256) {
      SetError(error, "checksum mismatch: wal segment '" + key + "' sha256 is " + sha256 + ", manifest says " +
                          segment.sha256);
      return false;
    }
  }

  // 3) manifest 记录了 timeline 指纹时下载并核对（与段同一口径：size/CRC32/SHA-256
  //    + 严格 JSONL 校验；任何不一致都以 `... timeline ...` 稳定串拒绝）。
  if (manifest.has_timeline) {
    const auto timeline_key = JoinObjectKey(prefix, kTimelineFileName);
    const auto local_timeline = JoinPath(local_dir, kTimelineFileName);
    ObjectFileInfo info;
    std::string download_error;
    if (!store->GetFile(timeline_key, local_timeline, &info, &download_error)) {
      if (IsObjectNotFound(download_error)) {
        SetError(error, "archived wal timeline is missing from the archive set: '" + timeline_key +
                            "' is listed in the manifest but not found (" + download_error + ")");
      } else {
        SetError(error, "cannot download archived wal timeline '" + timeline_key + "': " + download_error);
      }
      return false;
    }
    if (info.bytes != manifest.timeline.bytes || info.crc32 != manifest.timeline.crc32) {
      SetError(error, "checksum mismatch: archived wal timeline '" + timeline_key + "' was transferred as " +
                          std::to_string(info.bytes) + " bytes / crc32 " + HexU32(info.crc32) + ", manifest says " +
                          std::to_string(manifest.timeline.bytes) + " bytes / crc32 " +
                          HexU32(manifest.timeline.crc32));
      return false;
    }
    std::vector<char> content;
    if (!ReadFileBytes(local_timeline, &content, error)) {
      return false;
    }
    if (static_cast<std::uint64_t>(content.size()) != manifest.timeline.bytes) {
      SetError(error, "downloaded wal timeline size mismatch: '" + timeline_key + "' (" +
                          std::to_string(content.size()) + " bytes, manifest says " +
                          std::to_string(manifest.timeline.bytes) + ")");
      return false;
    }
    const auto crc32 = Crc32(content.data(), content.size());
    if (crc32 != manifest.timeline.crc32) {
      SetError(error, "checksum mismatch: archived wal timeline '" + timeline_key + "' crc32 is " + HexU32(crc32) +
                          ", manifest says " + HexU32(manifest.timeline.crc32));
      return false;
    }
    const auto sha256 = Sha256Hex(content.data(), content.size());
    if (sha256 != manifest.timeline.sha256) {
      SetError(error, "checksum mismatch: archived wal timeline '" + timeline_key + "' sha256 is " + sha256 +
                          ", manifest says " + manifest.timeline.sha256);
      return false;
    }
    TimelineInfo downloaded;
    if (!BuildTimelineInfo(timeline_key, content, &downloaded, error)) {
      return false;
    }
    if (downloaded.records != manifest.timeline.records || downloaded.first_index != manifest.timeline.first_index ||
        downloaded.last_index != manifest.timeline.last_index || downloaded.bytes != manifest.timeline.bytes ||
        downloaded.crc32 != manifest.timeline.crc32 || downloaded.sha256 != manifest.timeline.sha256) {
      SetError(error, "checksum mismatch: archived wal timeline '" + timeline_key +
                          "' content does not match the manifest fingerprints (records/index_range/size/crc32/sha256)");
      return false;
    }
  }

  // 4) 把远端 manifest 原子写成本地清单，再用 Verify 复核"清单 == 磁盘段 + timeline"。
  const auto local_manifest = JoinPath(local_dir, kManifestFileName);
  if (!file::WriteFileAtomic(local_manifest, manifest_text)) {
    SetError(error, "cannot write downloaded wal archive manifest atomically: " + local_manifest);
    return false;
  }
  Manifest verified;
  if (!Verify(local_dir, &verified, error)) {
    *error = "downloaded wal archive failed verification: " + *error;
    return false;
  }
  return true;
}

}  // namespace bustub::replication::wal_archive
