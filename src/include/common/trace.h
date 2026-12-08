//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// trace.h
//
// Identification: src/include/common/trace.h
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <string>

#include "fmt/format.h"

namespace bustub {

/**
 * @brief 轻量级"调用跟踪"的开关与级别（默认 0 = 关闭）。
 *
 * 通过环境变量 `BUSTUB_TRACE` 打开，分两级：
 *
 *   BUSTUB_TRACE=1  —— 只跟踪**语句级流水线**：
 *                     ExecuteSqlTxn → Binder → Planner → Optimizer → ExecutionEngine
 *                     → ExecutorFactory（执行器树）→ 事务 Begin/Commit/Abort
 *   BUSTUB_TRACE=2  —— 在上一级基础上再跟踪**存储层细节**：
 *                     TableHeap / BufferPoolManager / BPlusTree 的每次调用
 *
 * 输出走 **stderr**（故意不用 stdout，避免污染查询结果，也不影响 sqllogictest）。
 * 每进一层调用缩进 2 个空格，所以看缩进就知道调用层级。
 */
extern std::atomic<int> trace_level;

/** @brief 从环境变量 `BUSTUB_TRACE` 初始化；由 `BusTubInstance` 构造时调用。 */
void InitTraceFromEnv();

/** @brief 打印一行带缩进的跟踪日志（内部使用，业务代码请用下面的宏）。 */
void TraceLine(const std::string &msg);

/** @brief 当前缩进层级（每进入一个 TraceScope 加一）。 */
auto TraceDepth() -> int &;

/** @brief 只维护缩进层级的 RAII 对象；关闭跟踪时几乎零开销。 */
class TraceScope {
 public:
  explicit TraceScope(bool active) : active_(active) {
    if (active_) {
      TraceDepth()++;
    }
  }
  ~TraceScope() {
    if (active_) {
      TraceDepth()--;
    }
  }
  TraceScope(const TraceScope &) = delete;
  auto operator=(const TraceScope &) -> TraceScope & = delete;
  TraceScope(TraceScope &&) = delete;
  auto operator=(TraceScope &&) -> TraceScope & = delete;

 private:
  bool active_;
};

}  // namespace bustub

/** @brief 语句级跟踪是否开启（BUSTUB_TRACE >= 1）。 */
#define BUSTUB_TRACE_ON() (::bustub::trace_level.load(std::memory_order_relaxed) >= 1)

/** @brief 存储层细节跟踪是否开启（BUSTUB_TRACE >= 2）。 */
#define BUSTUB_TRACE_DETAIL_ON() (::bustub::trace_level.load(std::memory_order_relaxed) >= 2)

#define BUSTUB_TRACE_CONCAT_(a, b) a##b
#define BUSTUB_TRACE_CONCAT(a, b) BUSTUB_TRACE_CONCAT_(a, b)

/** @brief 语句级：打印一条跟踪日志。 */
#define BUSTUB_TRACE(...)                            \
  do {                                               \
    if (BUSTUB_TRACE_ON()) {                         \
      ::bustub::TraceLine(fmt::format(__VA_ARGS__)); \
    }                                                \
  } while (0)

/** @brief 存储层细节：打印一条跟踪日志。 */
#define BUSTUB_TRACE_DETAIL(...)                            \
  do {                                                      \
    if (BUSTUB_TRACE_DETAIL_ON()) {                         \
      ::bustub::TraceLine(fmt::format(__VA_ARGS__));        \
    }                                                       \
  } while (0)

/** @brief 语句级：开一层缩进并打印进入日志。 */
#define BUSTUB_TRACE_SCOPE(...)                                                              \
  ::bustub::TraceScope BUSTUB_TRACE_CONCAT(bustub_trace_scope_, __LINE__)(BUSTUB_TRACE_ON()); \
  BUSTUB_TRACE(__VA_ARGS__)

/** @brief 存储层细节：开一层缩进并打印进入日志。 */
#define BUSTUB_TRACE_DETAIL_SCOPE(...)                                                              \
  ::bustub::TraceScope BUSTUB_TRACE_CONCAT(bustub_trace_dscope_, __LINE__)(BUSTUB_TRACE_DETAIL_ON()); \
  BUSTUB_TRACE_DETAIL(__VA_ARGS__)
