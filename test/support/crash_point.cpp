//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crash_point.cpp
//
// Identification: test/support/crash_point.cpp
//
// 方向一 C1：崩溃点注册表的实现（见 crash_point.h 的文件头说明）。
//
//===----------------------------------------------------------------------===//

#include "crash_point.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace bustub::replica::test {

namespace {

// 索引即 CrashPointId 的枚举值；顺序与 docs/整合/34 的编号一致。
constexpr std::string_view kCrashPointNames[] = {
    // P 类
    "P-1",
    "P-2",
    "P-3",
    "P-4",
    "P-5",
    "P-6",
    // F 类
    "F-1",
    "F-2",
    "F-3",
    "F-4",
    "F-5",
    "F-6",
    // S 类
    "S-1",
    "S-2",
    "S-3",
    "S-4",
    "S-5",
    // I 类
    "I-1",
    "I-2",
    "I-3",
    "I-4",
    "I-5",
    "I-6",
    "I-7",
    // A 类
    "A-1",
    "A-2",
    "A-3",
    "A-4",
    // M 类（M5）
    "M-1",
    "M-2",
    "M-3",
    "M-4",
    "M-5",
    "M-6",
};

constexpr std::size_t kCrashPointCount = sizeof(kCrashPointNames) / sizeof(kCrashPointNames[0]);
static_assert(kCrashPointCount == static_cast<std::size_t>(CrashPointId::kCount),
              "kCrashPointNames 必须覆盖全部 P/F/S/I/A/M 崩溃点");
constexpr std::size_t kLegacyCrashPointCount = 28;  // P-1..A-4：旧 28 点口径不变

auto TrimAscii(std::string_view text) -> std::string_view {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    begin++;
  }
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    end--;
  }
  return text.substr(begin, end - begin);
}

auto ToUpperAscii(std::string_view text) -> std::string {
  std::string result;
  result.reserve(text.size());
  for (const char ch : text) {
    result.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
  }
  return result;
}

auto EnvValue(const char *name) -> std::optional<std::string> {
  const char *value = std::getenv(name);
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value);
}

auto CurrentProcessId() -> long {
#if defined(_WIN32)
  return static_cast<long>(::_getpid());
#else
  return static_cast<long>(::getpid());
#endif
}

}  // namespace

auto CrashPointName(CrashPointId point) -> const char * {
  const auto index = static_cast<std::size_t>(point);
  if (index >= kCrashPointCount) {
    return "<invalid>";
  }
  return kCrashPointNames[index].data();
}

auto CrashActionName(CrashAction action) -> const char * {
  switch (action) {
    case CrashAction::kAbort:
      return "abort";
    case CrashAction::kExit:
      return "exit";
  }
  return "<invalid>";
}

auto CrashPointCategory(CrashPointId point) -> char {
  const auto index = static_cast<std::size_t>(point);
  if (index >= kCrashPointCount) {
    return '?';
  }
  if (index < 6) {
    return 'P';
  }
  if (index < 12) {
    return 'F';
  }
  if (index < 17) {
    return 'S';
  }
  if (index < 24) {
    return 'I';
  }
  if (index < kLegacyCrashPointCount) {
    return 'A';
  }
  return 'M';
}

auto ParseCrashPoint(std::string_view text) -> std::optional<CrashPointId> {
  const auto upper = ToUpperAscii(TrimAscii(text));
  for (std::size_t index = 0; index < kCrashPointCount; index++) {
    if (upper == std::string(kCrashPointNames[index])) {
      return static_cast<CrashPointId>(index);
    }
  }
  return std::nullopt;
}

auto ParseCrashAction(std::string_view text) -> std::optional<CrashAction> {
  const auto upper = ToUpperAscii(TrimAscii(text));
  if (upper == "ABORT") {
    return CrashAction::kAbort;
  }
  if (upper == "EXIT") {
    return CrashAction::kExit;
  }
  return std::nullopt;
}

auto AllCrashPoints() -> const std::vector<CrashPointId> & {
  static const std::vector<CrashPointId> points = [] {
    std::vector<CrashPointId> all;
    all.reserve(kLegacyCrashPointCount);
    for (std::size_t index = 0; index < kLegacyCrashPointCount; index++) {
      all.push_back(static_cast<CrashPointId>(index));
    }
    return all;
  }();
  return points;
}

auto AllMembershipCrashPoints() -> const std::vector<CrashPointId> & {
  static const std::vector<CrashPointId> points = {
      CrashPointId::kM1, CrashPointId::kM2, CrashPointId::kM3, CrashPointId::kM4, CrashPointId::kM5, CrashPointId::kM6,
  };
  return points;
}

auto CrashPointConfigFromEnv(std::string *error) -> std::optional<CrashPointConfig> {
  const auto raw_point = EnvValue(kCrashPointEnv);
  if (!raw_point.has_value() || raw_point->empty()) {
    return std::nullopt;  // 未启用：不是错误
  }
  const auto point = ParseCrashPoint(*raw_point);
  if (!point.has_value()) {
    if (error != nullptr) {
      *error = std::string("invalid ") + kCrashPointEnv + "=\"" + *raw_point +
               "\" (expected P-1..P-6/F-1..F-6/S-1..S-5/I-1..I-7/A-1..A-4/M-1..M-6)";
    }
    return std::nullopt;
  }

  CrashPointConfig config;
  config.point = *point;

  const auto raw_action = EnvValue(kCrashActionEnv);
  if (raw_action.has_value() && !raw_action->empty()) {
    const auto action = ParseCrashAction(*raw_action);
    if (!action.has_value()) {
      if (error != nullptr) {
        *error = std::string("invalid ") + kCrashActionEnv + "=\"" + *raw_action + "\" (expected abort|exit)";
      }
      return std::nullopt;
    }
    config.action = *action;
  }

  const auto raw_tag = EnvValue(kCrashTagEnv);
  if (raw_tag.has_value()) {
    config.tag = *raw_tag;
  }
  return config;
}

void Hit(CrashPointId point) {
  std::string error;
  const auto config = CrashPointConfigFromEnv(&error);
  if (!config.has_value()) {
    if (!error.empty()) {
      std::fprintf(stderr, "[crash-point] configuration error: %s\n", error.c_str());
      std::fflush(stderr);
      std::fflush(stdout);
      std::_Exit(kCrashConfigErrorExitCode);
    }
    return;  // 环境变量未设置：崩溃点关闭
  }
  if (config->point != point) {
    return;  // 当前探针不是选中的点
  }

  std::string line = "[crash-point] hit ";
  line += CrashPointName(config->point);
  line += " action=";
  line += CrashActionName(config->action);
  line += " pid=";
  line += std::to_string(CurrentProcessId());
  if (!config->tag.empty()) {
    line += " tag=";
    line += config->tag;
  }
  line += "\n";
  std::fwrite(line.data(), 1, line.size(), stderr);
  std::fflush(stderr);
  std::fflush(stdout);

  if (config->action == CrashAction::kAbort) {
    std::abort();  // SIGABRT；跳过栈展开/析构（与 kill -9 的"进程整体停止"语义等价）
  }
  std::_Exit(kCrashExitCode);  // 跳过所有析构/close/flush
}

}  // namespace bustub::replica::test
