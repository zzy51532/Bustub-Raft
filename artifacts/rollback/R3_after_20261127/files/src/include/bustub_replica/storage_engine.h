//===----------------------------------------------------------------------===//
//                         BusTub replication: storage engine port
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "common/config.h"
#include "concurrency/transaction.h"
#include "type/timestamp_type.h"

namespace bustub::replica {

struct SqlExecResult {
  bool ok{false};
  std::string output;
};

/**
 * SQL 状态机与 BusTub 之间的 Adapter Port。
 *
 * 执行/事务、物理数据库快照都在这里；SqlCommandStateMachine 只负责
 * command 去重、session、completed 状态、FENCE 和快照元数据。
 */
class StorageEngine {
 public:
  virtual ~StorageEngine() = default;

  virtual auto ExecuteLocal(const std::string &sql) -> SqlExecResult = 0;
  virtual auto ExecuteInTxn(const std::string &txn_id, const std::string &sql) -> SqlExecResult = 0;

  virtual auto BeginTxn(const std::string &txn_id, timestamp_t read_ts) -> bool = 0;
  virtual auto CommitTxn(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecResult = 0;
  virtual auto AbortTxn(const std::string &txn_id) -> SqlExecResult = 0;
  virtual void AbortAllTxns() = 0;

  virtual auto HasTxn(const std::string &txn_id) const -> bool = 0;
  virtual auto ActiveTxnIds() const -> std::vector<std::string> = 0;
  virtual auto CurrentTxnId() const -> std::string = 0;

  /** BusTub 数据库快照（DAT1：catalog + raw db）。 */
  virtual auto SerializeDatabase(std::vector<char> *out) -> bool = 0;
  virtual auto RestoreDatabase(const char *data, std::size_t size) -> bool = 0;
  virtual auto SerializeDatabaseToFile(const std::string &path) -> bool = 0;
  virtual auto RestoreDatabaseFromFile(const std::string &path) -> bool = 0;

  /** 兼容旧 SQP3/SQP4：catalog + raw db + index DDL。 */
  virtual auto RestoreLegacyDatabase(const std::vector<char> &catalog, const std::vector<char> &db_bytes,
                                     const std::vector<std::string> &index_ddl) -> bool = 0;

  virtual void Reset() = 0;
  virtual auto DbPath() const -> const std::string & = 0;
};

}  // namespace bustub::replica
