//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_file.h
//
// Identification: src/include/replication/snapshot_file.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "replication/wal_entry.h"

namespace bustub::replication {

/**
 * 磁盘上的快照文件：保存「1..last_index 的日志前缀」。
 *
 * 为什么 leader 压缩日志需要它：我们的快照内容就是日志前缀本身，
 * 一旦把 leader 内存里的前缀丢掉，就必须有地方能把它读回来发给落后的副本。
 *
 * 文件格式（小端）：
 *   magic(4='SNP1') | version(1) | reserved(3) | last_index(4) | last_term(4) | count(4)
 *   | count × { term(4) | lsn(8) | len(4) | payload(len) } | crc32(4)
 *
 * 写入走 tmp → fsync → rename → fsync 目录，避免半截快照。
 */
class SnapshotFile {
 public:
  /** 只记路径，不做 IO；文件不存在也不在这里报错。 */
  explicit SnapshotFile(std::string path);

  SnapshotFile(const SnapshotFile &) = delete;
  auto operator=(const SnapshotFile &) -> SnapshotFile & = delete;

  /** 原子写（tmp → fsync → rename）；超限或失败返回 false。 */
  auto Write(int last_index, int last_term, const std::vector<WalEntry> &entries, std::string *error) -> bool;
  /** 读回并校验 magic/version/CRC；缺失或校验错返回 false。 */
  auto Read(int *last_index, int *last_term, std::vector<WalEntry> *entries, std::string *error) -> bool;
  /** 只探测路径能否打开，不校验内容是否完整。 */
  auto Exists() const -> bool;
  auto Path() const -> const std::string & { return path_; }

 private:
  std::string path_;
};

}  // namespace bustub::replication
