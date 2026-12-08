//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL command state machine
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bustub_replica/sql_command.h"
#include "bustub_replica/sql_state_machine_port.h"
#include "bustub_replica/storage_engine.h"
#include "replication/state_machine.h"

namespace bustub::replica {

using SqlExecutionResult = SqlExecResult;

/**
 * 命令级 SQL 状态机：
 *   - payload = SqlCommand 编码；
 *   - Apply：把命令按 Raft 顺序执行到本地 BusTub；
 *   - Serialize/Restore：整库逻辑 checkpoint（CREATE TABLE / CREATE INDEX / INSERT）
 *     + request_id 去重表。不再只存命令日志。
 *
 * 这是 MVP 路线；真正的 WAL 记录级复制需要扩展 BusTub LogRecord 的 index/catalog 字段。
 */
class SqlCommandStateMachine final : public replication::StateMachine, public SqlStateMachinePort {
 public:
  SqlCommandStateMachine(std::string db_path, int self_node);
  ~SqlCommandStateMachine() override = default;

  void Apply(const replication::WalEntry &entry) override;
  auto Query(const std::string &key, std::string *value) -> bool override;
  auto Serialize(std::vector<char> *state) -> bool override;
  auto SerializeToFile(const std::string &path) -> bool override;
  auto RestoreFromFile(const std::string &path) -> bool override;
  auto Restore(const char *data, std::size_t size) -> bool override;
  void Reset() override;

  /** 只读 SQL：leader 本地执行，不进入 Raft 日志。 */
  auto ExecuteLocalSql(const std::string &sql) -> SqlExecutionResult;

  /** leader 侧：执行一条已经提交的 SQL（命令日志由 Apply 负责记录）。 */
  auto ExecuteLeaderSql(const SqlCommand &command) -> SqlExecutionResult;

  /** commit 后执行失败：标记本副本不一致，拒绝继续服务。 */
  void Fence(const std::string &reason);

  auto Fenced() const -> bool;
  auto FenceReason() const -> std::string;

  auto DbPath() const -> const std::string & { return db_path_; }

  /** 当前 BusTub managed txn 的 id（无活动事务返回空）。 */
  auto CurrentTxnId() -> std::string;

  /** 切主时显式 abort 旧会话遗留的事务。 */
  void AbortOpenTxn();

  /** 显式事务（Step 2）：按逻辑 txn_id 管理本地 BusTub Transaction。 */
  auto BeginTxn(const std::string &txn_id) -> bool;
  auto HasTxn(const std::string &txn_id) const -> bool;
  auto TxnCompleted(const std::string &txn_id) const -> bool;
  auto TxnStatus(const std::string &txn_id) const -> int;  // 0 unknown, 1 active, 2 committed, 3 aborted
  auto BeginSession(const std::string &client_id, const std::string &txn_id) -> bool;
  auto SessionTxn(const std::string &client_id) const -> std::string;
  auto EndSessionForTxn(const std::string &txn_id) -> void;
  auto ExecuteTxnSql(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult;
  auto AbortTxn(const std::string &txn_id) -> bool;

  /** 读写一条已提交事务命令的结果（handler 用，不重复执行）。 */
  auto ResultForRequest(std::uint64_t request_id, SqlExecutionResult *result) const -> bool;
  auto ActiveTxnIds() const -> std::vector<std::string>;

 private:
  auto BeginTxnLocked(const std::string &txn_id, timestamp_t read_ts) -> bool;
  auto BeginSessionLocked(const std::string &client_id, const std::string &txn_id) -> bool;
  void EndSessionForTxnLocked(const std::string &txn_id);
  auto ExecuteTxnSqlLocked(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult;
  auto CommitTxnLocked(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecutionResult;
  auto AbortTxnLocked(const std::string &txn_id) -> SqlExecutionResult;
  void AbortAllTxnsLocked();

  auto ExecuteLocked(const std::string &sql) -> SqlExecutionResult;
  void RecordCommandLocked(const SqlCommand &command);
  void FenceLocked(const std::string &reason);

  auto SnapshotFormatVersion() const -> std::uint32_t { return 5; }

  std::string db_path_;
  int self_node_;
  std::unique_ptr<StorageEngine> storage_;
  std::vector<SqlCommand> commands_;
  std::unordered_set<std::uint64_t> seen_requests_;
  std::unordered_set<std::uint64_t> executed_requests_;
  std::unordered_map<std::uint64_t, std::string> results_;
  std::unordered_map<std::string, bool> completed_txns_;  // true=committed, false=aborted
  std::unordered_map<std::string, std::string> sessions_;  // client_id -> active txn_id
  bool fenced_{false};
  std::string fence_reason_;
  mutable std::mutex mutex_;
};

}  // namespace bustub::replica
