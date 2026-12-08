//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_messages.h
//
// Identification: src/include/replication/raft_messages.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <vector>

#include "replication/wal_entry.h"

namespace bustub::replication {

/** Wire format of one AppendEntries request. */
struct AppendEntriesRequest {
  int term{0};
  int leader_id{0};
  int prev_log_index{0};
  int prev_log_term{0};
  int leader_commit{0};
  std::vector<WalEntry> entries;
};

/** Wire format of one AppendEntries reply. */
struct AppendEntriesReply {
  int term{0};
  bool success{false};
  int x_term{0};
  int x_index{0};
  int x_len{0};
  int match_index{0};
};

/** Raft RequestVote（论文 §5.2）：候选人拉票。 */
struct RequestVoteRequest {
  int term{0};
  int candidate_id{0};
  int last_log_index{0};
  int last_log_term{0};
  /** PreVote：只探口风，不改对端的 term/votedFor。 */
  bool pre_vote{false};
};

struct RequestVoteReply {
  int term{0};
  bool granted{false};
};

/** 一次性安装的日志前缀（最小快照）。 */
struct SnapshotRequest {
  int last_index{0};
  int last_term{0};
  std::vector<WalEntry> entries;
};

struct SnapshotReply {
  int term{0};
  bool success{false};
};

/**
 * 分块安装快照（P3-B）：一次 RPC 传一块状态字节，带 offset 支持断点续传。
 *
 * 为什么不用"整份前缀一次发"：快照是状态机序列化的结果，大小和状态成正比，
 * 可能几百 MB；一次性放进一个帧会把连接、内存都顶爆，也没法在失败后续传。
 */
struct SnapshotChunkRequest {
  int term{0};
  int leader_id{0};
  int last_index{0};
  int last_term{0};
  std::uint64_t total_bytes{0};
  std::uint64_t offset{0};
  std::vector<char> data;
  std::uint32_t chunk_crc{0};  // 只校验这一块，坏块当场重传
};

struct SnapshotChunkReply {
  int term{0};
  bool success{false};
  bool installed{false};         // 最后一块且落盘/恢复都完成
  std::uint64_t next_offset{0};  // follower 期望的下一个字节（续传点）
};

}  // namespace bustub::replication
