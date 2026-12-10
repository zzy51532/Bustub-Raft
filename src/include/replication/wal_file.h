//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_file.h
//
// Identification: src/include/replication/wal_file.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "replication/wal_entry.h"
#include "replication/wal_storage.h"

namespace bustub::replication {

/**
 * 最小的 WAL 落盘实现：一条记录 = 定长头 + payload + CRC32。
 *
 * 记录格式（全部小端）：
 *   magic(4='WAL1') | version(1) | reserved(3) | term(4) | lsn(8) | len(4) | payload(len) | crc32(4)
 *
 * CRC 覆盖 crc 之前的全部字节。它的作用不是"防篡改"，而是崩溃恢复时能判断
 * "这条记录是不是只写了一半"——半条记录必须被截掉，否则恢复出来的日志会带着
 * 一个永远无法解释的坏条目。
 *
 * 写入策略：每次 Append 后 fflush + fsync。这是正确性优先的选择；
 * 吞吐优化（组提交/批量 fsync）留到以后再谈，先保证"返回成功 = 已经落盘"。
 */
class WalFile : public WalStorage {
 public:
  /** 只记路径、不打开文件；真正的打开交给 Open()。 */
  explicit WalFile(std::string path);
  ~WalFile() override;

  WalFile(const WalFile &) = delete;
  auto operator=(const WalFile &) -> WalFile & = delete;

  /** 打开（不存在则创建）并定位到文件末尾。 */
  auto Open(std::string *error) -> bool;
  /** 关闭文件句柄；未打开时直接返回，可重复调用。 */
  void Close();

  /** 追加一条记录并 fsync；成功后 last_lsn / record_count 更新。 */
  auto Append(const WalEntry &entry, std::string *error) -> bool override;

  /**
   * 批量追加：把多条记录拼进同一个缓冲区、一次 write + **一次 fsync**。
   * 这是组提交的底层原语——N 条记录只付 1 次磁盘同步的代价。
   */
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override;

  /** 实际执行过的 fsync 次数（性能指标：用来证明组提交真的把 fsync 合并了）。 */
  auto FsyncCount() const -> std::uint64_t override { return fsync_count_.load(); }

  /**
   * 从头扫描文件，返回所有通过 CRC 校验的记录。
   * 遇到第一条坏记录就停止，并把文件截断到该记录之前（崩溃留下的半条尾巴）。
   */
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool override;

  /**
   * 把文件截断到前 `records` 条记录（用于日志冲突后的回退）。
   * 返回 false 表示文件里没有这么多记录，或截断失败。
   */
  auto RewindTo(std::size_t records, std::string *error) -> bool override;

  /** 清空文件并重新打开（安装快照时整体重写日志用）。 */
  auto Reset(std::string *error) -> bool override;

  auto LastLsn() const -> lsn_t { return last_lsn_; }
  auto RecordCount() const -> std::size_t override { return record_count_; }
  auto SizeBytes() const -> std::uint64_t override { return size_bytes_; }
  auto Path() const -> const std::string & { return path_; }

 private:
  auto Sync() -> bool;
  auto TruncateAt(std::uint64_t offset) -> bool;

  std::string path_;
  std::FILE *file_{nullptr};
  lsn_t last_lsn_{INVALID_LSN};
  std::size_t record_count_{0};
  std::uint64_t size_bytes_{0};
  std::atomic<std::uint64_t> fsync_count_{0};
};

}  // namespace bustub::replication
