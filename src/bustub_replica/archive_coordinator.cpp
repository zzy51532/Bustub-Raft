//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// archive_coordinator.cpp
//
// Identification: src/bustub_replica/archive_coordinator.cpp
//
// Phase 7 P1：归档调度器实现（详见头文件注释）。
//
// 全部本地操作都是**只读扫描**：
//   - SnapshotStore 目录：只枚举 `snap-<index>/{MANIFEST,state.bin}` 完整代；
//   - WAL 归档目录：只枚举 `wal-<start>.log` 段文件（不解析段内容，
//     段内容校验由 Phase 6 的 `wal_archive::CopyTo` 负责）。
// 真正的上传全部委托给 `ReplicaArchiveService`（它自己就是幂等的）。
//
//===----------------------------------------------------------------------===//

#include "bustub_replica/archive_coordinator.h"

#include <algorithm>
#include <cerrno>
#include <chrono>  // NOLINT
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "bustub_replica/replica_archive_service.h"
#include "replication/log.h"
#include "replication/wal_archive.h"

namespace bustub::replica {

namespace {

namespace fs = std::filesystem;

/** 状态文件名（落在 `<data_dir>/archive_state.json`；与文档/验收口径逐字一致）。 */
constexpr const char *kStateFileName = "archive_state.json";

void SetError(std::string *error, const std::string &message) {
  if (error != nullptr) {
    *error = message;
  }
}

auto NowMs() -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

/** 日志里的工作项类型标签（scan / snapshot / wal）。 */
auto KindLabel(int kind) -> const char * {
  switch (kind) {
    case 0:
      return "scan";
    case 1:
      return "snapshot";
    case 2:
      return "wal";
    default:
      return "unknown";
  }
}

// ────────────────────────────────────────────────────────────────────────────
// 本地只读扫描（快照完整代 / WAL 归档段）
// ────────────────────────────────────────────────────────────────────────────

auto IsRegularFile(const fs::path &path) -> bool {
  std::error_code status_error;
  const auto status = fs::symlink_status(path, status_error);
  return !status_error && fs::is_regular_file(status);
}

/** `snap-<index>` 目录名解析（index > 0、无前导 0；与 SnapshotStore 命名一致）。 */
auto ParseSnapshotGenerationName(const std::string &name, int *index) -> bool {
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
  for (const char digit : digits) {
    if (digit < '0' || digit > '9') {
      return false;
    }
    value = value * 10 + static_cast<std::int64_t>(digit - '0');
  }
  if (value <= 0 || value > 2147483647LL) {
    return false;
  }
  *index = static_cast<int>(value);
  return true;
}

/**
 * 枚举本地 SnapshotStore 的"完整代"：`snap-<index>/` 同时存在 `MANIFEST` 与 `state.bin`。
 * 目录不存在 = 空（不是错误）；按 index 升序输出。
 */
auto ListCompleteSnapshotGenerations(const std::string &snapshot_dir, std::vector<int> *indices, std::string *error)
    -> bool {
  indices->clear();
  std::error_code status_error;
  const auto status = fs::symlink_status(snapshot_dir, status_error);
  if (status_error == std::errc::no_such_file_or_directory) {
    return true;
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
    if (ParseSnapshotGenerationName(entry.path().filename().string(), &index) &&
        IsRegularFile(entry.path() / "MANIFEST") && IsRegularFile(entry.path() / "state.bin")) {
      indices->push_back(index);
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

/** `wal-<start>.log` 段文件名解析（start > 0；零填充位数不敏感，与 WalLog 命名兼容）。 */
auto ParseWalSegmentFileName(const std::string &name, int *start_index) -> bool {
  constexpr std::size_t kPrefixBytes = 4;  // "wal-"
  constexpr std::size_t kSuffixBytes = 4;  // ".log"
  if (name.size() <= kPrefixBytes + kSuffixBytes || name.compare(0, kPrefixBytes, "wal-") != 0 ||
      name.compare(name.size() - kSuffixBytes, kSuffixBytes, ".log") != 0) {
    return false;
  }
  const auto digits = name.substr(kPrefixBytes, name.size() - kPrefixBytes - kSuffixBytes);
  if (digits.size() > 10) {
    return false;
  }
  std::int64_t value = 0;
  for (const char digit : digits) {
    if (digit < '0' || digit > '9') {
      return false;
    }
    value = value * 10 + static_cast<std::int64_t>(digit - '0');
  }
  if (value <= 0 || value > 2147483647LL) {
    return false;
  }
  *start_index = static_cast<int>(value);
  return true;
}

/** 枚举 WAL 归档目录里的段文件起始 index（目录不存在/为空 = 空列表；升序）。 */
auto ListWalSegmentStarts(const std::string &archive_dir, std::vector<int> *starts, std::string *error) -> bool {
  starts->clear();
  std::error_code status_error;
  const auto status = fs::symlink_status(archive_dir, status_error);
  if (status_error == std::errc::no_such_file_or_directory) {
    return true;
  }
  if (status_error) {
    SetError(error, "cannot stat WAL archive directory '" + archive_dir + "': " + status_error.message());
    return false;
  }
  if (!fs::exists(status)) {
    return true;
  }
  if (!fs::is_directory(status)) {
    SetError(error, "WAL archive directory is not a directory: '" + archive_dir + "'");
    return false;
  }

  std::error_code iterate_error;
  fs::directory_iterator iterator(archive_dir, iterate_error);
  if (iterate_error) {
    SetError(error, "cannot read WAL archive directory '" + archive_dir + "': " + iterate_error.message());
    return false;
  }
  const fs::directory_iterator end;
  while (iterator != end) {
    const auto entry = *iterator;
    int start_index = 0;
    if (ParseWalSegmentFileName(entry.path().filename().string(), &start_index) && IsRegularFile(entry.path())) {
      starts->push_back(start_index);
    }
    iterator.increment(iterate_error);
    if (iterate_error) {
      SetError(error, "cannot read WAL archive directory '" + archive_dir + "': " + iterate_error.message());
      return false;
    }
  }
  std::sort(starts->begin(), starts->end());
  return true;
}

// ────────────────────────────────────────────────────────────────────────────
// archive_state.json（极简 JSON：只有本文件需要的写入/解析，不引入 JSON 依赖）
// ────────────────────────────────────────────────────────────────────────────

auto JsonEscape(const std::string &value) -> std::string {
  std::string escaped;
  escaped.reserve(value.size() + 8);
  for (const unsigned char character : value) {
    switch (character) {
      case '"':
        escaped += "\\\"";
        break;
      case '\\':
        escaped += "\\\\";
        break;
      case '\n':
        escaped += "\\n";
        break;
      case '\r':
        escaped += "\\r";
        break;
      case '\t':
        escaped += "\\t";
        break;
      default:
        if (character < 0x20) {
          char buffer[8] = {};
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(character));
          escaped += buffer;
        } else {
          escaped.push_back(static_cast<char>(character));
        }
        break;
    }
  }
  return escaped;
}

auto FormatStateJson(int last_snapshot_index, int last_wal_index, const std::string &last_error,
                     std::int64_t updated_at_ms) -> std::string {
  std::ostringstream output;
  output << "{\n"
         << "  \"last_snapshot_index\": " << last_snapshot_index << ",\n"
         << "  \"last_wal_index\": " << last_wal_index << ",\n"
         << "  \"last_error\": \"" << JsonEscape(last_error) << "\",\n"
         << "  \"updated_at\": " << updated_at_ms << "\n"
         << "}\n";
  return output.str();
}

auto SkipWhitespace(const std::string &text, std::size_t position) -> std::size_t {
  while (position < text.size() && (text[position] == ' ' || text[position] == '\t' || text[position] == '\n' ||
                                    text[position] == '\r')) {
    position++;
  }
  return position;
}

/** 定位 `"key":` 之后的第一个非空白字符位置（找不到返回 false）。 */
auto LocateJsonValue(const std::string &text, const std::string &key, std::size_t *value_position) -> bool {
  const std::string needle = "\"" + key + "\"";
  const auto key_position = text.find(needle);
  if (key_position == std::string::npos) {
    return false;
  }
  const auto colon_position = text.find(':', key_position + needle.size());
  if (colon_position == std::string::npos) {
    return false;
  }
  *value_position = SkipWhitespace(text, colon_position + 1);
  return true;
}

auto ParseJsonInt(const std::string &text, std::size_t position, std::int64_t *value) -> bool {
  if (position >= text.size()) {
    return false;
  }
  errno = 0;
  const char *begin = text.c_str() + position;
  char *end = nullptr;
  const long long parsed = std::strtoll(begin, &end, 10);
  if (end == begin || errno == ERANGE) {
    return false;
  }
  *value = static_cast<std::int64_t>(parsed);
  return true;
}

/** UTF-16 code unit → UTF-8（\\uXXXX 转义；BMP 足够，本文件的 error 串不会用代理对）。 */
void AppendUtf8(std::string *output, unsigned code_unit) {
  if (code_unit <= 0x7FU) {
    output->push_back(static_cast<char>(code_unit));
  } else if (code_unit <= 0x7FFU) {
    output->push_back(static_cast<char>(0xC0U | (code_unit >> 6U)));
    output->push_back(static_cast<char>(0x80U | (code_unit & 0x3FU)));
  } else {
    output->push_back(static_cast<char>(0xE0U | (code_unit >> 12U)));
    output->push_back(static_cast<char>(0x80U | ((code_unit >> 6U) & 0x3FU)));
    output->push_back(static_cast<char>(0x80U | (code_unit & 0x3FU)));
  }
}

auto ParseJsonString(const std::string &text, std::size_t position, std::string *value) -> bool {
  if (position >= text.size() || text[position] != '"') {
    return false;
  }
  position++;
  std::string parsed;
  while (position < text.size()) {
    const char character = text[position++];
    if (character == '"') {
      *value = std::move(parsed);
      return true;
    }
    if (character != '\\') {
      parsed.push_back(character);
      continue;
    }
    if (position >= text.size()) {
      return false;
    }
    const char escape = text[position++];
    switch (escape) {
      case '"':
        parsed.push_back('"');
        break;
      case '\\':
        parsed.push_back('\\');
        break;
      case '/':
        parsed.push_back('/');
        break;
      case 'b':
        parsed.push_back('\b');
        break;
      case 'f':
        parsed.push_back('\f');
        break;
      case 'n':
        parsed.push_back('\n');
        break;
      case 'r':
        parsed.push_back('\r');
        break;
      case 't':
        parsed.push_back('\t');
        break;
      case 'u': {
        if (position + 4 > text.size()) {
          return false;
        }
        unsigned code_unit = 0;
        for (int digit = 0; digit < 4; digit++) {
          const char hex = text[position++];
          code_unit <<= 4U;
          if (hex >= '0' && hex <= '9') {
            code_unit |= static_cast<unsigned>(hex - '0');
          } else if (hex >= 'a' && hex <= 'f') {
            code_unit |= static_cast<unsigned>(hex - 'a' + 10);
          } else if (hex >= 'A' && hex <= 'F') {
            code_unit |= static_cast<unsigned>(hex - 'A' + 10);
          } else {
            return false;
          }
        }
        AppendUtf8(&parsed, code_unit);
        break;
      }
      default:
        return false;
    }
  }
  return false;
}

/** 缺字段 = 保留默认值；字段存在但格式错 = 失败（按损坏状态处理，重扫一遍即可恢复）。 */
auto FindIntField(const std::string &text, const std::string &key, std::int64_t *value) -> bool {
  std::size_t position = 0;
  if (!LocateJsonValue(text, key, &position)) {
    return true;
  }
  return ParseJsonInt(text, position, value);
}

struct ArchiveStateSnapshot {
  int last_snapshot_index{0};
  int last_wal_index{0};
  std::string last_error;
  std::int64_t updated_at_ms{0};
};

auto ParseStateJson(const std::string &text, ArchiveStateSnapshot *state) -> bool {
  std::int64_t last_snapshot_index = 0;
  std::int64_t last_wal_index = 0;
  std::int64_t updated_at_ms = 0;
  if (!FindIntField(text, "last_snapshot_index", &last_snapshot_index) ||
      !FindIntField(text, "last_wal_index", &last_wal_index) || !FindIntField(text, "updated_at", &updated_at_ms)) {
    return false;
  }
  std::string last_error;
  std::size_t error_position = 0;
  if (LocateJsonValue(text, "last_error", &error_position) && !ParseJsonString(text, error_position, &last_error)) {
    return false;
  }
  state->last_snapshot_index = static_cast<int>(std::max<std::int64_t>(0, last_snapshot_index));
  state->last_wal_index = static_cast<int>(std::max<std::int64_t>(0, last_wal_index));
  state->last_error = std::move(last_error);
  state->updated_at_ms = updated_at_ms;
  return true;
}

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 构造 / 析构 / 生命周期
// ────────────────────────────────────────────────────────────────────────────

ArchiveCoordinator::ArchiveCoordinator(ArchiveCoordinatorOptions options, ReplicaArchiveService *service)
    : options_(std::move(options)), service_(service), enabled_(service != nullptr && service->Enabled()) {
  if (options_.interval_ms < 1) {
    options_.interval_ms = 1;
  }
  if (options_.max_queue < 1) {
    options_.max_queue = 1;
  }
  if (options_.max_retries < 1) {
    options_.max_retries = 1;
  }
  if (options_.retry_backoff_ms < 0) {
    options_.retry_backoff_ms = 0;
  }
}

ArchiveCoordinator::ArchiveCoordinator(ReplicaArchiveService *service)
    : ArchiveCoordinator(ArchiveCoordinatorOptions{}, service) {}

ArchiveCoordinator::~ArchiveCoordinator() { Stop(true); }

auto ArchiveCoordinator::Start(std::string *error) -> bool {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (!enabled_) {
      SetError(error, "archive coordinator is disabled: no object store configured (config.object_store_uri is empty)");
      return false;
    }
    if (lifecycle_ == Lifecycle::kStopped) {
      SetError(error, "archive coordinator is one-shot: Stop() was already called; create a new coordinator");
      return false;
    }
    if (lifecycle_ == Lifecycle::kRunning && running_) {
      return true;  // 幂等：已在运行
    }
    if (!state_loaded_) {
      state_loaded_ = true;
      LoadStateLocked();  // 损坏/缺失都不阻塞启动（远端归档幂等，重扫安全）
    }
    lifecycle_ = Lifecycle::kRunning;
    running_ = true;
    stop_requested_ = false;
    flush_on_stop_ = false;
    final_scan_done_ = false;
    stop_join_started_ = false;
  }
  try {
    worker_ = std::thread([this] { WorkerLoop(); });
  } catch (const std::exception &exception) {
    std::lock_guard<std::mutex> guard(mutex_);
    running_ = false;
    lifecycle_ = Lifecycle::kStopped;
    SetError(error, std::string("archive coordinator: cannot start worker thread: ") + exception.what());
    return false;
  } catch (...) {
    std::lock_guard<std::mutex> guard(mutex_);
    running_ = false;
    lifecycle_ = Lifecycle::kStopped;
    SetError(error, "archive coordinator: cannot start worker thread: unknown exception");
    return false;
  }
  replication::Logger::Event(replication::LogLevel::kInfo, "archive_coordinator_started",
                             {{"interval_ms", std::to_string(options_.interval_ms)},
                              {"data_dir", options_.data_dir.empty() ? std::string("<memory>") : options_.data_dir}});
  return true;
}

void ArchiveCoordinator::Stop(bool flush) {
  bool should_log = false;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (lifecycle_ == Lifecycle::kNew) {
      // 从未启动（或只跑过 RunOnce）：RunOnce 自己已经持久化，这里只需收口状态。
      lifecycle_ = Lifecycle::kStopped;
      return;
    }
    if (!worker_.joinable()) {
      lifecycle_ = Lifecycle::kStopped;
      running_ = false;
      return;
    }
    if (stop_join_started_) {
      return;  // 并发 Stop：另一个调用方已经在 join
    }
    stop_join_started_ = true;
    stop_requested_ = true;
    flush_on_stop_ = flush;
    if (!flush) {
      queue_.clear();
    }
    should_log = true;
  }
  wakeup_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  {
    std::lock_guard<std::mutex> guard(mutex_);
    running_ = false;
    lifecycle_ = Lifecycle::kStopped;
    if (state_loaded_) {
      updated_at_ms_ = EpochMillisLocked();
      PersistStateLocked();
    }
  }
  if (should_log) {
    std::lock_guard<std::mutex> guard(mutex_);
    replication::Logger::Event(replication::LogLevel::kInfo, "archive_coordinator_stopped",
                               {{"processed", std::to_string(processed_)},
                                {"snapshot_archives", std::to_string(snapshot_archives_)},
                                {"wal_archives", std::to_string(wal_archives_)},
                                {"failures", std::to_string(failures_)}});
  }
}

auto ArchiveCoordinator::RunOnce(std::string *error) -> bool {
  if (!enabled_) {
    SetError(error, "archive coordinator is disabled: no object store configured (config.object_store_uri is empty)");
    return false;
  }
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (running_) {
      SetError(error, "archive coordinator: RunOnce() cannot run while the background worker is running");
      return false;
    }
    if (lifecycle_ == Lifecycle::kStopped) {
      SetError(error, "archive coordinator is one-shot: Stop() was already called; create a new coordinator");
      return false;
    }
    if (!state_loaded_) {
      state_loaded_ = true;
      LoadStateLocked();
    }
  }
  return ProcessItemWithRetries(WorkItem{WorkKind::kScan, 0}, error);
}

auto ArchiveCoordinator::EnqueueSnapshot(int index) -> bool { return Enqueue(WorkItem{WorkKind::kSnapshot, index}); }

auto ArchiveCoordinator::EnqueueWal(int index) -> bool { return Enqueue(WorkItem{WorkKind::kWal, index}); }

auto ArchiveCoordinator::Enqueue(const WorkItem &item) -> bool {
  std::lock_guard<std::mutex> guard(mutex_);
  if (!enabled_ || service_ == nullptr || !running_ || stop_requested_) {
    return false;
  }
  // 没有对应本地目录的工作项直接拒绝：避免入队后每轮扫描都做一次注定失败的尝试。
  if (item.kind == WorkKind::kSnapshot && service_->Options().snapshot_dir.empty()) {
    return false;
  }
  if (item.kind == WorkKind::kWal && service_->Options().wal_archive_dir.empty()) {
    return false;
  }
  if (static_cast<int>(queue_.size()) >= QueueCapacity()) {
    return false;  // 有界队列：满 = 背压，不阻塞调用方
  }
  queue_.push_back(item);
  wakeup_.notify_one();
  return true;
}

auto ArchiveCoordinator::Running() const -> bool {
  std::lock_guard<std::mutex> guard(mutex_);
  return running_;
}

auto ArchiveCoordinator::StateName() const -> const char * {
  std::lock_guard<std::mutex> guard(mutex_);
  return StateNameLocked();
}

auto ArchiveCoordinator::StateNameLocked() const -> const char * {
  if (!enabled_) {
    return "DISABLED";
  }
  switch (lifecycle_) {
    case Lifecycle::kNew:
      return "NEW";
    case Lifecycle::kRunning:
      return "RUNNING";
    case Lifecycle::kStopped:
      return "STOPPED";
  }
  return "UNKNOWN";
}

auto ArchiveCoordinator::StatePath() const -> std::string {
  if (options_.data_dir.empty()) {
    return {};
  }
  return (fs::path(options_.data_dir) / kStateFileName).string();
}

// ────────────────────────────────────────────────────────────────────────────
// P1-3：指标注册 / 可控时钟 / lag 采样
// ────────────────────────────────────────────────────────────────────────────

void ArchiveCoordinator::SetEpochMillisClockForTesting(EpochMillisClock clock) {
  std::lock_guard<std::mutex> guard(mutex_);
  epoch_clock_ = std::move(clock);
  // 立即按新时钟重采样一次，避免测试里"先设时钟再跑"的断言看到旧 lag。
  RefreshLagLocked(EpochMillisLocked());
}

void ArchiveCoordinator::RegisterMetrics(replication::MetricsRegistry *registry) {
  if (registry == nullptr) {
    return;
  }
  // 幂等：ReplicaApp::Start() 与直接调用方都可能注册；同一 metric 只能有一个样本行。
  if (metrics_registered_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  registry->RegisterGauge("archive_last_snapshot_index", "",
                          [this] { return static_cast<double>(Status().last_snapshot_index); });
  registry->RegisterGauge("archive_last_wal_index", "",
                          [this] { return static_cast<double>(Status().last_wal_index); });
  registry->RegisterGauge("archive_lag_seconds", "", [this] { return Status().lag_seconds; });
  registry->RegisterCounter("archive_failures_total", "", &failures_counter_);
  registry->RegisterCounter("archive_retries_total", "", &retries_counter_);
  registry->RegisterGauge("archive_queue_depth", "", [this] { return static_cast<double>(Status().queue_depth); });
  registry->RegisterCounter("archive_bytes_total", "", &bytes_counter_);
  registry->RegisterGauge("archive_last_success_timestamp_seconds", "",
                          [this] { return static_cast<double>(Status().last_success_at) / 1000.0; });
  registry->RegisterGauge("snapshot_count", "", [this] { return static_cast<double>(Status().snapshot_count); });
}

auto ArchiveCoordinator::EpochMillisLocked() const -> std::int64_t {
  if (epoch_clock_) {
    return epoch_clock_();
  }
  return NowMs();  // 生产默认：system_clock（epoch 毫秒）
}

void ArchiveCoordinator::RefreshLagLocked(std::int64_t now_ms) {
  if (last_success_at_ms_ <= 0) {
    lag_seconds_ = 0.0;
    return;
  }
  const auto delta_ms = now_ms - last_success_at_ms_;
  // 系统时钟回拨（或测试把 fake clock 往回拨）按 0 夹紧，不出现负 lag。
  lag_seconds_ = delta_ms <= 0 ? 0.0 : static_cast<double>(delta_ms) / 1000.0;
}

auto ArchiveCoordinator::Status() const -> ArchiveCoordinatorStatus {
  ArchiveCoordinatorStatus status;
  std::lock_guard<std::mutex> guard(mutex_);
  status.enabled = enabled_;
  status.running = running_;
  status.state = StateNameLocked();
  status.interval_ms = options_.interval_ms;
  status.queue_depth = static_cast<int>(queue_.size());
  status.queue_capacity = QueueCapacity();
  status.cycles = cycles_;
  status.processed = processed_;
  status.snapshot_archives = snapshot_archives_;
  status.wal_archives = wal_archives_;
  status.skipped = skipped_;
  status.failures = failures_;
  status.retries = retries_;
  status.last_snapshot_index = last_snapshot_index_;
  status.last_wal_index = last_wal_index_;
  status.last_error = last_error_;
  status.updated_at = updated_at_ms_;
  status.last_success_at = last_success_at_ms_;
  status.lag_seconds = lag_seconds_;
  status.snapshot_count = snapshot_count_;
  return status;
}

// ────────────────────────────────────────────────────────────────────────────
// worker：周期扫描 + 有界队列 + flush 收尾
// ────────────────────────────────────────────────────────────────────────────

void ArchiveCoordinator::WorkerLoop() {
  std::unique_lock<std::mutex> lock(mutex_);
  auto next_scan = Clock::now();  // 启动后立即跑第一轮（闭环：已有的代/段尽快上传）
  while (true) {
    if (stop_requested_) {
      if (!flush_on_stop_) {
        break;  // 不 flush：丢弃排队项，尽快退出
      }
      if (!queue_.empty()) {
        const WorkItem item = queue_.front();
        queue_.pop_front();
        lock.unlock();
        ProcessItemWithRetries(item, nullptr);
        lock.lock();
        continue;  // 继续排空队列
      }
      if (!final_scan_done_) {
        final_scan_done_ = true;
        lock.unlock();
        ProcessItemWithRetries(WorkItem{WorkKind::kScan, 0}, nullptr);  // Stop flush 的最后一轮扫描
        lock.lock();
        continue;
      }
      break;
    }
    if (!queue_.empty()) {
      const WorkItem item = queue_.front();
      queue_.pop_front();
      lock.unlock();
      ProcessItemWithRetries(item, nullptr);
      lock.lock();
      continue;
    }
    const auto now = Clock::now();
    if (now >= next_scan) {
      lock.unlock();
      ProcessItemWithRetries(WorkItem{WorkKind::kScan, 0}, nullptr);
      lock.lock();
      next_scan = Clock::now() + std::chrono::milliseconds(IntervalMs());
      continue;
    }
    wakeup_.wait_until(lock, next_scan);
  }
  running_ = false;
}

auto ArchiveCoordinator::ProcessItemWithRetries(const WorkItem &item, std::string *error) -> bool {
  const int attempts = Attempts();
  std::string last_error;
  for (int attempt = 0; attempt < attempts; attempt++) {
    std::string attempt_error;
    bool skipped = false;
    bool snapshot_archived = false;
    bool wal_archived = false;
    bool ok = false;
    switch (item.kind) {
      case WorkKind::kScan:
        ok = ProcessScan(&attempt_error, &skipped, &snapshot_archived, &wal_archived);
        break;
      case WorkKind::kSnapshot:
        ok = ProcessSnapshot(item.index, &attempt_error, &skipped, &snapshot_archived);
        break;
      case WorkKind::kWal:
        ok = ProcessWal(item.index, &attempt_error, &skipped, &wal_archived);
        break;
    }
    if (ok) {
      RecordWorkSuccess(item, skipped, snapshot_archived, wal_archived);
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }
    last_error = attempt_error;
    if (attempt + 1 >= attempts) {
      break;
    }
    {
      std::lock_guard<std::mutex> guard(mutex_);
      retries_++;
      retries_counter_.Inc();  // P1-3：与 Status().retries 同点更新
      updated_at_ms_ = EpochMillisLocked();
      RefreshLagLocked(updated_at_ms_);
      PersistStateLocked();
    }
    replication::Logger::Event(replication::LogLevel::kWarn, "archive_coordinator_retry",
                               {{"kind", KindLabel(static_cast<int>(item.kind))},
                                {"attempt", std::to_string(attempt + 1)},
                                {"error", attempt_error}});
    if (!WaitBackoff(BackoffForAttempt(attempt))) {
      if (error != nullptr) {
        *error = "archive coordinator: stop requested during retry backoff";
      }
      return false;
    }
  }
  RecordWorkFailure(item, last_error);
  if (error != nullptr) {
    *error = last_error;
  }
  return false;
}

auto ArchiveCoordinator::ProcessScan(std::string *error, bool *skipped, bool *snapshot_archived, bool *wal_archived)
    -> bool {
  if (skipped != nullptr) {
    *skipped = false;
  }
  if (snapshot_archived != nullptr) {
    *snapshot_archived = false;
  }
  if (wal_archived != nullptr) {
    *wal_archived = false;
  }
  const auto &service_options = service_->Options();
  const bool archive_snapshots = !service_options.snapshot_dir.empty();
  const bool archive_wal = !service_options.wal_archive_dir.empty();
  if (!archive_snapshots && !archive_wal) {
    // 没有配置任何本地归档目录：无事可做（不是错误；"禁用"只由无对象存储决定）。
    if (skipped != nullptr) {
      *skipped = true;
    }
    return true;
  }
  bool ok = true;
  bool any_archived = false;
  bool all_skipped = true;
  std::string first_error;
  if (archive_snapshots) {
    std::string snapshot_error;
    bool snap_skipped = false;
    bool snap_archived = false;
    if (ProcessSnapshot(0, &snapshot_error, &snap_skipped, &snap_archived)) {
      any_archived = any_archived || snap_archived;
      all_skipped = all_skipped && snap_skipped;
      if (snapshot_archived != nullptr) {
        *snapshot_archived = snap_archived;
      }
    } else {
      ok = false;
      if (first_error.empty()) {
        first_error = snapshot_error;
      }
    }
  }
  if (archive_wal) {
    std::string wal_error;
    bool wal_skipped = false;
    bool wal_did_archive = false;
    if (ProcessWal(0, &wal_error, &wal_skipped, &wal_did_archive)) {
      any_archived = any_archived || wal_did_archive;
      all_skipped = all_skipped && wal_skipped;
      if (wal_archived != nullptr) {
        *wal_archived = wal_did_archive;
      }
    } else {
      ok = false;
      if (first_error.empty()) {
        first_error = wal_error;
      }
    }
  }
  if (!ok) {
    SetError(error, first_error);
    return false;
  }
  if (skipped != nullptr) {
    *skipped = !any_archived && all_skipped;
  }
  return true;
}

auto ArchiveCoordinator::ProcessSnapshot(int requested_index, std::string *error, bool *skipped, bool *archived)
    -> bool {
  if (skipped != nullptr) {
    *skipped = false;
  }
  if (archived != nullptr) {
    *archived = false;
  }
  const auto snapshot_dir = service_->Options().snapshot_dir;
  if (snapshot_dir.empty()) {
    SetError(error, "snapshot archiving is not configured (snapshot_dir is empty)");
    return false;
  }
  std::vector<int> generations;
  std::string scan_error;
  if (!ListCompleteSnapshotGenerations(snapshot_dir, &generations, &scan_error)) {
    SetError(error, scan_error);
    return false;
  }
  {
    std::lock_guard<std::mutex> guard(mutex_);
    snapshot_count_ = static_cast<int>(generations.size());  // P1-3：本地完整代数
  }
  if (generations.empty()) {
    if (skipped != nullptr) {
      *skipped = true;
    }
    return true;  // 本地还没有完整代：没有新内容不是错误
  }
  const int local_max = generations.back();
  int last_index = 0;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    last_index = last_snapshot_index_;
  }
  if (local_max <= last_index || (requested_index > 0 && requested_index <= last_index)) {
    if (skipped != nullptr) {
      *skipped = true;
    }
    return true;  // 幂等：这一代（或更新的）已经归档过
  }
  std::vector<replication::SnapshotArchiveInfo> remote_archives;
  std::string archive_error;
  if (!service_->ArchiveSnapshots(&remote_archives, &archive_error)) {
    SetError(error, archive_error);
    return false;
  }
  int new_last = local_max;
  if (!remote_archives.empty() && remote_archives.back().index > new_last) {
    new_last = remote_archives.back().index;
  }
  // P1-3 `archive_bytes_total`：本轮新上传的快照代字节数（远端归档对象的真实大小；
  // 幂等跳过的代不算），用归档前记录的 last_index 界定"新"。
  std::uint64_t archived_bytes = 0;
  for (const auto &info : remote_archives) {
    if (info.index > last_index) {
      archived_bytes += info.object_bytes;
    }
  }
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (new_last > last_snapshot_index_) {
      last_snapshot_index_ = new_last;
    }
  }
  if (archived_bytes > 0) {
    bytes_counter_.Inc(archived_bytes);
  }
  if (archived != nullptr) {
    *archived = true;
  }
  return true;
}

auto ArchiveCoordinator::ProcessWal(int requested_index, std::string *error, bool *skipped, bool *archived) -> bool {
  if (skipped != nullptr) {
    *skipped = false;
  }
  if (archived != nullptr) {
    *archived = false;
  }
  const auto wal_archive_dir = service_->Options().wal_archive_dir;
  if (wal_archive_dir.empty()) {
    SetError(error, "WAL archiving is not configured (archive_dir is empty)");
    return false;
  }
  std::vector<int> starts;
  std::string scan_error;
  if (!ListWalSegmentStarts(wal_archive_dir, &starts, &scan_error)) {
    SetError(error, scan_error);
    return false;
  }
  if (starts.empty()) {
    if (skipped != nullptr) {
      *skipped = true;
    }
    return true;  // 还没有封存的 WAL 段：不是错误（避免 "empty archive" 假失败）
  }
  const int local_max_start = starts.back();
  int last_index = 0;
  {
    std::lock_guard<std::mutex> guard(mutex_);
    last_index = last_wal_index_;
  }
  // P0-2：升级/历史归档补齐。段已经归档过、但远端 manifest 还没有 timeline 指纹
  // （P0-2 之前上传的归档，或先在旧版本完成上传）时，重新归档一次把 timeline
  // 纳入集合；manifest 一旦记录 timeline 就不再重复（后续 timeline 增长随新段
  // 同批上传，保证归档集合里的 timeline 覆盖所有已归档 index）。
  const bool segments_pending =
      local_max_start > last_index && (requested_index <= 0 || requested_index > last_index);
  bool timeline_needs_heal = false;
  const auto &timeline_path = service_->Options().wal_timeline_path;
  if (!segments_pending && !timeline_path.empty() && IsRegularFile(timeline_path)) {
    replication::wal_archive::Manifest remote_manifest;
    bool remote_manifest_exists = false;
    std::string list_error;
    if (service_->ListWal(&remote_manifest, &remote_manifest_exists, &list_error) && remote_manifest_exists &&
        !remote_manifest.has_timeline) {
      timeline_needs_heal = true;
    }
  }
  if (!segments_pending && !timeline_needs_heal) {
    if (skipped != nullptr) {
      *skipped = true;
    }
    return true;  // 幂等：最新段已经归档过（且 timeline 已随集合发布）
  }
  std::string archive_error;
  if (!service_->ArchiveWal(&archive_error)) {
    SetError(error, archive_error);
    return false;
  }
  // 归档完成后从远端 manifest 取精确的 last_index；取不到时用"最新段 start"作保守下界
  // （后续新段 start 一定大于上一段 last_index，不会误跳过）。
  int new_last = std::max(last_index, local_max_start);
  replication::wal_archive::Manifest manifest;
  bool manifest_exists = false;
  std::string list_error;
  std::uint64_t archived_bytes = 0;
  if (service_->ListWal(&manifest, &manifest_exists, &list_error) && manifest_exists) {
    if (manifest.last_index > new_last) {
      new_last = manifest.last_index;
    }
    // P1-3 `archive_bytes_total`：`CopyTo` 每次成功都会重新上传整份段集合（新段轮），
    // timeline 治愈轮只上传 timeline；manifest 自身字节不计（最小口径）。
    if (segments_pending) {
      archived_bytes += manifest.total_bytes;
    }
    if (manifest.has_timeline) {
      archived_bytes += manifest.timeline.bytes;
    }
  }
  {
    std::lock_guard<std::mutex> guard(mutex_);
    if (new_last > last_wal_index_) {
      last_wal_index_ = new_last;
    }
  }
  if (archived_bytes > 0) {
    bytes_counter_.Inc(archived_bytes);
  }
  if (archived != nullptr) {
    *archived = true;
  }
  return true;
}

void ArchiveCoordinator::RecordWorkSuccess(const WorkItem &item, bool skipped, bool snapshot_archived,
                                           bool wal_archived) {
  std::lock_guard<std::mutex> guard(mutex_);
  processed_++;
  if (item.kind == WorkKind::kScan) {
    cycles_++;
  }
  if (snapshot_archived) {
    snapshot_archives_++;
  }
  if (wal_archived) {
    wal_archives_++;
  }
  if (skipped && !snapshot_archived && !wal_archived) {
    skipped_++;
  }
  const auto now_ms = EpochMillisLocked();
  last_error_.clear();
  updated_at_ms_ = now_ms;
  // P1-3：只有"实际归档了内容"的成功动作才推进成功时间戳；幂等跳过只刷新 lag 采样，
  // 让 lag 反映"距离最近一次真正归档多久"。
  if (snapshot_archived || wal_archived) {
    last_success_at_ms_ = now_ms;
  }
  RefreshLagLocked(now_ms);
  PersistStateLocked();
}

void ArchiveCoordinator::RecordWorkFailure(const WorkItem &item, const std::string &error) {
  {
    std::lock_guard<std::mutex> guard(mutex_);
    processed_++;
    if (item.kind == WorkKind::kScan) {
      cycles_++;
    }
    failures_++;
    failures_counter_.Inc();  // P1-3：与 Status().failures 同点更新
    last_error_ = error;
    const auto now_ms = EpochMillisLocked();
    updated_at_ms_ = now_ms;
    RefreshLagLocked(now_ms);  // 断网时 lag 随失败采样继续增长
    PersistStateLocked();
  }
  replication::Logger::Event(replication::LogLevel::kWarn, "archive_coordinator_failure",
                             {{"kind", KindLabel(static_cast<int>(item.kind))}, {"error", error}});
}

auto ArchiveCoordinator::WaitBackoff(int backoff_ms) -> bool {
  if (backoff_ms <= 0) {
    std::lock_guard<std::mutex> guard(mutex_);
    return !(stop_requested_ && !flush_on_stop_);
  }
  std::unique_lock<std::mutex> lock(mutex_);
  wakeup_.wait_for(lock, std::chrono::milliseconds(backoff_ms), [this] { return stop_requested_; });
  if (stop_requested_) {
    // flush 停机：不空等退避，立即重试把队列/最后一轮跑完；不 flush：放弃当前项。
    return flush_on_stop_;
  }
  return true;
}

// ────────────────────────────────────────────────────────────────────────────
// 状态持久化
// ────────────────────────────────────────────────────────────────────────────

auto ArchiveCoordinator::LoadStateLocked() -> bool {
  const auto path = StatePath();
  if (path.empty()) {
    return true;  // 不持久化：只用内存状态
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return true;  // 首次运行：没有状态文件
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  ArchiveStateSnapshot state;
  if (!ParseStateJson(buffer.str(), &state)) {
    replication::Logger::Event(replication::LogLevel::kWarn, "archive_state_load_failed", {{"path", path}});
    return false;  // 损坏：从零重扫（远端归档幂等）
  }
  last_snapshot_index_ = state.last_snapshot_index;
  last_wal_index_ = state.last_wal_index;
  last_error_ = std::move(state.last_error);
  updated_at_ms_ = state.updated_at_ms;
  return true;
}

void ArchiveCoordinator::PersistStateLocked() {
  const auto path = StatePath();
  if (path.empty()) {
    return;
  }
  std::error_code directory_error;
  fs::create_directories(fs::path(options_.data_dir), directory_error);
  if (directory_error) {
    last_error_ = "cannot create archive state directory '" + options_.data_dir + "': " + directory_error.message();
    return;
  }
  const auto temporary_path = path + ".tmp";
  {
    std::ofstream output(temporary_path, std::ios::binary | std::ios::trunc);
    if (!output) {
      last_error_ = "cannot write archive state '" + temporary_path + "'";
      return;
    }
    output << FormatStateJson(last_snapshot_index_, last_wal_index_, last_error_, updated_at_ms_);
    output.flush();
    if (!output) {
      last_error_ = "cannot write archive state '" + temporary_path + "'";
      return;
    }
  }
  std::error_code rename_error;
  fs::rename(temporary_path, path, rename_error);
  if (rename_error) {
    // Windows 上 rename 不能覆盖已存在目标：remove + rename 兜底。状态文件最坏只会
    // 回退到"重扫一遍"，远端归档幂等，不会产生重复对象。
    std::error_code ignored;
    fs::remove(path, ignored);
    rename_error.clear();
    fs::rename(temporary_path, path, rename_error);
  }
  if (rename_error) {
    std::error_code ignored;
    fs::remove(temporary_path, ignored);
    last_error_ = "cannot publish archive state '" + path + "': " + rename_error.message();
  }
}

// ────────────────────────────────────────────────────────────────────────────
// 选项夹紧/派生
// ────────────────────────────────────────────────────────────────────────────

auto ArchiveCoordinator::IntervalMs() const -> int { return options_.interval_ms < 1 ? 1 : options_.interval_ms; }

auto ArchiveCoordinator::QueueCapacity() const -> int { return options_.max_queue < 1 ? 1 : options_.max_queue; }

auto ArchiveCoordinator::Attempts() const -> int { return options_.max_retries < 1 ? 1 : options_.max_retries; }

auto ArchiveCoordinator::BackoffForAttempt(int attempt) const -> int {
  std::int64_t backoff = options_.retry_backoff_ms < 0 ? 0 : options_.retry_backoff_ms;
  constexpr std::int64_t kMaxBackoffMs = 60000;
  for (int step = 0; step < attempt && backoff < kMaxBackoffMs; step++) {
    backoff *= 2;
  }
  if (backoff > kMaxBackoffMs) {
    backoff = kMaxBackoffMs;
  }
  return static_cast<int>(backoff);
}

}  // namespace bustub::replica
