//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL replica service
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <cstdint>
#include <string>

#include "bustub_replica/sql_state_machine_port.h"
#include "replication/client_messages.h"
#include "replication/metrics.h"

namespace bustub::replica {

/**
 * SQL replica service：把“SQL RPC 语义”从 ReplicaServer/tool main 中拆出来。
 *
 * 只依赖：
 *   - SqlConsensusPort（Propose/Query/Term/Leader/LastApplied）；
 *   - SqlCommandStateMachine（命令解码、事务/session/去重/fence）；
 *   - 自己的 SQL 指标。
 *
 * 不再直接持有 ReplicaServer，也不做 Raft 选举/复制。
 */
class SqlConsensusPort {
 public:
  virtual ~SqlConsensusPort() = default;

  virtual auto Propose(const std::string &payload, lsn_t lsn) -> replication::ProposeReply = 0;
  virtual auto Query() -> replication::QueryReply = 0;
  virtual auto Term() -> int = 0;
  virtual auto LeaderId() -> int = 0;
  virtual auto LastApplied() -> int = 0;
  virtual auto IsLeader() -> bool = 0;
};

struct SqlReplicaOptions {
  int self_node{0};
};

struct SqlReplicaMetrics {
  replication::Counter select_total;
  replication::Counter write_total;
  replication::Counter error_total;
  replication::Counter fence_total;
  replication::Counter follower_read_total;
  replication::Counter follower_not_ready_total;
  replication::Counter leader_read_index_total;
  replication::Counter stale_read_total;
  replication::Histogram latency;
};

class SqlReplicaService {
 public:
  /** 只保存状态机/共识端口与选项；不注册指标、不起线程。 */
  SqlReplicaService(SqlStateMachinePort *state_machine, SqlConsensusPort *consensus, SqlReplicaOptions options);

  /** 分流一条 SQL 请求：只读本地执行，写命令先 Propose 复制，非 leader 返回 not_leader。 */
  auto Handle(const replication::SqlRequest &request) -> replication::SqlReply;

  auto Metrics() -> SqlReplicaMetrics & { return metrics_; }
  /** 把本服务的计数器与直方图按 node 标签注册进 registry，供指标导出。 */
  void RegisterMetrics(replication::MetricsRegistry *metrics, int node);

 private:
  auto Finish(bool ok, bool read_only, const std::chrono::steady_clock::time_point &started) -> void;

  SqlStateMachinePort *state_machine_;
  SqlConsensusPort *consensus_;
  SqlReplicaOptions options_;
  SqlReplicaMetrics metrics_;
};

}  // namespace bustub::replica
