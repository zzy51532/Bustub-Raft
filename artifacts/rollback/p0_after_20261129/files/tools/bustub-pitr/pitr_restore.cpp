//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// pitr_restore.cpp
//
// Identification: tools/bustub-pitr/pitr_restore.cpp
//
// Phase 7 P2b：精确 PITR 恢复核心实现（对象存储 → 可启动的本地恢复目录）。
//
// 流程（与 docs 里 Phase 6 PITR 语义、scripts/linux/pitr_restore.sh 对齐）：
//   1) 校验参数 + 输出目录策略（非空且没有 --force = 退出码 2）；
//   2) ObjectStore 打开归档；SnapshotArchiver::ListArchived 选快照世代
//      （target 模式选 index <= target 的最大世代；--snapshot-index 模式钉死）；
//      SnapshotArchiver::FetchGeneration 下载到 `<out>/snap/snap-<N>/`；
//      本地再校验 MANIFEST/state_bytes/state_crc（不信任单次下载）；
//   3) --target-time：先 `wal_archive::FetchFrom` 下载并校验**归档集合**里的
//      timeline（manifest 记录 size/crc/index_range/sha256；`--timeline` 是显式
//      本地兜底），再用 LookupRecordAtOrBefore 解析目标 index；归档集合没有
//      timeline 或 timeline 损坏时明确报错（退出码 3），绝不猜；
//   4) 需要重放时：wal_archive::FetchFrom 下载 WAL 归档并严格校验；按
//      (snapshot_index, target] 取记录，处理缺段(5)/损坏(6)/提前结束(7)；
//   5) 复用 WalLog（WLS1 段 + CURRENT）写出截断后的 WAL，复用 HardState 写
//      HST1；随后回读自检（段连续性、最后 index 精确等于 target、CURRENT.base_index）；
//   6) 写 PITR_INFO / PITR_WAL_META 审计元数据；失败时只清理"本次新建"的输出目录。
//
// 不变量：本文件不修改任何 wire/disk 格式，也不改 replication 库的公共 API；
// 写出的 WAL/hard_state 字节与 WalLog/HardState 原生写出的完全一致。
//
//===----------------------------------------------------------------------===//

#include "pitr_restore.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "replication/crc32.h"
#include "replication/file_util.h"
#include "replication/hard_state.h"
#include "replication/object_store.h"
#include "replication/snapshot_archiver.h"
#include "replication/wal_archive.h"
#include "replication/wal_entry.h"
#include "replication/wal_log.h"
#include "replication/wal_timeline.h"

namespace bustub::pitr {

namespace {

namespace fs = std::filesystem;

using replication::Crc32;
using replication::HardState;
using replication::IsObjectNotFound;
using replication::MakeObjectStore;
using replication::ObjectStore;
using replication::SnapshotArchiveInfo;
using replication::SnapshotArchiver;
using replication::SnapshotArchiverOptions;
using replication::WalEntry;
using replication::WalLog;
using replication::WalTimeline;
using replication::WalTimelineOptions;
using replication::WalTimelineRecord;
using replication::WalTimelineScanReport;

/** SnapshotStore v2 的 MANIFEST 版本（与 src/replication/snapshot_store.cpp 一致）。 */
constexpr int kSnapshotManifestVersion = 2;
/** 时间线 sidecar 文件名（与 replication::WalTimeline::PathForWalDir 一致）。 */
constexpr char kTimelineFileName[] = "wal_timeline.jsonl";
/** 输出布局里的固定名字。 */
constexpr char kSnapshotsDirectory[] = "snap";
constexpr char kRaftDirectory[] = "raft";
constexpr char kHardStateFileName[] = "hard_state.bin";
constexpr char kPitrInfoFileName[] = "PITR_INFO";
constexpr char kPitrWalMetaFileName[] = "PITR_WAL_META";

//===----------------------------------------------------------------------===//
// 小工具
//===----------------------------------------------------------------------===//

auto PathJoin(const std::string &dir, const std::string &name) -> std::string {
  return (fs::path(dir) / name).string();
}

/** 对象键拼接：prefix 为空时不加分隔（与 wal_archive 的 JoinObjectKey 同语义）。 */
auto JoinKey(const std::string &prefix, const std::string &name) -> std::string {
  return prefix.empty() ? name : prefix + "/" + name;
}

auto DescribePrefix(const std::string &prefix) -> std::string {
  return prefix.empty() ? std::string("<root>") : ("'" + prefix + "'");
}

auto Fail(ExitCode code, std::string message, std::string *error) -> ExitCode {
  if (error != nullptr) {
    *error = std::move(message);
  }
  return code;
}

void RemoveAllQuietly(const std::string &path) {
  if (path.empty()) {
    return;
  }
  std::error_code ignored;
  fs::remove_all(fs::path(path), ignored);
}

auto EnsureDirectory(const std::string &dir, std::string *error) -> bool {
  if (dir.empty()) {
    return true;
  }
  std::error_code fs_error;
  fs::create_directories(fs::path(dir), fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create directory '" + dir + "': " + fs_error.message();
    }
    return false;
  }
  return true;
}

auto ReadTextFile(const std::string &path, std::string *text) -> bool {
  std::ifstream input(path, std::ios::in | std::ios::binary);
  if (!input) {
    return false;
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  *text = buffer.str();
  return true;
}

auto ReadBinaryFile(const std::string &path, std::string *data) -> bool { return ReadTextFile(path, data); }

void WriteTextFile(const std::string &path, const std::string &text) {
  replication::file::WriteFileAtomic(path, text);
}

/** `key=value` 文本解析（忽略空行、无 '=' 行与行尾 '\r'，与 SnapshotStore/archiver 一致）。 */
auto ParseFields(const std::string &text, std::map<std::string, std::string> *fields) -> bool {
  fields->clear();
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
    fields->emplace(line.substr(0, equals), line.substr(equals + 1));
  }
  return true;
}

auto FieldValue(const std::map<std::string, std::string> &fields, const std::string &key, std::string *value) -> bool {
  const auto it = fields.find(key);
  if (it == fields.end()) {
    return false;
  }
  *value = it->second;
  return true;
}

auto FieldInt(const std::map<std::string, std::string> &fields, const std::string &key, std::int64_t *value) -> bool {
  std::string text;
  if (!FieldValue(fields, key, &text) || text.empty()) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const long long parsed = std::strtoll(text.c_str(), &end, 10);
  if (errno == ERANGE || end == nullptr || *end != '\0') {
    return false;
  }
  *value = static_cast<std::int64_t>(parsed);
  return true;
}

auto ParseHexU32(const std::string &text, std::uint32_t *value) -> bool {
  if (text.empty() || text.size() > 8) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const unsigned long parsed = std::strtoul(text.c_str(), &end, 16);
  if (errno == ERANGE || end == nullptr || *end != '\0' || parsed > std::numeric_limits<std::uint32_t>::max()) {
    return false;
  }
  *value = static_cast<std::uint32_t>(parsed);
  return true;
}

auto CurrentUtcString() -> std::string {
  const auto now = std::chrono::system_clock::now();
  const auto seconds = std::chrono::system_clock::to_time_t(now);
  std::tm broken_down{};
#if defined(_WIN32)
  gmtime_s(&broken_down, &seconds);
#else
  gmtime_r(&seconds, &broken_down);
#endif
  std::array<char, 32> buffer{};
  std::strftime(buffer.data(), buffer.size(), "%Y-%m-%dT%H:%M:%SZ", &broken_down);
  return std::string(buffer.data());
}

/** 创建本次运行的临时工作目录（系统临时目录；失败返回空串）。 */
auto MakeUniqueWorkDir() -> std::string {
  std::error_code base_error;
  const auto base = fs::temp_directory_path(base_error);
  if (base_error) {
    return "";
  }
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  for (int attempt = 0; attempt < 100; attempt++) {
    const auto candidate = base / ("bustub-pitr-" + std::to_string(stamp) + "-" + std::to_string(attempt));
    std::error_code create_error;
    if (fs::create_directory(candidate, create_error) && !create_error) {
      return candidate.string();
    }
    if (create_error) {
      return "";
    }
  }
  return "";
}

//===----------------------------------------------------------------------===//
// 失败清理（RAII）
//===----------------------------------------------------------------------===//

/** 成功时解除武装；失败时删除本工具**新建**的输出目录（与 pitr_restore.sh 的 trap 一致）。 */
struct CreatedOutputGuard {
  std::string out_dir;
  bool created{false};
  bool armed{true};
  ~CreatedOutputGuard() {
    if (armed && created) {
      RemoveAllQuietly(out_dir);
    }
  }
};

/** 临时工作目录（下载的 WAL / timeline）恒清理。 */
struct TemporaryDirectoryGuard {
  std::string path;
  bool armed{true};
  ~TemporaryDirectoryGuard() {
    if (armed) {
      RemoveAllQuietly(path);
    }
  }
};

//===----------------------------------------------------------------------===//
// 时间参数解析
//===----------------------------------------------------------------------===//

auto IsAsciiDigits(const std::string &text) -> bool {
  if (text.empty()) {
    return false;
  }
  return std::all_of(text.begin(), text.end(), [](char value) { return value >= '0' && value <= '9'; });
}

/** Howard Hinnant 的 days_from_civil：1970-01-01 起的天数（不依赖时区/时间库）。 */
auto DaysFromCivil(std::int64_t year, unsigned month, unsigned day) -> std::int64_t {
  year -= month <= 2 ? 1 : 0;
  const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
  const auto year_of_era = static_cast<unsigned>(year - era * 400);
  const unsigned day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
  return era * 146097 + static_cast<std::int64_t>(day_of_era) - 719468;
}

auto ParseTwoDigits(const std::string &text, std::size_t offset, int *value) -> bool {
  if (offset + 1 >= text.size()) {
    return false;
  }
  if (text[offset] < '0' || text[offset] > '9' || text[offset + 1] < '0' || text[offset + 1] > '9') {
    return false;
  }
  *value = (text[offset] - '0') * 10 + (text[offset + 1] - '0');
  return true;
}

/** 解析 `YYYY-MM-DDTHH:MM:SS[.mmm]Z`（UTC，必须带 Z）。 */
auto ParseIso8601Utc(const std::string &text, std::int64_t *ts_ms) -> bool {
  // 最短 "1970-01-01T00:00:00Z" = 20 字符。
  if (text.size() < 20 || text.back() != 'Z') {
    return false;
  }
  const std::string body = text.substr(0, text.size() - 1);
  if (body.size() < 19 || body[4] != '-' || body[7] != '-' || body[10] != 'T' || body[13] != ':' ||
      body[16] != ':') {
    return false;
  }
  const std::string year_text = body.substr(0, 4);
  if (!IsAsciiDigits(year_text)) {
    return false;
  }
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  if (!ParseTwoDigits(body, 5, &month) || !ParseTwoDigits(body, 8, &day) || !ParseTwoDigits(body, 11, &hour) ||
      !ParseTwoDigits(body, 14, &minute) || !ParseTwoDigits(body, 17, &second)) {
    return false;
  }
  year = std::atoi(year_text.c_str());
  if (month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59) {
    return false;
  }
  // 可选的 ".mmm"（1..3 位毫秒数字）。
  std::int64_t millis = 0;
  if (body.size() > 19) {
    if (body[19] != '.' || body.size() < 21 || body.size() > 23) {
      return false;
    }
    std::string fraction = body.substr(20);
    if (!IsAsciiDigits(fraction)) {
      return false;
    }
    while (fraction.size() < 3) {
      fraction.push_back('0');
    }
    millis = std::atoi(fraction.c_str());
  }
  const std::int64_t days = DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
  *ts_ms = days * 86400000LL +
           (static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + second) * 1000LL +
           millis;
  return true;
}

//===----------------------------------------------------------------------===//
// 快照 MANIFEST 校验
//===----------------------------------------------------------------------===//

struct SnapshotManifestFields {
  std::int64_t version{0};
  std::int64_t index{0};
  std::int64_t term{0};
  std::uint64_t state_bytes{0};
  std::uint32_t state_crc{0};
};

/** 解析 SnapshotStore v2 MANIFEST（字段齐全、版本/取值合法），与 archiver 的严格口径一致。 */
auto ParseSnapshotManifest(const std::string &text, SnapshotManifestFields *fields, std::string *error) -> bool {
  std::map<std::string, std::string> raw;
  ParseFields(text, &raw);
  std::int64_t version = 0;
  std::int64_t index = 0;
  std::int64_t term = 0;
  std::int64_t state_bytes = 0;
  std::string crc_text;
  if (!FieldInt(raw, "version", &version) || !FieldInt(raw, "last_index", &index) ||
      !FieldInt(raw, "last_term", &term) || !FieldInt(raw, "state_bytes", &state_bytes) ||
      !FieldValue(raw, "state_crc", &crc_text)) {
    if (error != nullptr) {
      *error = "snapshot MANIFEST is missing required field(s) "
               "(version/last_index/last_term/state_bytes/state_crc)";
    }
    return false;
  }
  std::uint32_t crc = 0;
  if (!ParseHexU32(crc_text, &crc)) {
    if (error != nullptr) {
      *error = "snapshot MANIFEST has invalid state_crc '" + crc_text + "'";
    }
    return false;
  }
  if (version != kSnapshotManifestVersion) {
    if (error != nullptr) {
      *error = "unsupported snapshot MANIFEST version " + std::to_string(version) + " (want " +
               std::to_string(kSnapshotManifestVersion) + ")";
    }
    return false;
  }
  if (index <= 0) {
    if (error != nullptr) {
      *error = "snapshot MANIFEST last_index must be > 0 (got " + std::to_string(index) + ")";
    }
    return false;
  }
  if (term < 0) {
    if (error != nullptr) {
      *error = "snapshot MANIFEST last_term must be >= 0 (got " + std::to_string(term) + ")";
    }
    return false;
  }
  if (state_bytes < 0) {
    if (error != nullptr) {
      *error = "snapshot MANIFEST state_bytes must be >= 0 (got " + std::to_string(state_bytes) + ")";
    }
    return false;
  }
  fields->version = version;
  fields->index = index;
  fields->term = term;
  fields->state_bytes = static_cast<std::uint64_t>(state_bytes);
  fields->state_crc = crc;
  return true;
}

/**
 * 本地复核一代已下载快照：MANIFEST 可解析且 last_index == 期望 index；state.bin 的
 * 大小/CRC32 与 MANIFEST 完全一致。FetchGeneration 已做过一次，这里做第二次独立校验
 * （任务要求"校验快照 MANIFEST/state_crc"，且不信任单次下载结果）。
 */
auto ValidateFetchedSnapshot(const std::string &snapshot_root, int expected_index, SnapshotManifestFields *fields,
                             std::string *error) -> bool {
  const auto generation = PathJoin(snapshot_root, "snap-" + std::to_string(expected_index));
  const auto manifest_path = PathJoin(generation, "MANIFEST");
  const auto state_path = PathJoin(generation, "state.bin");
  std::string manifest_text;
  if (!ReadTextFile(manifest_path, &manifest_text)) {
    if (error != nullptr) {
      *error = "restored snapshot MANIFEST is missing: " + manifest_path;
    }
    return false;
  }
  SnapshotManifestFields parsed;
  std::string parse_error;
  if (!ParseSnapshotManifest(manifest_text, &parsed, &parse_error)) {
    if (error != nullptr) {
      *error = "restored snapshot " + generation + " is invalid: " + parse_error;
    }
    return false;
  }
  if (parsed.index != expected_index) {
    if (error != nullptr) {
      *error = "restored snapshot MANIFEST last_index=" + std::to_string(parsed.index) + " != expected " +
               std::to_string(expected_index);
    }
    return false;
  }
  std::string state;
  if (!ReadBinaryFile(state_path, &state)) {
    if (error != nullptr) {
      *error = "restored snapshot state.bin is missing: " + state_path;
    }
    return false;
  }
  if (static_cast<std::uint64_t>(state.size()) != parsed.state_bytes) {
    if (error != nullptr) {
      *error = "restored snapshot state.bin size " + std::to_string(state.size()) + " != MANIFEST state_bytes " +
               std::to_string(parsed.state_bytes);
    }
    return false;
  }
  const auto actual_crc = Crc32(state.data(), state.size());
  if (actual_crc != parsed.state_crc) {
    if (error != nullptr) {
      char expected_text[16];
      char actual_text[16];
      std::snprintf(expected_text, sizeof(expected_text), "%08x", parsed.state_crc);
      std::snprintf(actual_text, sizeof(actual_text), "%08x", actual_crc);
      *error = std::string("restored snapshot state.bin crc mismatch: MANIFEST state_crc=") + expected_text +
               " actual=" + actual_text;
    }
    return false;
  }
  *fields = parsed;
  return true;
}

//===----------------------------------------------------------------------===//
// WAL 归档错误分类（映射到 pitr_restore.sh 的退出码）
//===----------------------------------------------------------------------===//

auto ContainsAny(const std::string &text, const std::vector<const char *> &needles) -> bool {
  for (const auto *needle : needles) {
    if (text.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

/**
 * 把 `wal_archive::FetchFrom` 的失败串映射到退出码：
 *   - 归档集合里的 timeline 缺失/损坏 = 3（快照/timeline 非法一族；P0-2 口径，
 *     即使底层是 not-found/checksum 也优先归 3，绝不退化成 5/6 的信号）；
 *   - 对象不存在（manifest/段缺失）= 5（缺段；与 bash 里"归档目录不存在 = 5"同口径）；
 *   - manifest 合法但 0 段 = 7（WAL 在 target 之前就结束）；
 *   - 校验/格式问题（CRC、magic、manifest、截断、不连续）= 6；
 *   - 其余（本地目录/IO/参数）= 3。
 */
auto ClassifyWalFetchError(const std::string &message) -> ExitCode {
  if (message.find("timeline") != std::string::npos) {
    return ExitCode::kArchiveInvalid;
  }
  if (IsObjectNotFound(message) || message.find("not found: ") != std::string::npos) {
    return ExitCode::kWalGap;
  }
  if (message.find("lists no segments") != std::string::npos) {
    return ExitCode::kWalEndsBeforeTarget;
  }
  if (ContainsAny(message, {"checksum", "crc", "magic", "corrupt", "truncated", "discontinuity", "manifest",
                            "bad segment", "integrity", "malformed"})) {
    return ExitCode::kWalCorrupt;
  }
  return ExitCode::kArchiveInvalid;
}

//===----------------------------------------------------------------------===//
// 输出目录策略
//===----------------------------------------------------------------------===//

/**
 * 输出目录策略（与 pitr_restore.sh 一致）：
 *   - 不存在 → 创建；失败 = 3；
 *   - 存在但非目录 = 2；
 *   - 存在且非空且没有 --force = 2；
 *   - 有 --force → 只删除本工具的产物（snap/raft/hard_state.bin/PITR_INFO/PITR_WAL_META）。
 * @param created 回填"是否由本次运行创建"
 */
auto PrepareOutputDirectory(const RestoreOptions &options, bool *created, std::string *error) -> ExitCode {
  const fs::path out(options.out_dir);
  std::error_code fs_error;
  const bool exists = fs::exists(out, fs_error);
  if (fs_error) {
    return Fail(ExitCode::kArchiveInvalid, "cannot inspect output directory '" + options.out_dir + "': " +
                                               fs_error.message(),
                error);
  }
  if (!exists) {
    std::error_code create_error;
    fs::create_directories(out, create_error);
    if (create_error) {
      return Fail(ExitCode::kArchiveInvalid,
                  "cannot create output directory '" + options.out_dir + "': " + create_error.message(), error);
    }
    *created = true;
    return ExitCode::kOk;
  }
  if (!fs::is_directory(out, fs_error) || fs_error) {
    return Fail(ExitCode::kUsage, "output path is not a directory: " + options.out_dir, error);
  }
  std::error_code empty_error;
  const bool empty = fs::is_empty(out, empty_error);
  if (empty_error) {
    return Fail(ExitCode::kArchiveInvalid,
                "cannot inspect output directory '" + options.out_dir + "': " + empty_error.message(), error);
  }
  if (!empty && !options.force) {
    return Fail(ExitCode::kUsage, "output directory is not empty: " + options.out_dir + " (use --force to overwrite)",
                error);
  }
  if (options.force) {
    // 只清理本工具会写的条目，保留用户目录里其它文件（与 bash 脚本一致）。
    RemoveAllQuietly(PathJoin(options.out_dir, kSnapshotsDirectory));
    RemoveAllQuietly(PathJoin(options.out_dir, kRaftDirectory));
    RemoveAllQuietly(PathJoin(options.out_dir, kHardStateFileName));
    RemoveAllQuietly(PathJoin(options.out_dir, kPitrInfoFileName));
    RemoveAllQuietly(PathJoin(options.out_dir, kPitrWalMetaFileName));
  }
  return ExitCode::kOk;
}

//===----------------------------------------------------------------------===//
// target-time → index（WalTimeline）
//===----------------------------------------------------------------------===//

struct TimelineResolution {
  bool used{false};
  std::string source;
  std::int64_t index{0};
  std::int64_t resolved_time_ms{0};
};

/**
 * 解析 `--target-time`：读 WalTimeline，返回 `ts_ms` 之前（含）最后一条记录的 index。
 *
 * 时间线来源优先级（P0-2 归档闭环）：
 *   1) `--timeline <path>`（运维显式提供本地 `wal_timeline.jsonl`，兼容旧用法）；
 *   2) 默认使用**归档集合**里的 timeline：`wal_archive::FetchFrom` 会按 manifest
 *      记录的 size/crc/index_range/sha256 校验并把它落到
 *      `<work>/wal/wal_timeline.jsonl`，这里读同一份本地副本。
 * 归档集合没有 timeline（manifest 不记录 / 对象缺失）= 明确报错（退出码 3）——
 * **绝不**用快照/WAL 猜时间。
 */
auto ResolveTargetTime(const std::string &local_wal_dir, const RestoreOptions &options,
                       TimelineResolution *resolution, std::string *error) -> ExitCode {
  const auto target_ms = options.target_time_ms;
  std::string timeline_path;
  std::string source;

  if (!options.timeline_path.empty()) {
    timeline_path = options.timeline_path;
    source = "--timeline '" + options.timeline_path + "'";
    std::error_code exists_error;
    if (!fs::is_regular_file(fs::path(timeline_path), exists_error) || exists_error) {
      return Fail(ExitCode::kArchiveInvalid, "wal timeline file not found: " + timeline_path + " (--timeline)", error);
    }
  } else {
    timeline_path = PathJoin(local_wal_dir, kTimelineFileName);
    source = "archived wal timeline '" + timeline_path + "'";
    std::error_code exists_error;
    if (!fs::is_regular_file(fs::path(timeline_path), exists_error) || exists_error) {
      return Fail(ExitCode::kArchiveInvalid,
                  "no wal timeline in the archived collection under '" + local_wal_dir +
                      "' (the archive manifest does not describe a wal_timeline.jsonl object); "
                      "refusing to guess the target index from a time",
                  error);
    }
  }

  // 归档集合里的 timeline 已由 FetchFrom 按 manifest 校验过；这里再做一次
  // **严格只读**校验（不截断尾巴、不修文件）：任何坏行/回退 index 都明确报 3。
  std::string timeline_text;
  if (!ReadTextFile(timeline_path, &timeline_text)) {
    return Fail(ExitCode::kArchiveInvalid, "cannot read wal timeline " + source, error);
  }
  replication::WalTimelineFileInfo file_info;
  std::string validate_error;
  if (!replication::ValidateTimelineText(timeline_text, &file_info, &validate_error)) {
    return Fail(ExitCode::kArchiveInvalid,
                "wal timeline is corrupt in " + source + " (" + validate_error +
                    "); refusing to guess the target index",
                error);
  }
  if (file_info.records == 0) {
    return Fail(ExitCode::kArchiveInvalid, "wal timeline has no records: " + source, error);
  }

  WalTimeline timeline(timeline_path, false);
  std::string timeline_error;
  if (!timeline.Open(&timeline_error)) {
    return Fail(ExitCode::kArchiveInvalid, "cannot open wal timeline " + source + ": " + timeline_error, error);
  }
  std::vector<WalTimelineRecord> records;
  WalTimelineScanReport scan_report;
  if (!timeline.Scan(&records, &scan_report, &timeline_error)) {
    return Fail(ExitCode::kArchiveInvalid, "cannot read wal timeline " + source + ": " + timeline_error, error);
  }
  if (scan_report.corrupt_lines > 0) {
    return Fail(ExitCode::kArchiveInvalid,
                "wal timeline is corrupt (" + std::to_string(scan_report.corrupt_lines) + " corrupt line(s)) in " +
                    source + "; refusing to guess the target index",
                error);
  }
  if (records.empty()) {
    return Fail(ExitCode::kArchiveInvalid, "wal timeline has no records: " + source, error);
  }
  WalTimelineRecord record;
  if (!timeline.LookupRecordAtOrBefore(target_ms, &record)) {
    return Fail(ExitCode::kArchiveInvalid,
                "no wal timeline record at or before ts_ms=" + std::to_string(target_ms) + " in " + source +
                    " (timeline starts at index=" + std::to_string(records.front().index) +
                    " ts_ms=" + std::to_string(records.front().ts_ms) + "): cannot pin a target index",
                error);
  }
  if (record.index < 1) {
    return Fail(ExitCode::kArchiveInvalid,
                "wal timeline resolved a non-positive index " + std::to_string(record.index) + " from " + source,
                error);
  }
  if (record.index > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max())) {
    return Fail(ExitCode::kArchiveInvalid,
                "wal timeline resolved index " + std::to_string(record.index) + " out of int32 range from " + source,
                error);
  }
  resolution->used = true;
  resolution->source = source;
  resolution->index = record.index;
  resolution->resolved_time_ms = record.ts_ms;
  return ExitCode::kOk;
}

//===----------------------------------------------------------------------===//
// 恢复产物写出（WalLog / HardState 复用）
//===----------------------------------------------------------------------===//

/** 读 `<raft>/CURRENT` 的 base_index 并断言等于期望值。 */
auto VerifyCurrentBaseIndex(const std::string &raft_dir, int expected_base, std::string *error) -> bool {
  const auto current_path = PathJoin(raft_dir, "CURRENT");
  std::string current_text;
  if (!ReadTextFile(current_path, &current_text)) {
    if (error != nullptr) {
      *error = "restored WAL CURRENT is missing: " + current_path;
    }
    return false;
  }
  std::map<std::string, std::string> fields;
  ParseFields(current_text, &fields);
  std::int64_t base = 0;
  if (!FieldInt(fields, "base_index", &base)) {
    if (error != nullptr) {
      *error = "restored WAL CURRENT has no valid base_index: " + current_path;
    }
    return false;
  }
  if (base != static_cast<std::int64_t>(expected_base)) {
    if (error != nullptr) {
      *error = "restored WAL CURRENT base_index=" + std::to_string(base) + " != snapshot index=" +
               std::to_string(expected_base);
    }
    return false;
  }
  return true;
}

/** 快照-only 模式：WAL 目录里只允许一个"空活动段"（20B 段头，0 条记录）。 */
auto VerifyEmptyActiveSegment(const std::string &raft_dir, std::string *error) -> bool {
  std::error_code fs_error;
  int segment_count = 0;
  for (const auto &entry : fs::directory_iterator(fs::path(raft_dir), fs_error)) {
    const auto name = entry.path().filename().string();
    if (!(name.rfind("wal-", 0) == 0 && entry.path().extension() == ".log")) {
      continue;
    }
    segment_count++;
    std::error_code size_error;
    const auto size = fs::file_size(entry.path(), size_error);
    if (size_error) {
      if (error != nullptr) {
        *error = "cannot stat restored WAL segment '" + entry.path().string() + "': " + size_error.message();
      }
      return false;
    }
    if (size != replication::wal_archive::kSegmentHeaderBytes) {
      if (error != nullptr) {
        *error = "snapshot-only restore left records in '" + entry.path().string() + "' (" + std::to_string(size) +
                 " bytes)";
      }
      return false;
    }
  }
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot scan restored WAL dir '" + raft_dir + "': " + fs_error.message();
    }
    return false;
  }
  if (segment_count != 1) {
    if (error != nullptr) {
      *error = "snapshot-only restore produced " + std::to_string(segment_count) + " WAL segment(s), expected 1 empty";
    }
    return false;
  }
  return true;
}

/**
 * 用 C++ `WalLog` 写出截断后的 WAL：`SetBaseIndex(snapshot)` + `Open` 写 CURRENT +
 * 空活动段，`AppendBatch` 逐条写 WLS1 段（记录格式 WALR）。写完后用
 * `wal_archive::ListSegments` 做**严格回读自检**：段头/记录 CRC、段连续性、
 * index 范围与条数必须精确等于 `(snapshot, snapshot + records.size()]`。
 *
 * @param segments_emitted 回填包含重放记录的段数（快照-only 模式 = 0）
 */
auto WriteTruncatedWal(const std::string &raft_dir, int snapshot_index,
                       const std::vector<replication::wal_archive::RecordInfo> &records, int *segments_emitted,
                       std::string *error) -> bool {
  if (!EnsureDirectory(raft_dir, error)) {
    return false;
  }
  std::vector<WalEntry> entries;
  entries.reserve(records.size());
  for (const auto &record : records) {
    WalEntry entry;
    entry.term = record.term;
    entry.index = record.index;
    entry.lsn = record.lsn;
    entry.payload = record.payload;
    entries.push_back(std::move(entry));
  }

  std::string wal_error;
  {
    // 作用域结束即关闭活动段（析构里 fflush + fclose）；每条记录 Append 时已 fsync。
    WalLog wal(raft_dir);
    wal.SetBaseIndex(snapshot_index);
    if (!wal.Open(&wal_error)) {
      if (error != nullptr) {
        *error = "cannot create restored WAL dir '" + raft_dir + "': " + wal_error;
      }
      return false;
    }
    if (!entries.empty() && !wal.AppendBatch(entries, &wal_error)) {
      if (error != nullptr) {
        *error = "cannot write restored WAL records: " + wal_error;
      }
      return false;
    }
  }

  if (!VerifyCurrentBaseIndex(raft_dir, snapshot_index, error)) {
    return false;
  }
  if (entries.empty()) {
    *segments_emitted = 0;
    return VerifyEmptyActiveSegment(raft_dir, error);
  }

  std::vector<replication::wal_archive::SegmentInfo> segments;
  if (!replication::wal_archive::ListSegments(raft_dir, &segments, &wal_error)) {
    if (error != nullptr) {
      *error = "restored WAL failed strict re-scan: " + wal_error;
    }
    return false;
  }
  if (segments.empty()) {
    if (error != nullptr) {
      *error = "restored WAL has no segments";
    }
    return false;
  }
  const auto expected_first = static_cast<std::int64_t>(snapshot_index) + 1;
  const auto expected_last = expected_first + static_cast<std::int64_t>(entries.size()) - 1;
  if (static_cast<std::int64_t>(segments.front().start_index) != expected_first) {
    if (error != nullptr) {
      *error = "restored WAL starts at index=" + std::to_string(segments.front().start_index) +
               ", expected " + std::to_string(expected_first);
    }
    return false;
  }
  if (static_cast<std::int64_t>(segments.back().last_index) != expected_last) {
    if (error != nullptr) {
      *error = "restored WAL ends at index=" + std::to_string(segments.back().last_index) + ", expected " +
               std::to_string(expected_last);
    }
    return false;
  }
  std::uint64_t total_records = 0;
  for (const auto &segment : segments) {
    total_records += segment.record_count;
  }
  if (total_records != entries.size()) {
    if (error != nullptr) {
      *error = "restored WAL has " + std::to_string(total_records) + " record(s), expected " +
               std::to_string(entries.size());
    }
    return false;
  }
  *segments_emitted = static_cast<int>(segments.size());
  return true;
}

/** 写一份 HST1 并回读校验（term 精确、voted_for=-1）。 */
auto WriteAndVerifyHardState(const std::string &path, int expected_term, std::string *error) -> bool {
  const auto parent = fs::path(path).parent_path().string();
  if (!EnsureDirectory(parent, error)) {
    return false;
  }
  HardState hard_state(path);
  std::string save_error;
  if (!hard_state.Save(expected_term, -1, &save_error)) {
    if (error != nullptr) {
      *error = "cannot persist restored hard state '" + path + "': " + save_error;
    }
    return false;
  }
  HardState verify(path);
  std::string load_error;
  if (!verify.Load(&load_error)) {
    if (error != nullptr) {
      *error = "cannot read back restored hard state '" + path + "': " + load_error;
    }
    return false;
  }
  if (verify.Term() != expected_term || verify.VotedFor() != -1) {
    if (error != nullptr) {
      *error = "restored hard state verification failed at '" + path + "': term=" + std::to_string(verify.Term()) +
               " voted_for=" + std::to_string(verify.VotedFor());
    }
    return false;
  }
  return true;
}

//===----------------------------------------------------------------------===//
// 审计元数据
//===----------------------------------------------------------------------===//

auto FormatPitrInfo(const RestoreOptions &options, const RestoreReport &report, const std::string &created_at)
    -> std::string {
  std::ostringstream out;
  out << "format=1\n";
  out << "restore_mode=" << report.restore_mode << "\n";
  out << "snapshot_index=" << report.snapshot_index << "\n";
  out << "snapshot_term=" << report.snapshot_term << "\n";
  out << "target_index=" << report.target_index << "\n";
  out << "target_term=" << report.target_term << "\n";
  out << "last_wal_index=" << report.last_wal_index << "\n";
  out << "last_wal_term=" << report.last_wal_term << "\n";
  out << "records_replayed=" << report.records_replayed << "\n";
  out << "segments_emitted=" << report.segments_emitted << "\n";
  out << "hard_state_term=" << report.hard_state_term << "\n";
  out << "voted_for=-1\n";
  out << "state_machine=" << options.state_machine << "\n";
  out << "snapshot_dir=" << PathJoin(options.out_dir, kSnapshotsDirectory) << "\n";
  out << "snapshot_generation=" << report.snapshot_generation << "\n";
  out << "wal_dir=" << report.wal_dir << "\n";
  out << "hard_state_file=" << report.hard_state_file << "\n";
  out << "hard_state_raft=" << report.hard_state_raft_file << "\n";
  out << "source_object_store_uri=" << report.object_store_uri << "\n";
  out << "source_archive_prefix=" << (report.archive_prefix.empty() ? std::string("<root>") : report.archive_prefix)
      << "\n";
  if (report.timeline_used) {
    out << "target_time_ms=" << report.target_time_ms << "\n";
    out << "resolved_target_time_ms=" << report.resolved_time_ms << "\n";
    out << "timeline_source=" << report.timeline_source << "\n";
  }
  out << "created_at_utc=" << created_at << "\n";
  return out.str();
}

auto FormatPitrWalMeta(const RestoreOptions &options, const RestoreReport &report, const std::string &created_at,
                       std::uint64_t snapshot_state_bytes, std::uint32_t snapshot_state_crc) -> std::string {
  std::ostringstream out;
  out << "format=1\n";
  out << "restore_mode=" << report.restore_mode << "\n";
  out << "snapshot_index=" << report.snapshot_index << "\n";
  out << "snapshot_term=" << report.snapshot_term << "\n";
  out << "target_index=" << report.target_index << "\n";
  out << "target_term=" << report.target_term << "\n";
  out << "last_wal_index=" << report.last_wal_index << "\n";
  out << "last_wal_term=" << report.last_wal_term << "\n";
  out << "records_replayed=" << report.records_replayed << "\n";
  out << "segments_emitted=" << report.segments_emitted << "\n";
  out << "hard_state_term=" << report.hard_state_term << "\n";
  out << "voted_for=-1\n";
  out << "state_machine=" << options.state_machine << "\n";
  out << "snapshot_state_bytes=" << snapshot_state_bytes << "\n";
  char crc_buffer[16];
  std::snprintf(crc_buffer, sizeof(crc_buffer), "%08x", snapshot_state_crc);
  out << "snapshot_state_crc=" << crc_buffer << "\n";
  out << "source_snapshot_generation=" << report.object_store_uri << "/"
      << (report.archive_prefix.empty() ? std::string() : report.archive_prefix + "/") << "snapshots/snap-"
      << report.snapshot_index << "\n";
  out << "source_wal_archive=" << report.object_store_uri << "/"
      << (report.archive_prefix.empty() ? std::string() : report.archive_prefix + "/") << "wal\n";
  out << "created_at_utc=" << created_at << "\n";
  return out.str();
}

}  // namespace

//===----------------------------------------------------------------------===//
// 公开 API
//===----------------------------------------------------------------------===//

auto ExitCodeValue(ExitCode code) -> int { return static_cast<int>(code); }

auto ExitCodeName(ExitCode code) -> const char * {
  switch (code) {
    case ExitCode::kOk:
      return "ok";
    case ExitCode::kUsage:
      return "usage";
    case ExitCode::kArchiveInvalid:
      return "archive-invalid";
    case ExitCode::kTargetNotAfterSnapshot:
      return "target-not-after-snapshot";
    case ExitCode::kWalGap:
      return "wal-gap";
    case ExitCode::kWalCorrupt:
      return "wal-corrupt";
    case ExitCode::kWalEndsBeforeTarget:
      return "wal-ends-before-target";
  }
  return "unknown";
}

auto ParseTargetTime(const std::string &text, std::int64_t *ts_ms) -> bool {
  if (ts_ms == nullptr || text.empty()) {
    return false;
  }
  if (IsAsciiDigits(text)) {
    // 纯整数 = Unix 毫秒（与 WalTimelineRecord::ts_ms 同口径）。
    if (text.size() > 18) {
      return false;  // 超出 int64 合理范围（远大于公元 9999 年）
    }
    errno = 0;
    char *end = nullptr;
    const long long parsed = std::strtoll(text.c_str(), &end, 10);
    if (errno == ERANGE || end == nullptr || *end != '\0') {
      return false;
    }
    *ts_ms = static_cast<std::int64_t>(parsed);
    return true;
  }
  return ParseIso8601Utc(text, ts_ms);
}

auto RunRestore(const RestoreOptions &options, RestoreReport *report, std::string *error) -> ExitCode {
  if (error != nullptr) {
    error->clear();
  }

  // ---- 0) 参数语义校验（main 已做语法层；这里保证直接调用 API 也安全）--------
  if (options.out_dir.empty()) {
    return Fail(ExitCode::kUsage, "--out must not be empty", error);
  }
  if (options.object_store_uri.empty()) {
    return Fail(ExitCode::kUsage, "--object-store-uri must not be empty", error);
  }
  if (options.has_snapshot_index && options.snapshot_index <= 0) {
    return Fail(ExitCode::kUsage, "--snapshot-index must be a positive integer", error);
  }
  if (options.has_target_index && options.target_index <= 0) {
    return Fail(ExitCode::kUsage, "--target-index must be a positive integer", error);
  }
  if (options.has_target_time && options.target_time_ms < 0) {
    return Fail(ExitCode::kUsage, "--target-time must not be negative", error);
  }
  if (options.has_target_index && options.has_target_time) {
    return Fail(ExitCode::kUsage, "--target-index and --target-time are mutually exclusive", error);
  }
  const bool has_any_target =
      options.has_snapshot_index || options.has_target_index || options.has_target_time;
  if (!has_any_target) {
    return Fail(ExitCode::kUsage,
                "one of --snapshot-index/--target-index/--target-time is required", error);
  }
  if (options.state_machine != "kv" && options.state_machine != "log") {
    return Fail(ExitCode::kUsage, "--state-machine must be 'kv' or 'log'", error);
  }

  // ---- 1) 对象存储 + 输出目录策略 --------------------------------------------
  std::string store_error;
  auto store = MakeObjectStore(options.object_store_uri, &store_error);
  if (store == nullptr) {
    return Fail(ExitCode::kUsage,
                "object store URI is unusable in this build: " + options.object_store_uri + " (" + store_error + ")",
                error);
  }

  bool created_out = false;
  ExitCode code = PrepareOutputDirectory(options, &created_out, error);
  if (code != ExitCode::kOk) {
    return code;
  }
  CreatedOutputGuard output_guard{options.out_dir, created_out, true};

  // ---- 2) WAL 归档集合（段 + timeline）：--target-time 必须先拿到并校验 ----
  std::string work_dir;
  TemporaryDirectoryGuard work_guard;
  std::string local_wal_dir;
  bool wal_fetched = false;
  const std::string wal_prefix = JoinKey(options.archive_prefix, "wal");

  auto ensure_work_dir = [&]() -> bool {
    if (!work_dir.empty()) {
      return true;
    }
    work_dir = MakeUniqueWorkDir();
    if (work_dir.empty()) {
      return false;
    }
    work_guard.path = work_dir;
    return true;
  };
  /** 下载并校验 WAL 归档集合（manifest + 段 + timeline）；返回退出码。 */
  auto fetch_wal_archive = [&](std::string *fetch_error) -> ExitCode {
    if (wal_fetched) {
      return ExitCode::kOk;
    }
    if (fetch_error != nullptr) {
      fetch_error->clear();
    }
    if (!ensure_work_dir()) {
      if (fetch_error != nullptr) {
        *fetch_error = "cannot create a temporary work directory";
      }
      return ExitCode::kArchiveInvalid;
    }
    local_wal_dir = PathJoin(work_dir, "wal");
    std::string error_text;
    if (!replication::wal_archive::FetchFrom(store.get(), wal_prefix, local_wal_dir, &error_text)) {
      if (fetch_error != nullptr) {
        *fetch_error = error_text;
      }
      return ClassifyWalFetchError(error_text);
    }
    wal_fetched = true;
    return ExitCode::kOk;
  };

  // ---- 3) --target-time → index（只信归档集合里的 WalTimeline） --------------
  TimelineResolution resolution;
  if (options.has_target_time) {
    std::string wal_fetch_error;
    code = fetch_wal_archive(&wal_fetch_error);
    if (code != ExitCode::kOk) {
      return Fail(code,
                  "cannot fetch WAL archive '" + wal_prefix + "' from " + store->Uri() + ": " + wal_fetch_error +
                      "; refusing to guess the target index from a time",
                  error);
    }
    code = ResolveTargetTime(local_wal_dir, options, &resolution, error);
    if (code != ExitCode::kOk) {
      return code;
    }
  }

  int requested_target = 0;  // 0 = snapshot-only（没有重放目标）
  if (options.has_target_index) {
    requested_target = options.target_index;
  } else if (resolution.used) {
    requested_target = static_cast<int>(resolution.index);
  }

  // ---- 3) 选快照世代并下载 ---------------------------------------------------
  SnapshotArchiverOptions archiver_options;
  archiver_options.key_prefix = options.archive_prefix;
  SnapshotArchiver archiver(std::string(), store.get(), archiver_options);

  std::vector<SnapshotArchiveInfo> generations;
  std::string list_error;
  if (!archiver.ListArchived(&generations, &list_error)) {
    return Fail(ExitCode::kArchiveInvalid,
                "cannot list archived snapshot generations (prefix " + DescribePrefix(options.archive_prefix) +
                    "): " + list_error,
                error);
  }

  int chosen_snapshot = 0;
  if (options.has_snapshot_index) {
    chosen_snapshot = options.snapshot_index;
    const auto match = std::find_if(generations.begin(), generations.end(),
                                    [chosen_snapshot](const SnapshotArchiveInfo &info) {
                                      return info.index == chosen_snapshot;
                                    });
    if (match == generations.end()) {
      return Fail(ExitCode::kArchiveInvalid,
                  "snapshot generation snap-" + std::to_string(chosen_snapshot) + " is not archived (prefix " +
                      DescribePrefix(options.archive_prefix) + ")",
                  error);
    }
  } else {
    for (const auto &info : generations) {
      if (info.index <= requested_target && info.index > chosen_snapshot) {
        chosen_snapshot = info.index;
      }
    }
    if (chosen_snapshot == 0) {
      return Fail(ExitCode::kArchiveInvalid,
                  "no archived snapshot generation with index <= target=" + std::to_string(requested_target) +
                      " (prefix " + DescribePrefix(options.archive_prefix) + ")",
                  error);
    }
  }

  const auto snapshot_root = PathJoin(options.out_dir, kSnapshotsDirectory);
  std::string fetch_error;
  if (!archiver.FetchGeneration(chosen_snapshot, snapshot_root, &fetch_error)) {
    return Fail(ExitCode::kArchiveInvalid,
                "cannot fetch archived snapshot snap-" + std::to_string(chosen_snapshot) + ": " + fetch_error, error);
  }
  SnapshotManifestFields snapshot_fields;
  std::string validate_error;
  if (!ValidateFetchedSnapshot(snapshot_root, chosen_snapshot, &snapshot_fields, &validate_error)) {
    return Fail(ExitCode::kArchiveInvalid, validate_error, error);
  }
  const int snapshot_index = static_cast<int>(snapshot_fields.index);
  const int snapshot_term = static_cast<int>(snapshot_fields.term);

  // ---- 4) 目标 index 与"必须晚于快照"约束 -----------------------------------
  const bool replay_wal = options.has_target_index || options.has_target_time;
  if (replay_wal && requested_target <= snapshot_index) {
    return Fail(ExitCode::kTargetNotAfterSnapshot,
                "target=" + std::to_string(requested_target) + " must be > snapshot index=" +
                    std::to_string(snapshot_index) +
                    " (restore to the snapshot point is not a PITR replay; use --snapshot-index " +
                    std::to_string(snapshot_index) + " for a snapshot-only restore)",
                error);
  }

  RestoreReport local_report;
  local_report.snapshot_index = snapshot_index;
  local_report.snapshot_term = snapshot_term;
  local_report.snapshot_generation = PathJoin(snapshot_root, "snap-" + std::to_string(snapshot_index));
  local_report.wal_dir = PathJoin(options.out_dir, kRaftDirectory);
  local_report.hard_state_file = PathJoin(options.out_dir, kHardStateFileName);
  local_report.hard_state_raft_file = PathJoin(local_report.wal_dir, kHardStateFileName);
  local_report.object_store_uri = store->Uri();
  local_report.archive_prefix = options.archive_prefix;
  local_report.timeline_used = resolution.used;
  local_report.timeline_source = resolution.source;
  local_report.target_time_ms = options.target_time_ms;
  local_report.resolved_time_ms = resolution.resolved_time_ms;

  int hard_state_term = snapshot_term;
  int target_index = snapshot_index;
  int target_term = snapshot_term;
  std::vector<replication::wal_archive::RecordInfo> records;

  if (replay_wal) {
    // ---- 5) 下载 WAL 归档集合（若 --target-time 已下载则复用）+ 截断区间校验 --
    if (!wal_fetched) {
      std::string wal_fetch_error;
      const auto fetch_code = fetch_wal_archive(&wal_fetch_error);
      if (fetch_code != ExitCode::kOk) {
        return Fail(fetch_code,
                    "cannot fetch WAL archive '" + wal_prefix + "' from " + store->Uri() + ": " + wal_fetch_error,
                    error);
      }
    }
    const auto &local_wal = local_wal_dir;

    std::vector<replication::wal_archive::SegmentInfo> archived_segments;
    std::string scan_error;
    if (!replication::wal_archive::ListSegments(local_wal, &archived_segments, &scan_error)) {
      return Fail(ExitCode::kWalCorrupt, "fetched WAL archive is corrupt: " + scan_error, error);
    }
    if (archived_segments.empty()) {
      return Fail(ExitCode::kWalEndsBeforeTarget,
                  "WAL archive has no wal-*.log segments: '" + wal_prefix + "'", error);
    }
    const int archived_first = archived_segments.front().start_index;
    const int archived_last = archived_segments.back().last_index;
    if (requested_target > archived_last) {
      return Fail(ExitCode::kWalEndsBeforeTarget,
                  "WAL archive ends at index=" + std::to_string(archived_last) + ", cannot reach target=" +
                      std::to_string(requested_target),
                  error);
    }
    const int expected_first = snapshot_index + 1;
    if (archived_first > expected_first) {
      return Fail(ExitCode::kWalGap,
                  "WAL archive gap: missing index=" + std::to_string(expected_first) + " (archive starts at index=" +
                      std::to_string(archived_first) + ", snapshot index=" + std::to_string(snapshot_index) + ")",
                  error);
    }
    if (!replication::wal_archive::ScanRecords(local_wal, expected_first, requested_target, &records, &scan_error)) {
      return Fail(ExitCode::kWalCorrupt,
                  "cannot scan WAL archive records [" + std::to_string(expected_first) + ", " +
                      std::to_string(requested_target) + "]: " + scan_error,
                  error);
    }
    const auto expected_records = static_cast<std::size_t>(requested_target - snapshot_index);
    if (records.size() != expected_records) {
      return Fail(ExitCode::kWalGap,
                  "WAL archive is missing records in (" + std::to_string(snapshot_index) + ", " +
                      std::to_string(requested_target) + "]: got " + std::to_string(records.size()) + ", want " +
                      std::to_string(expected_records),
                  error);
    }
    for (std::size_t offset = 0; offset < records.size(); offset++) {
      const auto expected_index = static_cast<int>(expected_first + static_cast<int>(offset));
      if (records[offset].index != expected_index) {
        return Fail(ExitCode::kWalGap,
                    "WAL archive record order mismatch: got index=" + std::to_string(records[offset].index) +
                        ", expected " + std::to_string(expected_index),
                    error);
      }
    }
    target_index = requested_target;
    target_term = records.back().term;
    for (const auto &record : records) {
      hard_state_term = std::max(hard_state_term, record.term);
    }
  }

  // ---- 6) 写出恢复布局（WAL 段 + CURRENT + hard_state） ----------------------
  int segments_emitted = 0;
  std::string write_error;
  if (!WriteTruncatedWal(local_report.wal_dir, snapshot_index, records, &segments_emitted, &write_error)) {
    return Fail(ExitCode::kArchiveInvalid, "cannot write restored WAL layout: " + write_error, error);
  }
  if (!WriteAndVerifyHardState(local_report.hard_state_file, hard_state_term, &write_error)) {
    return Fail(ExitCode::kArchiveInvalid, "cannot write restored hard state: " + write_error, error);
  }
  if (!WriteAndVerifyHardState(local_report.hard_state_raft_file, hard_state_term, &write_error)) {
    return Fail(ExitCode::kArchiveInvalid, "cannot write restored hard state (raft dir): " + write_error, error);
  }

  // ---- 7) 填充 report + 审计元数据 ------------------------------------------
  local_report.restore_mode = replay_wal ? "snapshot+truncated_wal" : "snapshot_only";
  local_report.target_index = target_index;
  local_report.target_term = target_term;
  local_report.last_wal_index = target_index;
  local_report.last_wal_term = target_term;
  local_report.records_replayed = static_cast<int>(records.size());
  local_report.segments_emitted = segments_emitted;
  local_report.hard_state_term = hard_state_term;

  if (replay_wal) {
    // 与 pitr_restore.sh 的自检同口径：截断后最后 index 必须精确等于 target。
    const int expected_last = static_cast<int>(requested_target);
    std::vector<replication::wal_archive::RecordInfo> verify_records;
    std::string verify_error;
    if (!replication::wal_archive::ScanRecords(local_report.wal_dir, snapshot_index + 1, expected_last,
                                               &verify_records, &verify_error)) {
      return Fail(ExitCode::kArchiveInvalid,
                  "restored WAL failed post-write verification: " + verify_error + "; expected last_wal_index=" +
                      std::to_string(expected_last),
                  error);
    }
    if (verify_records.empty() || verify_records.back().index != expected_last) {
      return Fail(ExitCode::kArchiveInvalid,
                  "restored WAL last_wal_index=" +
                      std::to_string(verify_records.empty() ? 0 : verify_records.back().index) + " != target=" +
                      std::to_string(expected_last),
                  error);
    }
  }

  const std::string created_at = CurrentUtcString();
  WriteTextFile(PathJoin(options.out_dir, kPitrInfoFileName),
                FormatPitrInfo(options, local_report, created_at));
  WriteTextFile(PathJoin(options.out_dir, kPitrWalMetaFileName),
                FormatPitrWalMeta(options, local_report, created_at, snapshot_fields.state_bytes,
                                  snapshot_fields.state_crc));
  std::error_code fs_error;
  if (!fs::exists(PathJoin(options.out_dir, kPitrInfoFileName), fs_error) ||
      !fs::exists(PathJoin(options.out_dir, kPitrWalMetaFileName), fs_error)) {
    return Fail(ExitCode::kArchiveInvalid, "cannot write PITR_INFO/PITR_WAL_META under '" + options.out_dir + "'",
                error);
  }

  if (report != nullptr) {
    *report = local_report;
  }
  output_guard.armed = false;  // 成功：保留输出
  return ExitCode::kOk;
}

}  // namespace bustub::pitr
