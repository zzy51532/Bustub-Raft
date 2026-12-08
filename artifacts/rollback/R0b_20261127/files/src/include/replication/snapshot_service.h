//===----------------------------------------------------------------------===//
//                         Snapshot service
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "replication/metrics.h"
#include "replication/raft_transport.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"

namespace bustub::replication {

struct SnapshotContext {
  std::function<int()> last_applied;
  std::function<int(int)> term_at;
  std::function<int()> base_index;
  std::function<bool(int)> compact_raft_log;
  std::function<bool(int)> compact_wal;
  std::function<int()> current_term;
  std::function<int()> node_id;
  std::function<int()> peer_count;
  std::function<void(int)> on_higher_term;
  std::function<void(int, int)> on_snapshot_sent;  // (peer, index)
  std::function<bool(int, int)> adopt_leader;      // (term, leader_id)
  std::function<int()> last_log_index;
  std::function<void(int, int)> install_base;      // (last_index, last_term)
};

struct SnapshotMetrics {
  Counter *snapshots_total{nullptr};
  Counter *snapshot_chunks_total{nullptr};
  Counter *snapshot_bytes_sent_total{nullptr};
  Histogram *snapshot_send_latency{nullptr};
  Counter *install_snapshots_total{nullptr};
  Histogram *install_snapshot_latency{nullptr};
  std::atomic<int> *persist_errors{nullptr};
};

/**
 * 快照 take/send/load 的独立服务。
 *
 * install 仍暂时留在 ReplicaServer（下一步迁入）；本类先把
 * snapshot index/bytes、发送进度、stage 之外的 take/send 状态收口。
 */
class SnapshotService {
 public:
  SnapshotService() = default;

  void SetStore(SnapshotStore *store) { store_ = store; }
  void SetHost(StateMachineHost *host) { host_ = host; }
  void SetTransport(RaftTransport *transport) { transport_ = transport; }
  void SetContext(SnapshotContext context) { context_ = std::move(context); }
  void SetMetrics(SnapshotMetrics metrics) { metrics_ = metrics; }
  void SetChunkBudget(int chunks);

  auto TakeSnapshot() -> int;
  auto SendToPeer(int peer) -> bool;
  auto LoadForSend(int *index, int *term, std::string *state_path, std::uint64_t *state_size) -> bool;
  /**
   * follower 侧分块安装（P3-B）。
   *
   * R-SNAP-01 契约（调用方负责）：必须由 ReplicaServer::InstallSnapshotChunk 在 apply_latch_ 下调用
   * （与 v1 InstallSnapshot 一致）。这样本方法内的 SaveFromFile / RestoreFromFile / install_base
   * 与 follower 的 AppendEntries/Apply 不会交错，install_base 回调也只前进、不回退 commit/applied。
   * 调用方还须保证不会在本方法持 snapshot_stage_latch_ 时反向去取 apply_latch_（当前无此路径）。
   */
  auto InstallChunk(const SnapshotChunkRequest &request) -> SnapshotChunkReply;

  auto Index() const -> int { return snapshot_index_.load(); }
  auto Bytes() const -> std::uint64_t { return snapshot_bytes_.load(); }
  void SetPosition(int index, std::uint64_t bytes) {
    snapshot_index_ = index;
    snapshot_bytes_ = bytes;
  }
  auto Store() -> SnapshotStore * { return store_; }

 private:
  SnapshotStore *store_{nullptr};
  StateMachineHost *host_{nullptr};
  RaftTransport *transport_{nullptr};
  SnapshotContext context_;
  SnapshotMetrics metrics_;

  std::mutex take_latch_;
  std::mutex snapshot_stage_latch_;
  std::string snapshot_stage_path_;
  int snapshot_stage_index_{0};
  std::uint64_t snapshot_stage_bytes_{0};
  std::mutex send_latch_;
  std::atomic<int> snapshot_index_{0};
  std::atomic<std::uint64_t> snapshot_bytes_{0};
  std::atomic<int> chunk_budget_{8};

  std::vector<std::uint64_t> snapshot_offset_;
  std::vector<int> snapshot_send_index_;
  std::vector<std::uint64_t> snapshot_send_total_bytes_;
  std::vector<std::chrono::steady_clock::time_point> last_snapshot_attempt_;
};

}  // namespace bustub::replication
