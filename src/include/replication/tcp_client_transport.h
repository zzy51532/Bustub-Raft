//===----------------------------------------------------------------------===//
//                         Tcp client transport adapter
//===----------------------------------------------------------------------===//

#pragma once

#include "replication/client_transport.h"
#include "replication/tcp_transport.h"

namespace bustub::replication {

class TcpClientTransport final : public ClientTransport {
 public:
  /** 复用外部 TcpTransport 的连接管理；不接管其生命周期。 */
  explicit TcpClientTransport(TcpTransport *transport) : transport_(transport) {}

  auto Propose(int node, const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool override {
    return transport_->Propose(node, payload, lsn, reply);
  }
  auto Query(int node, const QueryRequest &request, QueryReply *reply) -> bool override {
    return transport_->Query(node, request, reply);
  }
  auto SqlQuery(int node, const SqlRequest &request, SqlReply *reply) -> bool override {
    return transport_->SqlQuery(node, request, reply);
  }
  auto TakeSnapshot(int node, TakeSnapshotReply *reply) -> bool override {
    return transport_->TakeSnapshot(node, reply);
  }
  auto SetPeerFaults(int node, const PeerFaultsRequest &request, PeerFaultsReply *reply) -> bool override {
    return transport_->SetPeerFaults(node, request, reply);
  }
  auto QueryStatus(int follower, int *log_size, int *commit_index) -> bool override {
    return transport_->QueryStatus(follower, log_size, commit_index);
  }

  auto QueryStats(int follower, ReplicaStats *stats) -> bool override {
    return transport_->QueryStats(follower, stats);
  }

 private:
  TcpTransport *transport_;
};

}  // namespace bustub::replication
