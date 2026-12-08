//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_probe.cpp
//
// Identification: src/replication/replica_probe.cpp
//
// P2-2a（49c §3 方案 A2）：`/readyz` 的 Facade friend 探针独立 TU。
//
// WHY: 探针需要读取 `ReplicaServer` 的私有 Raft 状态（`raft_node_`），因此必须是 friend；
// 把它与纯判定分开后，readiness.cpp 不再 include tcp_transport.h，本文件成为唯一
// 「为了探针而需要完整 ReplicaServer」的 TU。
// 语义/生命周期契约见 replica_probe.h 文件头（调用方须保证 server 存活）。
//
//===----------------------------------------------------------------------===//

#include "replication/replica_probe.h"

#include "replication/tcp_transport.h"  // ReplicaServer 完整定义（唯一需要它的探针 TU）

namespace bustub::replication {

auto ReplicaProbe::Collect() const -> ReplicaProbeResult {
  ReplicaProbeResult result;
  result.fenced = server_.raft_node_.InstallFenced();
  result.raft_started = server_.raft_node_.RaftStarted();
  result.has_leader = server_.LeaderId() >= 0;
  return result;
}

auto ProbeReplicaServer(ReplicaServer &server) -> ReplicaProbeResult { return ReplicaProbe(server).Collect(); }

}  // namespace bustub::replication
