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

/** One entry of the replicated log. `payload` is an opaque, already-serialized WAL record. */
struct WalEntry {
  int term{0};
  /** Raft log index (1-based); filled by ReplicaServer::ApplyCommitted before Apply. */
  int index{0};
  lsn_t lsn{INVALID_LSN};
  std::string payload;
};

}  // namespace bustub::replication
