//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log.h
//
// Identification: src/include/replication/log.h
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <functional>
#include <mutex>  // NOLINT
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace bustub::replication {

/** 日志级别：数值越大越严重，过滤时 `level >= min_level_` 才输出。 */
enum class LogLevel { kDebug = 0, kInfo = 1, kWarn = 2, kError = 3 };

/**
 * 结构化日志：默认人读的 `key=value`，`--log-json` 切换成一行一个 JSON。
 *
 * 为什么要 JSON：systemd/journald 与 K8s 的日志采集都按行切、按字段查；
 * 排障时想按 `event=shutdown` 或 `index=63` 过滤，纯文本只能 grep。
 *
 * 约束：只在低频路径打（选举、快照、GC、安装、落盘失败），不放进每次写入的热路径。
 * 测试/嵌入方可以用 SetSink 接管输出；默认未 Configure 时只输出 warn 及以上，
 * 避免测试输出被 info 刷屏。
 */
class Logger {
 public:
  /** 设置全局输出格式、节点号与最低级别；无锁写静态成员，须在起线程前调用。 */
  static void Configure(bool json, int node_id, LogLevel min_level = LogLevel::kInfo);

  /** 解析 `debug|info|warn|error`（CLI 用）；非法返回 false 且不改 out。 */
  static auto ParseLevel(std::string_view text, LogLevel *out) -> bool;

  static void Event(LogLevel level, const std::string &event,
                    const std::vector<std::pair<std::string, std::string>> &fields = {});

  /** JSON 字符串转义（包含控制字符）。 */
  static auto Escape(const std::string &value) -> std::string;

  /** 测试/daemon 可替换输出；传空函数恢复 stdout。 */
  static void SetSink(std::function<void(const std::string &)> sink);

  /** 读当前最低输出级别；原子读，热路径可调用。 */
  static auto MinLevel() -> LogLevel;

 private:
  static bool json_;
  static int node_id_;
  static std::atomic<LogLevel> min_level_;
  static std::mutex sink_latch_;
  static std::function<void(const std::string &)> sink_;
};

}  // namespace bustub::replication
