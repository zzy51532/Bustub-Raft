//===----------------------------------------------------------------------===//
//                         BusTub replication: BusTub storage adapter
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>
#include <unordered_map>

#include "bustub_replica/storage_engine.h"

namespace bustub {
class BusTubInstance;
}

namespace bustub::replica {

class BusTubStorageEngine final : public StorageEngine {
 public:
  /** 在 db_path 上构造 BusTub 实例并开启 managed txn，构造即打开数据库。 */
  explicit BusTubStorageEngine(std::string db_path);
  ~BusTubStorageEngine() override;

  auto ExecuteLocal(const std::string &sql) -> SqlExecResult override;
  auto ExecuteInTxn(const std::string &txn_id, const std::string &sql) -> SqlExecResult override;

  auto BeginTxn(const std::string &txn_id, timestamp_t read_ts) -> bool override;
  auto CommitTxn(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecResult override;
  auto AbortTxn(const std::string &txn_id) -> SqlExecResult override;
  void AbortAllTxns() override;

  auto HasTxn(const std::string &txn_id) const -> bool override;
  auto ActiveTxnIds() const -> std::vector<std::string> override;
  auto CurrentTxnId() const -> std::string override;

  auto SerializeDatabase(std::vector<char> *out) -> bool override;
  auto RestoreDatabase(const char *data, std::size_t size) -> bool override;
  auto SerializeDatabaseToFile(const std::string &path) -> bool override;
  auto RestoreDatabaseFromFile(const std::string &path) -> bool override;
  auto RestoreLegacyDatabase(const std::vector<char> &catalog, const std::vector<char> &db_bytes,
                             const std::vector<std::string> &index_ddl) -> bool override;

  void Reset() override;
  auto DbPath() const -> const std::string & override { return db_path_; }

 private:
  auto RestoreDatabaseLocked(const char *catalog, std::size_t catalog_size, const char *db, std::size_t db_size,
                             const std::vector<std::string> *index_ddl) -> bool;
  auto RestoreCommitTsLocked() -> void;

  std::string db_path_;
  std::unique_ptr<BusTubInstance> db_;
  std::unordered_map<std::string, Transaction *> txns_;
};

}  // namespace bustub::replica
