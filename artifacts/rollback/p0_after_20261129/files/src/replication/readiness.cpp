//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// readiness.cpp
//
// Identification: src/replication/readiness.cpp
//
// 方向一 P0-5：`/readyz` 统一判定（纯函数）+ ReplicaServer 内部只读探针。
// 语义/优先级见 readiness.h 文件头。
//
//===----------------------------------------------------------------------===//

#include "replication/readiness.h"

#include <utility>

#include "replication/tcp_transport.h"

namespace bustub::replication {

auto ReadinessReasonName(ReadinessReason reason) -> const char * {
  switch (reason) {
    case ReadinessReason::kReady:
      return "ready";
    case ReadinessReason::kProcessNotAlive:
      return "process not alive";
    case ReadinessReason::kFenced:
      return "fenced";
    case ReadinessReason::kRaftNotStarted:
      return "raft not started";
    case ReadinessReason::kNoLeader:
      return "no leader";
  }
  return "unknown";
}

auto EvaluateReadiness(const ReadinessInputs &inputs) -> Readiness {
  Readiness readiness;
  // 顺序即优先级：FENCE 是数据安全终态，必须优先于"未启动/未选主"暴露。
  if (!inputs.process_alive) {
    readiness.ready = false;
    readiness.reason = ReadinessReason::kProcessNotAlive;
    return readiness;
  }
  if (inputs.fenced) {
    readiness.ready = false;
    readiness.reason = ReadinessReason::kFenced;
    return readiness;
  }
  if (!inputs.raft_started) {
    readiness.ready = false;
    readiness.reason = ReadinessReason::kRaftNotStarted;
    return readiness;
  }
  if (!inputs.has_leader) {
    readiness.ready = false;
    readiness.reason = ReadinessReason::kNoLeader;
    return readiness;
  }
  readiness.ready = true;
  readiness.reason = ReadinessReason::kReady;
  return readiness;
}

auto ProbeReplicaServer(ReplicaServer &server) -> ReplicaProbeResult {
  ReplicaProbeResult result;
  result.fenced = server.raft_node_.InstallFenced();
  result.raft_started = server.raft_node_.RaftStarted();
  result.has_leader = server.LeaderId() >= 0;
  return result;
}

}  // namespace bustub::replication
