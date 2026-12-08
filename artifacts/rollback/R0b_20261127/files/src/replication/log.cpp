//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log.cpp
//
// Identification: src/replication/log.cpp
//
//===----------------------------------------------------------------------===//

#include "replication/log.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <sstream>

namespace bustub::replication {

bool Logger::json_ = false;
int Logger::node_id_ = 0;
// 默认只打 warn+：测试/嵌入方没有 Configure 时不会被 info 刷屏；
// daemon 启动时显式 Configure(..., kInfo) 打开 info。
std::atomic<LogLevel> Logger::min_level_{LogLevel::kWarn};
std::mutex Logger::sink_latch_;
std::function<void(const std::string &)> Logger::sink_;

namespace {

auto LevelName(LogLevel level) -> const char * {
  switch (level) {
    case LogLevel::kDebug:
      return "debug";
    case LogLevel::kInfo:
      return "info";
    case LogLevel::kWarn:
      return "warn";
    case LogLevel::kError:
      return "error";
  }
  return "info";
}

/** RFC3339 UTC，毫秒精度：跨机器排障时不要用本地时间。 */
auto TimestampNow() -> std::string {
  const auto now = std::chrono::system_clock::now();
  const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
  const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now - seconds).count();
  const std::time_t tt = std::chrono::system_clock::to_time_t(seconds);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &tt);
#else
  gmtime_r(&tt, &tm);
#endif
  char buffer[96];
  std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
                tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(millis));
  return {buffer};
}

}  // namespace

void Logger::Configure(bool json, int node_id, LogLevel min_level) {
  json_ = json;
  node_id_ = node_id;
  min_level_.store(min_level, std::memory_order_relaxed);
}

auto Logger::ParseLevel(std::string_view text, LogLevel *out) -> bool {
  if (text == "debug") {
    *out = LogLevel::kDebug;
    return true;
  }
  if (text == "info") {
    *out = LogLevel::kInfo;
    return true;
  }
  if (text == "warn" || text == "warning") {
    *out = LogLevel::kWarn;
    return true;
  }
  if (text == "error") {
    *out = LogLevel::kError;
    return true;
  }
  return false;
}

auto Logger::MinLevel() -> LogLevel { return min_level_.load(std::memory_order_relaxed); }

void Logger::SetSink(std::function<void(const std::string &)> sink) {
  std::scoped_lock lock(sink_latch_);
  sink_ = std::move(sink);
}

auto Logger::Escape(const std::string &value) -> std::string {
  std::string out;
  out.reserve(value.size() + 8);
  for (const char ch : value) {
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          char buffer[8];
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned char>(ch));
          out += buffer;
        } else {
          out += ch;
        }
    }
  }
  return out;
}

void Logger::Event(LogLevel level, const std::string &event,
                   const std::vector<std::pair<std::string, std::string>> &fields) {
  if (static_cast<int>(level) < static_cast<int>(min_level_.load(std::memory_order_relaxed))) {
    return;
  }
  std::ostringstream line;
  if (json_) {
    line << "{\"ts\":\"" << TimestampNow() << "\",\"level\":\"" << LevelName(level) << "\",\"node\":" << node_id_
         << ",\"event\":\"" << Escape(event) << "\"";
    for (const auto &[key, value] : fields) {
      line << ",\"" << Escape(key) << "\":";
      // 纯数字不加引号，方便按数值过滤；其余一律转义成字符串。
      bool numeric = !value.empty();
      for (const char ch : value) {
        if ((ch < '0' || ch > '9') && ch != '-' && ch != '.') {
          numeric = false;
          break;
        }
      }
      if (numeric) {
        line << value;
      } else {
        line << "\"" << Escape(value) << "\"";
      }
    }
    line << "}\n";
  } else {
    line << TimestampNow() << " " << LevelName(level) << " node=" << node_id_ << " event=" << event;
    for (const auto &[key, value] : fields) {
      line << " " << key << "=" << value;
    }
    line << "\n";
  }
  const std::string text = line.str();
  {
    std::scoped_lock lock(sink_latch_);
    if (sink_ != nullptr) {
      sink_(text);
      return;
    }
  }
  // 单次 fwrite：并发打日志时不会把两行交错到一半。
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fflush(stdout);
}

}  // namespace bustub::replication
