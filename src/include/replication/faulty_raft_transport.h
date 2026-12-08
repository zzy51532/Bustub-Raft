//===----------------------------------------------------------------------===//
//                         Fault injection decorator for RaftTransport
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

#include "replication/raft_transport.h"

namespace bustub::replication {

/**
 * 把分区/丢包/延迟从 TcpTransport 中解耦出来。
 *
 * 只装饰出站 RPC；入站连接不受影响，所以仍可模拟单向/非对称分区。
 * 生产环境可直接不包这一层，或用 no-op 配置。
 */
class FaultyRaftTransport final : public RaftTransport {
 public:
  explicit FaultyRaftTransport(RaftTransport *inner, int peer_count = 0)
      : inner_(inner), faults_(static_cast<std::size_t>(peer_count > 0 ? peer_count : 0)),
        drop_counters_(faults_.size(), 0) {}

  auto SendAppendEntries(int peer, const AppendEntriesRequest &request, AppendEntriesReply *reply)
      -> bool override {
    if (ShouldDrop(peer)) {
      return false;
    }
    return inner_->SendAppendEntries(peer, request, reply);
  }

  auto RequestVote(int peer, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool override {
    if (ShouldDrop(peer)) {
      return false;
    }
    return inner_->RequestVote(peer, request, reply);
  }

  auto InstallSnapshotChunk(int peer, const SnapshotChunkRequest &request, SnapshotChunkReply *reply)
      -> bool override {
    if (ShouldDrop(peer)) {
      return false;
    }
    return inner_->InstallSnapshotChunk(peer, request, reply);
  }

  auto InstallSnapshot(int peer, const SnapshotRequest &request, SnapshotReply *reply) -> bool override {
    if (ShouldDrop(peer)) {
      return false;
    }
    return inner_->InstallSnapshot(peer, request, reply);
  }

  void SetNetworkFaults(int peer, const NetworkFaults &faults) override {
    std::scoped_lock lock(latch_);
    if (peer < 0) {
      return;
    }
    if (static_cast<std::size_t>(peer) >= faults_.size()) {
      faults_.resize(static_cast<std::size_t>(peer) + 1);
      drop_counters_.resize(faults_.size(), 0);
    }
    faults_[static_cast<std::size_t>(peer)] = faults;
  }

  void ClearNetworkFaults() override {
    std::scoped_lock lock(latch_);
    std::fill(faults_.begin(), faults_.end(), NetworkFaults{});
  }

  auto DroppedCount() const -> std::uint64_t override { return dropped_.load(); }

  auto RpcMetrics() -> RpcMetricsPort * override { return inner_->RpcMetrics(); }

 private:
  auto ShouldDrop(int peer) -> bool {
    NetworkFaults faults;
    {
      std::scoped_lock lock(latch_);
      if (peer < 0 || static_cast<std::size_t>(peer) >= faults_.size()) {
        return false;
      }
      faults = faults_[static_cast<std::size_t>(peer)];
      if (faults.drop_every_nth > 0) {
        auto &counter = drop_counters_[static_cast<std::size_t>(peer)];
        counter++;
        if (counter % static_cast<std::uint64_t>(faults.drop_every_nth) == 0) {
          dropped_.fetch_add(1);
          return true;
        }
      }
    }
    if (faults.partition) {
      dropped_.fetch_add(1);
      return true;
    }
    if (faults.delay_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(faults.delay_ms));
    }
    return false;
  }

  RaftTransport *inner_;
  mutable std::mutex latch_;
  std::vector<NetworkFaults> faults_;
  std::vector<std::uint64_t> drop_counters_;
  std::atomic<std::uint64_t> dropped_{0};
};

}  // namespace bustub::replication
