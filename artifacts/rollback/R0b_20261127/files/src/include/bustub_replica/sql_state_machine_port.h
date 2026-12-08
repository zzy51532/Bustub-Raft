//===----------------------------------------------------------------------===//
//                         SQL state machine port
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "bustub_replica/sql_command.h"
#include "bustub_replica/storage_engine.h"

namespace bustub::replica {

/**
 * SqlReplicaService 只依赖这个窄接口；SqlCommandStateMachine 是默认实现。
 * 单测可以注入 Fake，不启动 BusTub。
 */
class SqlStateMachinePort {
 public:
  virtual ~SqlStateMachinePort() = default;

  virtual auto Fenced() const -> bool = 0;
  virtual auto FenceReason() const -> std::string = 0;

  virtual auto TxnStatus(const std::string &txn_id) const -> int = 0;
  virtual auto BeginSession(const std::string &client_id, const std::string &txn_id) -> bool = 0;
  virtual auto SessionTxn(const std::string &client_id) const -> std::string = 0;
  virtual auto HasTxn(const std::string &txn_id) const -> bool = 0;
  virtual auto TxnCompleted(const std::string &txn_id) const -> bool = 0;
  virtual auto CurrentTxnId() -> std::string = 0;

  virtual auto ExecuteLeaderSql(const SqlCommand &command) -> SqlExecResult = 0;
  virtual auto ExecuteLocalSql(const std::string &sql) -> SqlExecResult = 0;
};

}  // namespace bustub::replica
