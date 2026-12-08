//===----------------------------------------------------------------------===//
//                         Raft outbound transport port
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>

namespace bustub::replication {

struct AppendEntriesRequest;
struct AppendEntriesReply;
struct RequestVoteRequest;
struct RequestVoteReply;
struct SnapshotChunkRequest;
struct SnapshotChunkReply;
struct SnapshotRequest;
struct SnapshotReply;
class RpcMetricsPort;

/** 网络故障注入：只影响本节点发往某个 peer 的方向。 */
struct NetworkFaults {
  bool partition{false};
  int drop_every_nth{0};
  int delay_ms{0};
};

/**
 * Raft 核心只依赖这个 Port；TcpTransport / InMemoryTransport / FaultyProxy 都是实现。
 *
 * 方法粒度是“一次 RPC”，不是“一条日志”，因此虚函数调用成本可接受；
 * 选举/复制/commit 的内部逻辑仍是显式 if/switch，不引入 State 模式。
 */
class RaftTransport {
 public:
  virtual ~RaftTransport() = default;

  virtual auto SendAppendEntries(int peer, const AppendEntriesRequest &request, AppendEntriesReply *reply)
      -> bool = 0;
  virtual auto RequestVote(int peer, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool = 0;
  virtual auto InstallSnapshotChunk(int peer, const SnapshotChunkRequest &request, SnapshotChunkReply *reply)
      -> bool = 0;
  virtual auto InstallSnapshot(int peer, const SnapshotRequest &request, SnapshotReply *reply) -> bool = 0;

  /** 测试/演示用故障注入；生产实现可 no-op。 */
  virtual void SetNetworkFaults(int peer, const NetworkFaults &faults) = 0;
  virtual void ClearNetworkFaults() = 0;
  virtual auto DroppedCount() const -> std::uint64_t = 0;

  /** 可选：RPC 指标源；非 TCP 实现可返回 nullptr。 */
  virtual auto RpcMetrics() -> RpcMetricsPort * { return nullptr; }
};

}  // namespace bustub::replication
