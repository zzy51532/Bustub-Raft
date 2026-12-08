//===----------------------------------------------------------------------===//
//                         Client side transport port
//===----------------------------------------------------------------------===//

#pragma once

#include "replication/client_messages.h"

namespace bustub::replication {

/**
 * SQL/控制面客户端使用的 transport 窄接口。
 *
 * 与 RaftTransport（AppendEntries/Vote/InstallSnapshot）分开，避免
 * SqlReplicaService / tools 依赖整个 TcpTransport + Raft 内部类型。
 */
class ClientTransport {
 public:
  virtual ~ClientTransport() = default;

  virtual auto Propose(int node, const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool = 0;
  virtual auto Query(int node, const QueryRequest &request, QueryReply *reply) -> bool = 0;
  virtual auto SqlQuery(int node, const SqlRequest &request, SqlReply *reply) -> bool = 0;
  virtual auto TakeSnapshot(int node, TakeSnapshotReply *reply) -> bool = 0;
  virtual auto SetPeerFaults(int node, const PeerFaultsRequest &request, PeerFaultsReply *reply) -> bool = 0;
  virtual auto QueryStatus(int follower, int *log_size, int *commit_index) -> bool = 0;
  virtual auto QueryStats(int follower, ReplicaStats *stats) -> bool = 0;
};

}  // namespace bustub::replication
