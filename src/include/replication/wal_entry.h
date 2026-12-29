//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_entry.h
//
// Identification: src/include/replication/wal_entry.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

#include "common/config.h"

namespace bustub::replication {

/** 复制日志中的一条条目。`payload` 是不透明的、已序列化的 WAL 记录。 */
struct WalEntry {
  int term{0};
  /** Raft 日志下标（从 1 开始）；由 ReplicaServer::ApplyCommitted 在 Apply 之前填入。 */
  int index{0};
  lsn_t lsn{INVALID_LSN};
  std::string payload;
};

}  // namespace bustub::replication
