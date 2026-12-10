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
  /** 建本地 BusTub 存储引擎并读 FENCE 文件；存在即保持 fenced。 */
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

  /** 节点是否已 fence；为真时后续 SQL 请求一律拒绝执行。 */
  auto Fenced() const -> bool;
  /** 返回触发 fence 的原因文本；未 fence 时为空串。 */
  auto FenceReason() const -> std::string;

  auto DbPath() const -> const std::string & { return db_path_; }

  /** 当前 BusTub managed txn 的 id（无活动事务返回空）。 */
  auto CurrentTxnId() -> std::string;

  /** 切主时显式 abort 旧会话遗留的事务。 */
  void AbortOpenTxn();

  /** 显式事务（Step 2）：按逻辑 txn_id 管理本地 BusTub Transaction。 */
  auto BeginTxn(const std::string &txn_id) -> bool;
  auto HasTxn(const std::string &txn_id) const -> bool;
  /** 该事务是否已有终态（已提交或已中止），用于重试幂等判定。 */
  auto TxnCompleted(const std::string &txn_id) const -> bool;
  auto TxnStatus(const std::string &txn_id) const -> int;  // 0 unknown, 1 active, 2 committed, 3 aborted
  /** 绑定 client 到事务；id 为空或该 client 已绑别的事务时返回 false（SESSION_BUSY）。 */
  auto BeginSession(const std::string &client_id, const std::string &txn_id) -> bool;
  /** 查 client 当前绑定的事务 id；未绑定返回空串。 */
  auto SessionTxn(const std::string &client_id) const -> std::string;
  /** 按事务 id 清除全部 session 绑定；无对应绑定时不改动。 */
  auto EndSessionForTxn(const std::string &txn_id) -> void;
  /** 在指定事务内执行 SQL（可读写并改动存储状态）；已 fence 时直接返回失败。 */
  auto ExecuteTxnSql(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult;
  /** 回滚事务并记终态；已提交的返回 false，已回滚的重复调用返回 true。 */
  auto AbortTxn(const std::string &txn_id) -> bool;

  /** 读写一条已提交事务命令的结果（handler 用，不重复执行）。 */
  auto ResultForRequest(std::uint64_t request_id, SqlExecutionResult *result) const -> bool;
  /** 列出当前进行中的事务 id；无存储层时返回空表。 */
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
