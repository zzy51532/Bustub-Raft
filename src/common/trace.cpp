//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// trace.cpp
//
// Identification: src/common/trace.cpp
//
//===----------------------------------------------------------------------===//

#include "common/trace.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <mutex>  // NOLINT
#include <string>

#include "common/config.h"
#include "common/util/string_util.h"

namespace bustub {

std::atomic<int> trace_level{0};

namespace {

std::mutex trace_latch;
int trace_depth = 0;

}  // namespace

auto TraceDepth() -> int & { return trace_depth; }

void TraceLine(const std::string &msg) {
  std::scoped_lock lock(trace_latch);
  const int depth = std::max(0, trace_depth);
  std::cerr << std::string(static_cast<size_t>(depth) * 2, ' ') << msg << std::endl;
}

void InitTraceFromEnv() {
  // 表统计开关（与 trace 相互独立）：BUSTUB_DISABLE_STATISTICS=1 关闭统计采集，
  // 用于做"有统计 / 无统计"的对照实验（无统计时优化器回退到按表名猜基数）。
  if (const char *no_stats = std::getenv("BUSTUB_DISABLE_STATISTICS"); no_stats != nullptr) {  // NOLINT
    const std::string value = StringUtil::Lower(no_stats);
    if (value == "1" || value == "true" || value == "yes" || value == "on") {
      enable_statistics = false;
    }
  }

  const char *env = std::getenv("BUSTUB_TRACE");  // NOLINT
  if (env == nullptr) {
    return;
  }
  const std::string value = StringUtil::Lower(env);
  int level = 0;
  if (value == "1" || value == "true" || value == "yes" || value == "on") {
    level = 1;
  } else if (value == "2" || value == "detail" || value == "all") {
    level = 2;
  } else if (!value.empty() && value != "0" && value != "false" && value != "no" && value != "off") {
    level = 1;  // 其它非空值一律按 1 处理，方便随手设置
  }
  trace_level = level;
  if (level > 0) {
    TraceLine("========== BUSTUB_TRACE=" + std::to_string(level) + " 已开启（输出到 stderr）==========");
    TraceLine("  级别 1：语句流水线（Binder/Planner/Optimizer/执行器树/事务）");
    if (level >= 2) {
      TraceLine("  级别 2：额外包含存储层（TableHeap / BufferPoolManager / BPlusTree）");
    } else {
      TraceLine("  想看存储层细节请用 BUSTUB_TRACE=2");
    }
  }
}

}  // namespace bustub