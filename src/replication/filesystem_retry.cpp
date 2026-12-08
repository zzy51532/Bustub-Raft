//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// filesystem_retry.cpp
//
// Identification: src/replication/filesystem_retry.cpp
//
// 落盘公共件（Windows 平台收敛）：目录级 rename / remove_all 的有限重试实现。
// 平台差异只维护一份：Windows 有限重试 + Win32 error code 日志；Linux 单次调用。
//
//===----------------------------------------------------------------------===//

#include "replication/filesystem_retry.h"

#include <chrono>  // NOLINT
#include <cstdio>
#include <string>
#include <system_error>
#include <thread>  // NOLINT

#if defined(_WIN32)
#include <windows.h>
#endif

namespace bustub::replication::file {

namespace {

#if defined(_WIN32)

/**
 * 最多尝试次数（含首次调用）：5 次 ≈ 10+20+30+40ms 退避。
 * 只在 Windows 生效；数量刻意保持很小，避免真正的权限/磁盘错误被拖成长时间挂起。
 */
constexpr int kRetryAttempts = 5;

/** 首次失败后第 n 次退避：10/20/30/40ms（10–50ms 区间内递增）。 */
auto RetryBackoff(int attempt) -> std::chrono::milliseconds {
  return std::chrono::milliseconds(10 * attempt);
}

/**
 * 打一条带 Win32 error code 的重试日志到 stderr（与 snapshot_store.cpp 的发布重试同风格）。
 * 只在 Windows 重试路径上调用，属于低频路径。
 */
void LogRetry(const char *operation, const std::string &path, int attempt, const std::error_code &error) {
  std::fprintf(stderr, "[filesystem_retry] %s failed (attempt %d/%d) path=%s: %s (os error %d)\n", operation, attempt,
               kRetryAttempts, path.c_str(), error.message().c_str(), error.value());
}

/** 取最近一次 Win32 失败对应的 std::error_code（保留原始数值，便于日志/归因）。 */
auto LastWindowsError() -> std::error_code {
  return {static_cast<int>(::GetLastError()), std::system_category()};
}

#endif  // defined(_WIN32)

/** 统一写回 error_code（*error 可为 nullptr）。 */
void StoreError(std::error_code *error, const std::error_code &result) {
  if (error != nullptr) {
    *error = result;
  }
}

}  // namespace

auto RenameWithRetry(const std::filesystem::path &from, const std::filesystem::path &to, std::error_code *error)
    -> bool {
#if defined(_WIN32)
  // Windows：MoveFileExW 支持整目录 rename；REPLACE_EXISTING = 目标已存在时替换，
  // WRITE_THROUGH = 让元数据尽快落盘（跨卷复制时保证不丢）。失败多为杀毒/索引器
  // 短暂持有目录句柄（sharing violation / Access denied），有限退避后通常可成功。
  const std::string description = from.string() + " -> " + to.string();
  for (int attempt = 1; attempt <= kRetryAttempts; ++attempt) {
    if (::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
      StoreError(error, std::error_code{});
      return true;
    }
    const auto failure = LastWindowsError();
    LogRetry("rename", description, attempt, failure);
    StoreError(error, failure);
    if (attempt < kRetryAttempts) {
      std::this_thread::sleep_for(RetryBackoff(attempt));
    }
  }
  return false;
#else
  // 非 Windows：保持原有单次调用语义（不重试、不打日志），error_code 原样透传。
  std::error_code failure;
  std::filesystem::rename(from, to, failure);
  StoreError(error, failure);
  return !failure;
#endif
}

auto RemoveAllWithRetry(const std::filesystem::path &path, std::error_code *error) -> bool {
#if defined(_WIN32)
  // Windows：remove_all 可能因为目录里仍有被其它进程短暂打开的句柄而失败；
  // 重试是幂等的（已删掉的条目不会让下一次调用变失败），有限重试后返回最后结果。
  const std::string description = path.string();
  for (int attempt = 1; attempt <= kRetryAttempts; ++attempt) {
    std::error_code failure;
    std::filesystem::remove_all(path, failure);
    if (!failure) {
      StoreError(error, std::error_code{});
      return true;
    }
    LogRetry("remove_all", description, attempt, failure);
    StoreError(error, failure);
    if (attempt < kRetryAttempts) {
      std::this_thread::sleep_for(RetryBackoff(attempt));
    }
  }
  return false;
#else
  // 非 Windows：保持原有单次调用语义。
  std::error_code failure;
  std::filesystem::remove_all(path, failure);
  StoreError(error, failure);
  return !failure;
#endif
}

}  // namespace bustub::replication::file
