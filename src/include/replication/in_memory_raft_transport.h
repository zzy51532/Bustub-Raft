//===----------------------------------------------------------------------===//
//                         In-memory RaftTransport (test double)
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <functional>
#include <vector>

#include "replication/raft_messages.h"
#include "replication/raft_transport.h"

namespace bustub::replication {

/**
 * 单进程测试用的 RaftTransport：不启 socket，直接调用 handler。
 *
 * 默认所有 RPC 成功；测试可以替换 handler 注入失败/延迟/断言。
 */
class InMemoryRaftTransport final : public RaftTransport {
 public:
  using AppendHandler = std::function<bool(int, const AppendEntriesRequest &, AppendEntriesReply *)>;
  using VoteHandler = std::function<bool(int, const RequestVoteRequest &, RequestVoteReply *)>;
  using SnapshotHandler = std::function<bool(int, const SnapshotChunkRequest &, SnapshotChunkReply *)>;
  using LegacySnapshotHandler = std::function<bool(int, const SnapshotRequest &, SnapshotReply *)>;

  InMemoryRaftTransport() = default;

  auto SendAppendEntries(int peer, const AppendEntriesRequest &request, AppendEntriesReply *reply) -> bool override {
    append_calls++;
    if (append_handler) {
      return append_handler(peer, request, reply);
    }
    if (reply != nullptr) {
      reply->success = true;
    }
    return true;
  }

  auto RequestVote(int peer, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool override {
    vote_calls++;
    if (vote_handler) {
      return vote_handler(peer, request, reply);
    }
    if (reply != nullptr) {
      reply->granted = true;
    }
    return true;
  }

  auto InstallSnapshotChunk(int peer, const SnapshotChunkRequest &request, SnapshotChunkReply *reply) -> bool override {
    snapshot_calls++;
    if (snapshot_handler) {
      return snapshot_handler(peer, request, reply);
    }
    if (reply != nullptr) {
      reply->success = true;
      reply->installed = true;
    }
    return true;
  }

  auto InstallSnapshot(int peer, const SnapshotRequest &request, SnapshotReply *reply) -> bool override {
    legacy_snapshot_calls++;
    if (legacy_snapshot_handler) {
      return legacy_snapshot_handler(peer, request, reply);
    }
    if (reply != nullptr) {
      reply->success = true;
    }
    return true;
  }

  void SetNetworkFaults(int peer, const NetworkFaults &faults) override {
    (void)peer;
    (void)faults;
  }
  void ClearNetworkFaults() override {}
  auto DroppedCount() const -> std::uint64_t override { return 0; }

  AppendHandler append_handler;
  VoteHandler vote_handler;
  SnapshotHandler snapshot_handler;
  LegacySnapshotHandler legacy_snapshot_handler;

  // 调用计数由 raft 后台线程自增、测试主线程读取，必须原子（否则 TSan 报 data race，
  // 且主线程读到的是未同步的普通 int）。
  std::atomic<int> append_calls{0};
  std::atomic<int> vote_calls{0};
  std::atomic<int> snapshot_calls{0};
  std::atomic<int> legacy_snapshot_calls{0};
};

}  // namespace bustub::replication
