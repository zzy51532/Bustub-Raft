//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// dynamic_tcp_transport.h
//
// Identification: src/include/replication/dynamic_tcp_transport.h
//
// M1 dynamic outbound transport: RPCs are keyed by ReplicaId and resolved through
// a mutable ReplicaId -> Endpoint table (sparse ids, learners, endpoint updates).
// The legacy TcpTransport (fixed port array, public API) is untouched; static mode
// keeps using it. One-shot `*At(host, port, ...)` helpers serve the Join RPC and
// raftctl endpoints without changing any existing wire message.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "replication/client_messages.h"
#include "replication/membership.h"
#include "replication/membership_messages.h"
#include "replication/raft_messages.h"
#include "replication/raft_transport.h"

namespace bustub::replication {

class DynamicTcpTransport : public RaftTransport {
 public:
  explicit DynamicTcpTransport(int self_id);
  ~DynamicTcpTransport() override;

  DynamicTcpTransport(const DynamicTcpTransport &) = delete;
  auto operator=(const DynamicTcpTransport &) -> DynamicTcpTransport & = delete;

  // ---- RaftTransport (peer == ReplicaId) ----
  auto SendAppendEntries(int peer, const AppendEntriesRequest &request, AppendEntriesReply *reply) -> bool override;
  auto RequestVote(int peer, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool override;
  auto InstallSnapshotChunk(int peer, const SnapshotChunkRequest &request, SnapshotChunkReply *reply) -> bool override;
  auto InstallSnapshot(int peer, const SnapshotRequest &request, SnapshotReply *reply) -> bool override;
  void SetNetworkFaults(int peer, const NetworkFaults &faults) override;
  void ClearNetworkFaults() override;
  auto DroppedCount() const -> std::uint64_t override;

  /** 注册/刷新成员 endpoint；不在列表中的节点会被摘除并关闭其连接。 */
  void SyncEndpoints(const std::vector<MembershipMember> &members);
  /** 增删连接清理：移除单个 ReplicaId（不存在则 no-op）。 */
  void RemoveEndpoint(int id);
  /** 共享密钥认证（每条新连接先发 kAuth；与 TcpTransport 同一帧）。 */
  void SetAuthToken(std::string token);
  auto SelfId() const -> int;
  /** 已注册的 replica 数（诊断/测试用）。 */
  auto EndpointCount() const -> std::size_t;
  auto HasEndpoint(int id) const -> bool;

  // ---- one-shot clients (fresh connection per call; optional kAuth first) ----
  auto QueryStatsAt(const std::string &host, int port, ReplicaStats *stats) -> bool;
  auto MembershipStatusAt(const std::string &host, int port, MembershipStatusReply *reply) -> bool;
  auto MembershipChangeAt(const std::string &host, int port, const MembershipChangeRequest &request,
                          MembershipChangeReply *reply) -> bool;
  auto JoinAt(const std::string &host, int port, const JoinRequest &request, JoinReply *reply) -> bool;
  auto ProposeAt(const std::string &host, int port, const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool;
  auto QueryAt(const std::string &host, int port, const QueryRequest &request, QueryReply *reply) -> bool;
  auto TakeSnapshotAt(const std::string &host, int port, TakeSnapshotReply *reply) -> bool;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace bustub::replication
