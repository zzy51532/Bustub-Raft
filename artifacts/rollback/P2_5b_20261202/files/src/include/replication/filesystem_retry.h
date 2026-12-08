//===----------------------------------------------------------------------===//
// filesystem_retry.h — 目录级 rename / remove_all 的有限重试（Windows 收敛）。
//
// WHY: Windows 上"发布快照目录"的整目录 rename 与 remove_all 会与杀毒/索引器/其它
//      进程短暂持有的目录句柄冲突（sharing violation / Access denied）；Linux 没有这种
//      瞬时占用，因此只在 Windows 重试，POSIX 保持"单次调用 + error_code 透传"语义。
// INVARIANT: 有限重试（最多 5 次、10–50ms 递增退避），失败返回最后一次 error_code；
//            只在低频路径（快照发布/清理）使用，不进每次写 WAL 的热路径。
// 文档：docs/整合/37_未完成项优先级与执行计划.md §2（Windows 平台失败）。
//===----------------------------------------------------------------------===//

#pragma once

#include <filesystem>
#include <system_error>

namespace bustub::replication::file {

/**
 * 重命名 `from` → `to`。
 *
 * Windows：MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)，失败后最多 5 次尝试、
 * 10/20/30/40ms 递增退避；仍失败返回 false 并把最后一次 error_code 写入 *error。
 * 非 Windows：等价于一次 `std::filesystem::rename(from, to, *error)`，语义不变。
 *
 * @param error 可为 nullptr；失败时写入最后一次 error_code，成功时清空。
 * @return true = 成功；false = 失败（*error 有效）。
 */
auto RenameWithRetry(const std::filesystem::path &from, const std::filesystem::path &to,
                     std::error_code *error) -> bool;

/**
 * 删除 `path`（目录则递归删除），重试语义同 `RenameWithRetry`。
 *
 * Windows：std::filesystem::remove_all + 最多 5 次尝试、10/20/30/40ms 递增退避。
 * 非 Windows：等价于一次 `std::filesystem::remove_all(path, *error)`。
 *
 * @param error 可为 nullptr；失败时写入最后一次 error_code，成功时清空。
 * @return true = 成功（含 path 不存在）；false = 失败。
 */
auto RemoveAllWithRetry(const std::filesystem::path &path, std::error_code *error) -> bool;

}  // namespace bustub::replication::file
