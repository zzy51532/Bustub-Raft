//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// file_util.h
//
// Identification: src/include/replication/file_util.h
//
// 落盘公共件：fsync/目录同步/原子写/大小与截断。
// 之前 SyncFile 重复 2 份、SyncDirectory 重复 4 份、ParentDirectory 重复 2 份、
// WriteFileSynced 内联在 3 个文件里；这里收敛后，Windows/POSIX 差异只维护一份。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace bustub::replication::file {

/** fflush 之后的 fsync（POSIX）/ _commit（Windows）。只同步已交给内核的数据。 */
auto SyncFile(std::FILE *file) -> bool;

/** fsync 目录本身（"目录里新增/删除条目"这件事落盘）。Windows 上 no-op。 */
void SyncDirectory(const std::string &dir);

/** fsync path 的父目录；用于 rename 之后的持久化。Windows 上 no-op。 */
void SyncParentDirectory(const std::string &path);

/** path 的父目录；没有分隔符时返回 "."。 */
auto ParentDirectory(const std::string &path) -> std::string;

/** 文件字节数；不存在/读失败返回 0。 */
auto FileSize(const std::string &path) -> std::uint64_t;

/** ftruncate（POSIX）/ _chsize_s（Windows）。 */
auto TruncateFile(std::FILE *file, std::uint64_t offset) -> bool;

auto ReadExact(std::FILE *file, char *buffer, std::size_t length) -> bool;
auto WriteExact(std::FILE *file, const char *buffer, std::size_t length) -> bool;

/**
 * 直接写 path 并 fsync（覆盖已有文件，不保证 rename 原子性）。
 * 适合"快照目录里的 state.bin / MANIFEST"这类由上层目录 rename 保证原子性的场景。
 */
auto WriteFileSynced(const std::string &path, const char *data, std::size_t size) -> bool;

/**
 * 原子写：写 <path>.tmp → fsync → rename 到 path → fsync 父目录。
 * hard_state / v1 快照 / manifest 都靠这个语义。
 */
auto WriteFileAtomic(const std::string &path, const char *data, std::size_t size) -> bool;
auto WriteFileAtomic(const std::string &path, const std::string &data) -> bool;

}  // namespace bustub::replication::file
