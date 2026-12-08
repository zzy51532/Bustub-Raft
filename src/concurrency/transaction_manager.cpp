//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// transaction_manager.cpp
//
// Identification: src/concurrency/transaction_manager.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "concurrency/transaction_manager.h"

#include <algorithm>
#include <memory>
#include <mutex>  // NOLINT
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

#include "catalog/catalog.h"
#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/config.h"
#include "common/exception.h"
#include "common/macros.h"
#include "common/trace.h"
#include "concurrency/transaction.h"
#include "execution/execution_common.h"
#include "storage/table/table_heap.h"
#include "storage/table/tuple.h"
#include "type/type_id.h"
#include "type/value.h"
#include "type/value_factory.h"

namespace bustub {

/**
 * Begins a new transaction.
 * @param isolation_level an optional isolation level of the transaction.
 * @return an initialized transaction
 */
auto TransactionManager::Begin(IsolationLevel isolation_level) -> Transaction * {
  BUSTUB_TRACE_SCOPE("TransactionManager::Begin");
  std::unique_lock<std::shared_mutex> l(txn_map_mutex_);
  auto txn_id = next_txn_id_++;
  auto txn = std::make_unique<Transaction>(txn_id, isolation_level);
  auto *txn_ref = txn.get();
  txn_map_.insert(std::make_pair(txn_id, std::move(txn)));
  txn_ref->read_ts_ = last_commit_ts_.load();

  running_txns_.AddTxn(txn_ref->read_ts_);
  BUSTUB_TRACE("  └─ txn {} 开始，read_ts={}", txn_ref->GetTransactionIdHumanReadable(), txn_ref->read_ts_.load());

  // WAL：记录 BEGIN，恢复时才能区分"崩溃时仍然活跃的事务"与已结束的事务
  if (log_manager_ != nullptr && enable_logging) {
    LogRecord record(txn_id, INVALID_LSN, LogRecordType::BEGIN);
    log_manager_->AppendLogRecord(&record);
  }
  return txn_ref;
}

auto TransactionManager::BeginAt(timestamp_t read_ts, IsolationLevel isolation_level) -> Transaction * {
  BUSTUB_TRACE_SCOPE("TransactionManager::BeginAt");
  std::unique_lock<std::shared_mutex> l(txn_map_mutex_);
  const auto txn_id = next_txn_id_++;
  auto txn = std::make_unique<Transaction>(txn_id, isolation_level);
  auto *txn_ref = txn.get();
  txn_map_.insert(std::make_pair(txn_id, std::move(txn)));
  txn_ref->read_ts_ = std::max(read_ts, last_commit_ts_.load());
  running_txns_.AddTxn(txn_ref->read_ts_);
  if (log_manager_ != nullptr && enable_logging) {
    LogRecord record(txn_id, INVALID_LSN, LogRecordType::BEGIN);
    log_manager_->AppendLogRecord(&record);
  }
  return txn_ref;
}

/** @brief Verify if a txn satisfies serializability using OCC backward validation. */
auto TransactionManager::VerifyTxn(Transaction *txn) -> bool {
  const auto &write_sets = txn->GetWriteSets();
  if (write_sets.empty()) {
    // The course contract does not require validation for read-only
    // transactions, and there is no write set that can create a dependency.
    return true;
  }

  std::vector<std::shared_ptr<Transaction>> conflict_txns;
  {
    std::shared_lock<std::shared_mutex> lck(txn_map_mutex_);
    for (const auto &[txn_id, other_txn] : txn_map_) {
      if (txn_id == txn->GetTransactionId() || other_txn->GetTransactionState() != TransactionState::COMMITTED) {
        continue;
      }
      if (other_txn->GetCommitTs() > txn->GetReadTs()) {
        conflict_txns.emplace_back(other_txn);
      }
    }
  }

  for (const auto &other_txn : conflict_txns) {
    for (const auto &[table_oid, rids] : other_txn->GetWriteSets()) {
      const auto table_info = catalog_->GetTable(table_oid);
      BUSTUB_ENSURE(table_info != nullptr, "table in transaction write set does not exist");
      const auto &schema = table_info->schema_;
      const auto predicate_iter = txn->GetScanPredicates().find(table_oid);
      if (predicate_iter == txn->GetScanPredicates().end()) {
        continue;
      }

      const auto satisfies_predicate = [&](const std::optional<Tuple> &tuple) {
        if (!tuple.has_value()) {
          return false;
        }
        for (const auto &predicate : predicate_iter->second) {
          const auto value = predicate->Evaluate(&*tuple, schema);
          if (!value.IsNull() && value.GetAs<bool>()) {
            return true;
          }
        }
        return false;
      };

      for (const auto rid : rids) {
        auto [base_meta, base_tuple, link] = GetTupleAndUndoLink(this, table_info->table_.get(), rid);
        std::vector<UndoLog> newer_logs;
        std::optional<Tuple> before_tuple;
        std::optional<Tuple> after_tuple;
        bool found_update = false;

        while (link.has_value() && link->IsValid()) {
          const auto undo_log = GetUndoLogOptional(*link);
          if (!undo_log.has_value()) {
            break;
          }

          if (link->prev_txn_ == other_txn->GetTransactionId()) {
            after_tuple = ReconstructTuple(&schema, base_tuple, base_meta, newer_logs);
            newer_logs.emplace_back(*undo_log);
            before_tuple = ReconstructTuple(&schema, base_tuple, base_meta, newer_logs);
            found_update = true;
            break;
          }

          newer_logs.emplace_back(*undo_log);
          link = undo_log->prev_version_;
        }

        if (!found_update) {
          // An insert has no undo log.  If the oldest version remaining on the
          // chain starts at this transaction's commit timestamp, the tuple was
          // absent before the insert and is the after image of the conflict.
          const auto oldest_ts = newer_logs.empty() ? base_meta.ts_ : newer_logs.back().ts_;
          if (oldest_ts == other_txn->GetCommitTs()) {
            after_tuple = ReconstructTuple(&schema, base_tuple, base_meta, newer_logs);
          }
        }

        if (satisfies_predicate(before_tuple) || satisfies_predicate(after_tuple)) {
          return false;
        }
      }
    }
  }

  return true;
}

/**
 * Commits a transaction.
 * @param txn the transaction to commit, the txn will be managed by the txn manager so no need to delete it by
 * yourself
 */
auto TransactionManager::Commit(Transaction *txn) -> bool {
  BUSTUB_TRACE_SCOPE("TransactionManager::Commit(txn {})", txn->GetTransactionIdHumanReadable());
  std::unique_lock<std::mutex> commit_lck(commit_mutex_);

  if (txn->state_ != TransactionState::RUNNING) {
    throw Exception("txn not in running state");
  }

  const auto commit_ts = last_commit_ts_.load() + 1;

  if (txn->GetIsolationLevel() == IsolationLevel::SERIALIZABLE) {
    if (!VerifyTxn(txn)) {
      commit_lck.unlock();
      Abort(txn);
      return false;
    }
  }

  // WAL：COMMIT 必须在多数派持久化之后，才能发布 commit_ts/可见性。
  // 失败时回滚事务，不能留下“已提交但未复制”的状态。
  // P2-4：WaitForReplicated 是 legacy 桥接（只有 BUSTUB_ENABLE_LEGACY_REPLICATION=ON 的
  // legacy job 里 attach 后才有真实等待语义）；默认生产构建没有复制层，恒立即返回 true，
  // 即"未 attach 的空操作"语义不变。P2-4 退场（删端口）时连同本调用一起删除。
  if (log_manager_ != nullptr && enable_logging) {
    LogRecord record(txn->GetTransactionId(), INVALID_LSN, LogRecordType::COMMIT);
    const lsn_t commit_lsn = log_manager_->AppendLogRecord(&record);
    if (commit_lsn == INVALID_LSN || !log_manager_->WaitForReplicated(commit_lsn)) {
      commit_lck.unlock();
      Abort(txn);
      return false;
    }
  }

  std::unique_lock<std::shared_mutex> lck(txn_map_mutex_);

  for (const auto &[table_oid, write_set] : txn->write_set_) {
    const auto table_info = catalog_->GetTable(table_oid);
    BUSTUB_ENSURE(table_info != nullptr, "table in transaction write set does not exist");
    for (const auto rid : write_set) {
      const auto meta = table_info->table_->GetTupleMeta(rid);
      table_info->table_->UpdateTupleMeta(TupleMeta{commit_ts, meta.is_deleted_}, rid);
    }
  }

  txn->commit_ts_ = commit_ts;
  last_commit_ts_.store(commit_ts);

  txn->state_ = TransactionState::COMMITTED;
  running_txns_.UpdateCommitTs(commit_ts);
  running_txns_.RemoveTxn(txn->read_ts_);

  return true;
}

auto TransactionManager::CommitAt(Transaction *txn, timestamp_t commit_ts) -> bool {
  BUSTUB_TRACE_SCOPE("TransactionManager::CommitAt(txn {})", txn->GetTransactionIdHumanReadable());
  std::unique_lock<std::mutex> commit_lck(commit_mutex_);
  if (txn->state_ != TransactionState::RUNNING) {
    throw Exception("txn not in running state");
  }
  if (commit_ts <= txn->GetReadTs()) {
    commit_lck.unlock();
    Abort(txn);
    return false;
  }
  if (txn->GetIsolationLevel() == IsolationLevel::SERIALIZABLE) {
    if (!VerifyTxn(txn)) {
      commit_lck.unlock();
      Abort(txn);
      return false;
    }
  }
  if (log_manager_ != nullptr && enable_logging) {
    LogRecord record(txn->GetTransactionId(), INVALID_LSN, LogRecordType::COMMIT);
    const lsn_t commit_lsn = log_manager_->AppendLogRecord(&record);
    if (commit_lsn == INVALID_LSN || !log_manager_->WaitForReplicated(commit_lsn)) {
      commit_lck.unlock();
      Abort(txn);
      return false;
    }
  }
  std::unique_lock<std::shared_mutex> lck(txn_map_mutex_);
  for (const auto &[table_oid, write_set] : txn->write_set_) {
    const auto table_info = catalog_->GetTable(table_oid);
    BUSTUB_ENSURE(table_info != nullptr, "table in transaction write set does not exist");
    for (const auto rid : write_set) {
      const auto meta = table_info->table_->GetTupleMeta(rid);
      table_info->table_->UpdateTupleMeta(TupleMeta{commit_ts, meta.is_deleted_}, rid);
    }
  }
  txn->commit_ts_ = commit_ts;
  const auto previous = last_commit_ts_.load();
  if (commit_ts > previous) {
    last_commit_ts_.store(commit_ts);
  }
  txn->state_ = TransactionState::COMMITTED;
  running_txns_.UpdateCommitTs(commit_ts);
  running_txns_.RemoveTxn(txn->read_ts_);
  return true;
}

/**
 * Aborts a transaction
 * @param txn the transaction to abort, the txn will be managed by the txn manager so no need to delete it by yourself
 */
void TransactionManager::Abort(Transaction *txn) {
  BUSTUB_TRACE_SCOPE("TransactionManager::Abort(txn {})", txn->GetTransactionIdHumanReadable());
  if (txn->state_ != TransactionState::RUNNING && txn->state_ != TransactionState::TAINTED) {
    throw Exception("txn not in running / tainted state");
  }

  // Roll back every tuple whose current table-heap version belongs to this
  // transaction.  We intentionally keep this transaction's undo log linked
  // from the tuple: this is the simple abort strategy described by the course
  // write-up, and it lets older snapshots continue to reconstruct the same
  // history without requiring an atomic table/version-link update.
  for (const auto &[table_oid, write_set] : txn->GetWriteSets()) {
    const auto table_info = catalog_->GetTable(table_oid);
    BUSTUB_ENSURE(table_info != nullptr, "table in transaction write set does not exist");

    for (const auto rid : write_set) {
      auto [meta, tuple, undo_link] = GetTupleAndUndoLink(this, table_info->table_.get(), rid);
      if (meta.ts_ != txn->GetTransactionTempTs()) {
        continue;
      }

      if (undo_link.has_value() && undo_link->prev_txn_ == txn->GetTransactionId()) {
        const auto undo_log = txn->GetUndoLog(undo_link->prev_log_idx_);
        const std::vector<UndoLog> undo_logs{undo_log};
        const auto restored_tuple = ReconstructTuple(&table_info->schema_, tuple, meta, undo_logs);
        const TupleMeta restored_meta{undo_log.ts_, !restored_tuple.has_value()};
        if (restored_tuple.has_value()) {
          tuple = *restored_tuple;
        }
        const bool updated = table_info->table_->UpdateTupleInPlace(restored_meta, tuple, rid);
        BUSTUB_ENSURE(updated, "failed to restore tuple while aborting transaction");
      } else {
        // A tuple inserted by this transaction has no prior version.  Keep the
        // physical slot for RID/index stability, but make it an old deleted
        // marker.  Commit timestamps start at one, so timestamp zero is below
        // every valid committed version.
        table_info->table_->UpdateTupleMeta(TupleMeta{0, true}, rid);
      }
    }
  }

  std::unique_lock<std::shared_mutex> lck(txn_map_mutex_);
  txn->state_ = TransactionState::ABORTED;
  running_txns_.RemoveTxn(txn->read_ts_);

  // WAL：记录 ABORT，恢复时不会再回滚这个事务
  if (log_manager_ != nullptr && enable_logging) {
    LogRecord record(txn->GetTransactionId(), INVALID_LSN, LogRecordType::ABORT);
    log_manager_->AppendLogRecord(&record);
  }
}

/** @brief Stop-the-world garbage collection. Will be called only when all transactions are not accessing the table
 * heap. */
void TransactionManager::GarbageCollection() {
  BUSTUB_ENSURE(catalog_ != nullptr, "catalog must be initialized before garbage collection");

  // A transaction is still needed if one of its undo logs can be reached by a
  // reader at the current watermark.  For a particular tuple, the reader needs
  // every log newer than the watermark and the first log at or below it.  Logs
  // older than that first visible version can never be requested by a current
  // transaction.
  const auto watermark = running_txns_.GetWatermark();
  std::unordered_set<txn_id_t> reachable_txns;

  for (const auto &table_name : catalog_->GetTableNames()) {
    const auto table_info = catalog_->GetTable(table_name);
    if (table_info == nullptr || table_info->table_ == nullptr) {
      continue;
    }

    auto iter = table_info->table_->MakeEagerIterator();
    while (!iter.IsEnd()) {
      const auto [base_meta, _] = iter.GetTuple();
      if (base_meta.ts_ > watermark) {
        auto link = GetUndoLink(iter.GetRID());
        while (link.has_value() && link->IsValid()) {
          const auto undo_log = GetUndoLogOptional(*link);
          if (!undo_log.has_value()) {
            // The link may point below a previous GC watermark.  Such a link is
            // deliberately left dangling and must not make GC fail.
            break;
          }

          reachable_txns.insert(link->prev_txn_);
          if (undo_log->ts_ <= watermark) {
            break;
          }
          link = undo_log->prev_version_;
        }
      }
      ++iter;
    }
  }

  std::unique_lock<std::shared_mutex> lck(txn_map_mutex_);
  for (auto iter = txn_map_.begin(); iter != txn_map_.end();) {
    const auto state = iter->second->GetTransactionState();
    const bool active = state == TransactionState::RUNNING || state == TransactionState::TAINTED;
    if (!active && reachable_txns.find(iter->first) == reachable_txns.end()) {
      iter = txn_map_.erase(iter);
    } else {
      ++iter;
    }
  }
}

}  // namespace bustub
