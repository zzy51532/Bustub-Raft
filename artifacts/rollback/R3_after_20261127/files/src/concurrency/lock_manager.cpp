//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// lock_manager.cpp
//
// Identification: src/concurrency/lock_manager.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "concurrency/lock_manager.h"

#include <shared_mutex>

#include "common/config.h"
#include "common/exception.h"
#include "concurrency/transaction.h"
#include "concurrency/transaction_manager.h"

namespace bustub {

namespace {

/**
 * fork 中没有 TransactionAbortException：把事务标记为 TAINTED（等价于课程原版置 ABORTED）。
 * 上层（执行器/驱动）随后会调用 TransactionManager::Abort 完成回滚并置 ABORTED。
 * 注意 SetTainted() 在状态非 RUNNING 时会 std::terminate()，因此必须先判状态。
 */
auto AbortTxn(Transaction *txn) -> void {
  if (txn != nullptr && txn->GetTransactionState() == TransactionState::RUNNING) {
    txn->SetTainted();
  }
}

}  // namespace

/**
 * Acquire a lock on table_oid_t in the given lock_mode.
 */
auto LockManager::LockTable(Transaction *txn, LockMode lock_mode, const table_oid_t &oid) -> bool {
  // ① 隔离级别约束（READ_UNCOMMITTED 下 S/IS/SIX 拒绝）
  if (!CanTxnTakeLock(txn, lock_mode)) {
    AbortTxn(txn);  // LOCK_SHARED_ON_READ_UNCOMMITTED
    return false;
  }

  // ② 取（或创建）该表的锁请求队列；map 锁只短暂持有
  std::shared_ptr<LockRequestQueue> queue;
  {
    std::scoped_lock map_lck(table_lock_map_latch_);
    auto iter = table_lock_map_.find(oid);
    if (iter == table_lock_map_.end()) {
      queue = std::make_shared<LockRequestQueue>();
      table_lock_map_[oid] = queue;
    } else {
      queue = iter->second;
    }
  }

  std::unique_lock<std::mutex> lck(queue->latch_);

  // ③ 事务已持有该表锁？
  const auto it = std::find_if(queue->request_queue_.begin(), queue->request_queue_.end(),[txn](const auto &request) {
                                 return request->txn_id_ == txn->GetTransactionId() && request->granted_;
                               });
  if (it != queue->request_queue_.end()) {
    if ((*it)->lock_mode_ == lock_mode) {
      return true;  // 已持有同模式锁
    }
    // 需要升级：先释放本函数持有的队列锁（std::mutex 不可重入），由 UpgradeLockTable 重新获取
    lck.unlock();
    return UpgradeLockTable(txn, lock_mode, oid);
  }

  // ④ 追加新请求并阻塞等待授予
  auto request = std::make_shared<LockRequest>(txn->GetTransactionId(), lock_mode, oid);
  queue->request_queue_.push_back(request);

  while (true) {
    // 事务已被中止（死锁检测置 TAINTED / 上层已 Abort）：清理并返回失败
    if (txn->GetTransactionState() != TransactionState::RUNNING) {
      queue->request_queue_.remove_if([txn](const auto &r) { return r->txn_id_ == txn->GetTransactionId(); });
      if (queue->upgrading_ == txn->GetTransactionId()) {
        queue->upgrading_ = INVALID_TXN_ID;
      }
      GrantNewLocksIfPossible(queue.get());
      return false;
    }
    GrantNewLocksIfPossible(queue.get());
    if (request->granted_) {
      return true;
    }
    // 请求被 UnlockAll 清出队列（如析构路径）→ 无法再获得
    if (std::find(queue->request_queue_.begin(), queue->request_queue_.end(), request) ==
        queue->request_queue_.end()) {
      return false;
    }
    queue->cv_.wait(lck);
  }
}

/**
 * Release the lock held on a table by the transaction.
 */
auto LockManager::UnlockTable(Transaction *txn, const table_oid_t &oid) -> bool {
  std::shared_ptr<LockRequestQueue> queue;
  {
    std::scoped_lock map_lck(table_lock_map_latch_);
    auto iter = table_lock_map_.find(oid);
    if (iter == table_lock_map_.end()) {
      AbortTxn(txn);  // ATTEMPTED_UNLOCK_BUT_NO_LOCK_HELD
      return false;
    }
    queue = iter->second;
  }

  // ① 事务必须持有该表锁
  {
    std::scoped_lock q_lck(queue->latch_);
    const auto it = std::find_if(queue->request_queue_.begin(), queue->request_queue_.end(),
                                 [txn](const auto &request) {
                                   return request->txn_id_ == txn->GetTransactionId() && request->granted_;
                                 });
    if (it == queue->request_queue_.end()) {
      AbortTxn(txn);  // ATTEMPTED_UNLOCK_BUT_NO_LOCK_HELD
      return false;
    }
  }

  // ② 事务在该表上不能还持有行锁（先快照所有行队列，再逐个检查，避免嵌套持锁）
  std::vector<std::shared_ptr<LockRequestQueue>> row_queues;
  {
    std::scoped_lock row_map_lck(row_lock_map_latch_);
    for (const auto &[rid, row_queue] : row_lock_map_) {
      row_queues.push_back(row_queue);
    }
  }
  for (const auto &row_queue : row_queues) {
    std::scoped_lock q_lck(row_queue->latch_);
    for (const auto &request : row_queue->request_queue_) {
      if (request->granted_ && request->txn_id_ == txn->GetTransactionId() && request->oid_ == oid) {
        AbortTxn(txn);  // TABLE_UNLOCKED_BEFORE_UNLOCKING_ROWS
        return false;
      }
    }
  }

  // ③ 移除表锁请求并授予后续等待者
  {
    std::scoped_lock q_lck(queue->latch_);
    const auto it = std::find_if(queue->request_queue_.begin(), queue->request_queue_.end(),
                                 [txn](const auto &request) {
                                   return request->txn_id_ == txn->GetTransactionId() && request->granted_;
                                 });
    if (it == queue->request_queue_.end()) {
      return false;  // 检查间隙该请求已被其它路径（如中止清理）移除
    }
    queue->request_queue_.erase(it);
    if (queue->upgrading_ == txn->GetTransactionId()) {
      queue->upgrading_ = INVALID_TXN_ID;
    }
    GrantNewLocksIfPossible(queue.get());
  }
  return true;
}

/**
 * Acquire a lock on rid in the given lock_mode.
 */
auto LockManager::LockRow(Transaction *txn, LockMode lock_mode, const table_oid_t &oid, const RID &rid) -> bool {
  // ① 行锁不支持意向锁
  if (lock_mode == LockMode::INTENTION_SHARED || lock_mode == LockMode::INTENTION_EXCLUSIVE ||
      lock_mode == LockMode::SHARED_INTENTION_EXCLUSIVE) {
    AbortTxn(txn);  // ATTEMPTED_INTENTION_LOCK_ON_ROW
    return false;
  }
  // ② 隔离级别约束
  if (!CanTxnTakeLock(txn, lock_mode)) {
    AbortTxn(txn);  // LOCK_SHARED_ON_READ_UNCOMMITTED
    return false;
  }
  // ③ 多粒度：行加锁前必须持有合适的表锁
  if (!CheckAppropriateLockOnTable(txn, oid, lock_mode)) {
    AbortTxn(txn);  // TABLE_LOCK_NOT_PRESENT
    return false;
  }

  // ④ 取（或创建）该行的锁请求队列
  std::shared_ptr<LockRequestQueue> queue;
  {
    std::scoped_lock map_lck(row_lock_map_latch_);
    auto iter = row_lock_map_.find(rid);
    if (iter == row_lock_map_.end()) {
      queue = std::make_shared<LockRequestQueue>();
      row_lock_map_[rid] = queue;
    } else {
      queue = iter->second;
    }
  }

  std::unique_lock<std::mutex> lck(queue->latch_);

  // ⑤ 事务已持有该行锁？
  const auto it = std::find_if(queue->request_queue_.begin(), queue->request_queue_.end(),
                               [txn](const auto &request) {
                                 return request->txn_id_ == txn->GetTransactionId() && request->granted_;
                               });
  if (it != queue->request_queue_.end()) {
    if ((*it)->lock_mode_ == lock_mode) {
      return true;
    }
    // 需要升级：先释放本函数持有的队列锁（std::mutex 不可重入），由 UpgradeLockRow 重新获取
    lck.unlock();
    return UpgradeLockRow(txn, lock_mode, oid, rid);
  }

  // ⑥ 追加新请求并阻塞等待授予
  auto request = std::make_shared<LockRequest>(txn->GetTransactionId(), lock_mode, oid, rid);
  queue->request_queue_.push_back(request);

  while (true) {
    if (txn->GetTransactionState() != TransactionState::RUNNING) {
      queue->request_queue_.remove_if([txn](const auto &r) { return r->txn_id_ == txn->GetTransactionId(); });
      if (queue->upgrading_ == txn->GetTransactionId()) {
        queue->upgrading_ = INVALID_TXN_ID;
      }
      GrantNewLocksIfPossible(queue.get());
      return false;
    }
    GrantNewLocksIfPossible(queue.get());
    if (request->granted_) {
      return true;
    }
    if (std::find(queue->request_queue_.begin(), queue->request_queue_.end(), request) ==
        queue->request_queue_.end()) {
      return false;  // 请求被 UnlockAll 清出队列
    }
    queue->cv_.wait(lck);
  }
}

/**
 * Release the lock held on a row by the transaction.
 */
auto LockManager::UnlockRow(Transaction *txn, const table_oid_t &oid, const RID &rid, bool force) -> bool {
  std::shared_ptr<LockRequestQueue> queue;
  {
    std::scoped_lock map_lck(row_lock_map_latch_);
    auto iter = row_lock_map_.find(rid);
    if (iter == row_lock_map_.end()) {
      if (!force) {
        AbortTxn(txn);  // ATTEMPTED_UNLOCK_BUT_NO_LOCK_HELD
      }
      return false;
    }
    queue = iter->second;
  }

  std::unique_lock<std::mutex> lck(queue->latch_);

  const auto it = std::find_if(queue->request_queue_.begin(), queue->request_queue_.end(),
                               [txn](const auto &request) {
                                 return request->txn_id_ == txn->GetTransactionId() && request->granted_;
                               });
  if (it == queue->request_queue_.end()) {
    if (!force) {
      AbortTxn(txn);  // ATTEMPTED_UNLOCK_BUT_NO_LOCK_HELD
      return false;
    }
    return true;  // force：无可释放的锁也视为成功
  }

  queue->request_queue_.erase(it);
  if (queue->upgrading_ == txn->GetTransactionId()) {
    queue->upgrading_ = INVALID_TXN_ID;
  }
  GrantNewLocksIfPossible(queue.get());
  return true;
}

void LockManager::UnlockAll() {
  // 快照所有队列（表锁 + 行锁）
  std::vector<std::shared_ptr<LockRequestQueue>> queues;
  {
    std::scoped_lock map_lck(table_lock_map_latch_);
    for (const auto &[oid, queue] : table_lock_map_) {
      queues.push_back(queue);
    }
    table_lock_map_.clear();
  }
  {
    std::scoped_lock map_lck(row_lock_map_latch_);
    for (const auto &[rid, queue] : row_lock_map_) {
      queues.push_back(queue);
    }
    row_lock_map_.clear();
  }

  // 清空每个队列的请求并复位升级位
  for (const auto &queue : queues) {
    std::scoped_lock q_lck(queue->latch_);
    queue->request_queue_.clear();
    queue->upgrading_ = INVALID_TXN_ID;
  }
  // 唤醒所有等待线程：它们会发现自己的请求已被清出队列而退出等待
  for (const auto &queue : queues) {
    queue->cv_.notify_all();
  }
}

/**
 * Adds an edge from t1 -> t2 from waits for graph.
 */
void LockManager::AddEdge(txn_id_t t1, txn_id_t t2) {
  std::scoped_lock lck(waits_for_latch_);
  auto &edges = waits_for_[t1];
  if (std::find(edges.begin(), edges.end(), t2) == edges.end()) {
    edges.push_back(t2);
  }
}

/**
 * Removes an edge from t1 -> t2 from waits for graph.
 */
void LockManager::RemoveEdge(txn_id_t t1, txn_id_t t2) {
  std::scoped_lock lck(waits_for_latch_);
  const auto iter = waits_for_.find(t1);
  if (iter == waits_for_.end()) {
    return;
  }
  auto &edges = iter->second;
  edges.erase(std::remove(edges.begin(), edges.end(), t2), edges.end());
  if (edges.empty()) {
    waits_for_.erase(iter);
  }
}

/**
 * Checks if the graph has a cycle, returning the newest transaction ID in the cycle if so.
 */
auto LockManager::HasCycle(txn_id_t *txn_id) -> bool {
  std::scoped_lock lck(waits_for_latch_);
  *txn_id = INVALID_TXN_ID;
  std::vector<txn_id_t> path;
  std::unordered_set<txn_id_t> on_path;
  std::unordered_set<txn_id_t> visited;
  for (const auto &[node, edges] : waits_for_) {
    if (FindCycle(node, path, on_path, visited, txn_id)) {
      return true;
    }
  }
  return false;
}

/**
 * @return all edges in current waits_for graph
 */
auto LockManager::GetEdgeList() -> std::vector<std::pair<txn_id_t, txn_id_t>> {
  std::scoped_lock lck(waits_for_latch_);
  std::vector<std::pair<txn_id_t, txn_id_t>> edges;
  for (const auto &[from, tos] : waits_for_) {
    for (const auto &to : tos) {
      edges.emplace_back(from, to);
    }
  }
  return edges;
}

/**
 * Runs cycle detection in the background.
 */
void LockManager::RunCycleDetection() {
  while (enable_cycle_detection_) {
    std::this_thread::sleep_for(cycle_detection_interval);
    {
      // ---- 1. 清空旧图 ----
      {
        std::scoped_lock lck(waits_for_latch_);
        waits_for_.clear();
      }

      // ---- 2. 从锁队列重建 waits-for 图 ----
      std::vector<std::shared_ptr<LockRequestQueue>> queues;
      {
        std::scoped_lock map_lck(table_lock_map_latch_);
        for (const auto &[oid, queue] : table_lock_map_) {
          queues.push_back(queue);
        }
      }
      {
        std::scoped_lock map_lck(row_lock_map_latch_);
        for (const auto &[rid, queue] : row_lock_map_) {
          queues.push_back(queue);
        }
      }
      for (const auto &queue : queues) {
        std::scoped_lock q_lck(queue->latch_);
        for (const auto &waiter : queue->request_queue_) {
          if (waiter->granted_) {
            continue;
          }
          // 等待者 -> 所有已授予请求的持有者
          for (const auto &holder : queue->request_queue_) {
            if (holder->granted_ && holder->txn_id_ != waiter->txn_id_) {
              AddEdge(waiter->txn_id_, holder->txn_id_);
            }
          }
        }
      }

      // ---- 3. 反复检测并打破环：每次中止环中最新事务 ----
      txn_id_t abort_txn_id = INVALID_TXN_ID;
      while (HasCycle(&abort_txn_id)) {
        if (txn_manager_ != nullptr) {
          std::shared_ptr<Transaction> victim;
          {
            std::shared_lock<std::shared_mutex> lck(txn_manager_->txn_map_mutex_);
            const auto iter = txn_manager_->txn_map_.find(abort_txn_id);
            if (iter != txn_manager_->txn_map_.end()) {
              victim = iter->second;
            }
          }
          if (victim != nullptr) {
            if (victim->GetTransactionState() == TransactionState::RUNNING) {
              victim->SetTainted();
            }
            try {
              txn_manager_->Abort(victim.get());  // 回滚写集并置 ABORTED
            } catch (const Exception &) {
              // 与提交/其它中止路径竞态时忽略（状态已非 RUNNING/TAINTED）
            }
          }
        }

        // 删除该事务在等待图中的所有入边与出边
        {
          std::scoped_lock lck(waits_for_latch_);
          waits_for_.erase(abort_txn_id);
          for (auto &[from, tos] : waits_for_) {
            tos.erase(std::remove(tos.begin(), tos.end(), abort_txn_id), tos.end());
          }
        }

        // 清理受害事务残留的锁请求（防止其已授予的锁永久阻塞他人），并授予后续等待者
        const auto release_txn_locks = [this](txn_id_t txn_id) {
          std::vector<std::shared_ptr<LockRequestQueue>> all_queues;
          {
            std::scoped_lock map_lck(table_lock_map_latch_);
            for (const auto &[oid, queue] : table_lock_map_) {
              all_queues.push_back(queue);
            }
          }
          {
            std::scoped_lock map_lck(row_lock_map_latch_);
            for (const auto &[rid, queue] : row_lock_map_) {
              all_queues.push_back(queue);
            }
          }
          for (const auto &queue : all_queues) {
            std::scoped_lock q_lck(queue->latch_);
            bool removed = false;
            queue->request_queue_.remove_if([&](const auto &r) {
              if (r->txn_id_ == txn_id) {
                removed = true;
                return true;
              }
              return false;
            });
            if (queue->upgrading_ == txn_id) {
              queue->upgrading_ = INVALID_TXN_ID;
              removed = true;
            }
            if (removed) {
              GrantNewLocksIfPossible(queue.get());
            }
          }
        };
        release_txn_locks(abort_txn_id);
      }
    }
  }
}

/**
 * AreLocksCompatible - 标准 5 模式相容矩阵。
 */
auto LockManager::AreLocksCompatible(LockMode l1, LockMode l2) -> bool {
  if (l1 == LockMode::EXCLUSIVE || l2 == LockMode::EXCLUSIVE) {
    return false;
  }
  if ((l1 == LockMode::SHARED && l2 == LockMode::INTENTION_EXCLUSIVE) ||
      (l1 == LockMode::INTENTION_EXCLUSIVE && l2 == LockMode::SHARED)) {
    return false;
  }
  if ((l1 == LockMode::SHARED && l2 == LockMode::SHARED_INTENTION_EXCLUSIVE) ||
      (l1 == LockMode::SHARED_INTENTION_EXCLUSIVE && l2 == LockMode::SHARED)) {
    return false;
  }
  if ((l1 == LockMode::INTENTION_EXCLUSIVE && l2 == LockMode::SHARED_INTENTION_EXCLUSIVE) ||
      (l1 == LockMode::SHARED_INTENTION_EXCLUSIVE && l2 == LockMode::INTENTION_EXCLUSIVE)) {
    return false;
  }
  if (l1 == LockMode::SHARED_INTENTION_EXCLUSIVE && l2 == LockMode::SHARED_INTENTION_EXCLUSIVE) {
    return false;
  }
  return true;
}

/**
 * CanLockUpgrade - 只允许四种升级方向。
 */
auto LockManager::CanLockUpgrade(LockMode curr_lock_mode, LockMode requested_lock_mode) -> bool {
  switch (curr_lock_mode) {
    case LockMode::INTENTION_SHARED:
      return requested_lock_mode == LockMode::SHARED || requested_lock_mode == LockMode::EXCLUSIVE ||
             requested_lock_mode == LockMode::INTENTION_EXCLUSIVE ||
             requested_lock_mode == LockMode::SHARED_INTENTION_EXCLUSIVE;
    case LockMode::SHARED:
      return requested_lock_mode == LockMode::EXCLUSIVE ||
             requested_lock_mode == LockMode::SHARED_INTENTION_EXCLUSIVE;
    case LockMode::INTENTION_EXCLUSIVE:
      return requested_lock_mode == LockMode::EXCLUSIVE ||
             requested_lock_mode == LockMode::SHARED_INTENTION_EXCLUSIVE;
    case LockMode::SHARED_INTENTION_EXCLUSIVE:
      return requested_lock_mode == LockMode::EXCLUSIVE;
    case LockMode::EXCLUSIVE:
      return false;
  }
  return false;
}

/**
 * CanTxnTakeLock - 隔离级别约束。
 */
auto LockManager::CanTxnTakeLock(Transaction *txn, LockMode lock_mode) -> bool {
  // fork 无 GROWING/SHRINKING 状态，仅按隔离级别判断；
  // READ_UNCOMMITTED 下 S/IS/SIX 一律拒绝（课程原版抛 LOCK_SHARED_ON_READ_UNCOMMITTED）。
  if (txn->GetIsolationLevel() == IsolationLevel::READ_UNCOMMITTED) {
    return lock_mode == LockMode::EXCLUSIVE || lock_mode == LockMode::INTENTION_EXCLUSIVE;
  }
  // SNAPSHOT_ISOLATION / SERIALIZABLE：全部模式允许
  return true;
}

/**
 * GrantNewLocksIfPossible - FIFO 授予。
 */
void LockManager::GrantNewLocksIfPossible(LockRequestQueue *lock_request_queue) {
  // 调用方必须已持有 lock_request_queue->latch_
  bool blocked = false;  // FIFO：一旦有请求被阻塞，其后所有请求都必须等待
  for (auto &request : lock_request_queue->request_queue_) {
    if (blocked || request->granted_) {
      continue;
    }
    // 与所有已授予请求逐一比较兼容性
    bool compatible = true;
    for (const auto &other : lock_request_queue->request_queue_) {
      if (other->granted_ && !AreLocksCompatible(request->lock_mode_, other->lock_mode_)) {
        compatible = false;
        break;
      }
    }
    if (compatible) {
      request->granted_ = true;
    } else {
      blocked = true;
    }
  }
  lock_request_queue->cv_.notify_all();
}

/**
 * CheckAppropriateLockOnTable - 多粒度锁检查。
 */
auto LockManager::CheckAppropriateLockOnTable(Transaction *txn, const table_oid_t &oid, LockMode row_lock_mode)
    -> bool {
  std::shared_ptr<LockRequestQueue> queue;
  {
    std::scoped_lock map_lck(table_lock_map_latch_);
    auto iter = table_lock_map_.find(oid);
    if (iter == table_lock_map_.end()) {
      return false;  // 该表连锁队列都没有，必然未持有表锁
    }
    queue = iter->second;
  }

  std::scoped_lock q_lck(queue->latch_);
  bool has_x = false, has_ix = false, has_six = false, has_s = false, has_is = false;
  for (const auto &request : queue->request_queue_) {
    if (!request->granted_ || request->txn_id_ != txn->GetTransactionId()) {
      continue;
    }
    switch (request->lock_mode_) {
      case LockMode::EXCLUSIVE:
        has_x = true;
        break;
      case LockMode::INTENTION_EXCLUSIVE:
        has_ix = true;
        break;
      case LockMode::SHARED_INTENTION_EXCLUSIVE:
        has_six = true;
        break;
      case LockMode::SHARED:
        has_s = true;
        break;
      case LockMode::INTENTION_SHARED:
        has_is = true;
        break;
    }
  }

  if (row_lock_mode == LockMode::EXCLUSIVE) {
    // 行 X：表级须持有 X / IX / SIX
    return has_x || has_ix || has_six;
  }
  // 行 S：表级须持有 S / IS / SIX
  return has_s || has_is || has_six;
}

/**
 * UpgradeLockTable - 表锁升级。
 */
auto LockManager::UpgradeLockTable(Transaction *txn, LockMode lock_mode, const table_oid_t &oid) -> bool {
  std::shared_ptr<LockRequestQueue> queue;
  {
    std::scoped_lock map_lck(table_lock_map_latch_);
    auto iter = table_lock_map_.find(oid);
    BUSTUB_ENSURE(iter != table_lock_map_.end(), "upgrade on a table with no lock request queue");
    queue = iter->second;
  }

  std::unique_lock<std::mutex> lck(queue->latch_);

  // ① 找出事务当前持有的已授予请求（LockTable 已确认存在）
  auto it = std::find_if(queue->request_queue_.begin(), queue->request_queue_.end(),
                         [txn](const auto &request) {
                           return request->txn_id_ == txn->GetTransactionId() && request->granted_;
                         });
  if (it == queue->request_queue_.end()) {
    return false;  // 防御：不持有锁却进入升级路径
  }
  const auto curr_lock_mode = (*it)->lock_mode_;

  // ② 升级合法性检查（INCOMPATIBLE_UPGRADE）
  if (!CanLockUpgrade(curr_lock_mode, lock_mode)) {
    AbortTxn(txn);
    return false;
  }
  // ③ 同一资源同一时刻只允许一个事务升级（UPGRADE_CONFLICT）
  if (queue->upgrading_ != INVALID_TXN_ID) {
    AbortTxn(txn);
    return false;
  }
  queue->upgrading_ = txn->GetTransactionId();

  // ④ 丢弃旧锁请求，新请求放队首获得升级优先权
  queue->request_queue_.erase(it);
  auto new_request = std::make_shared<LockRequest>(txn->GetTransactionId(), lock_mode, oid);
  queue->request_queue_.push_front(new_request);

  // ⑤ 等待新锁授予（阻塞式）
  while (true) {
    if (txn->GetTransactionState() != TransactionState::RUNNING) {
      // 事务被死锁检测/执行器中止：清理该事务在本队列的所有请求并让出升级位
      queue->request_queue_.remove_if([txn](const auto &r) { return r->txn_id_ == txn->GetTransactionId(); });
      queue->upgrading_ = INVALID_TXN_ID;
      GrantNewLocksIfPossible(queue.get());
      return false;
    }
    GrantNewLocksIfPossible(queue.get());
    if (new_request->granted_) {
      queue->upgrading_ = INVALID_TXN_ID;
      return true;
    }
    queue->cv_.wait(lck);
  }
}

/**
 * UpgradeLockRow - 行锁升级。
 */
auto LockManager::UpgradeLockRow(Transaction *txn, LockMode lock_mode, const table_oid_t &oid, const RID &rid)
    -> bool {
  std::shared_ptr<LockRequestQueue> queue;
  {
    std::scoped_lock map_lck(row_lock_map_latch_);
    auto iter = row_lock_map_.find(rid);
    BUSTUB_ENSURE(iter != row_lock_map_.end(), "upgrade on a row with no lock request queue");
    queue = iter->second;
  }

  std::unique_lock<std::mutex> lck(queue->latch_);

  auto it = std::find_if(queue->request_queue_.begin(), queue->request_queue_.end(),
                         [txn](const auto &request) {
                           return request->txn_id_ == txn->GetTransactionId() && request->granted_;
                         });
  if (it == queue->request_queue_.end()) {
    return false;  // 防御：不持有锁却进入升级路径
  }
  const auto curr_lock_mode = (*it)->lock_mode_;

  if (!CanLockUpgrade(curr_lock_mode, lock_mode)) {
    AbortTxn(txn);  // INCOMPATIBLE_UPGRADE
    return false;
  }
  if (queue->upgrading_ != INVALID_TXN_ID) {
    AbortTxn(txn);  // UPGRADE_CONFLICT
    return false;
  }
  queue->upgrading_ = txn->GetTransactionId();

  queue->request_queue_.erase(it);
  auto new_request = std::make_shared<LockRequest>(txn->GetTransactionId(), lock_mode, oid, rid);
  queue->request_queue_.push_front(new_request);

  while (true) {
    if (txn->GetTransactionState() != TransactionState::RUNNING) {
      queue->request_queue_.remove_if([txn](const auto &r) { return r->txn_id_ == txn->GetTransactionId(); });
      queue->upgrading_ = INVALID_TXN_ID;
      GrantNewLocksIfPossible(queue.get());
      return false;
    }
    GrantNewLocksIfPossible(queue.get());
    if (new_request->granted_) {
      queue->upgrading_ = INVALID_TXN_ID;
      return true;
    }
    queue->cv_.wait(lck);
  }
}

/**
 * FindCycle - DFS 环检测。
 */
auto LockManager::FindCycle(txn_id_t source_txn, std::vector<txn_id_t> &path, std::unordered_set<txn_id_t> &on_path,
                            std::unordered_set<txn_id_t> &visited, txn_id_t *abort_txn_id) -> bool {
  if (on_path.count(source_txn) > 0) {
    // 发现回边：path 中从 source_txn 首次出现到末尾构成一个环
    const auto cycle_start = std::find(path.begin(), path.end(), source_txn);
    for (auto iter = cycle_start; iter != path.end(); ++iter) {
      *abort_txn_id = std::max(*abort_txn_id, *iter);  // 环中最新（txn_id 最大）的事务
    }
    return true;
  }
  if (visited.count(source_txn) > 0) {
    return false;  // 该子树已完整探索且无环
  }

  visited.insert(source_txn);
  on_path.insert(source_txn);
  path.push_back(source_txn);

  const auto iter = waits_for_.find(source_txn);
  if (iter != waits_for_.end()) {
    for (const auto &next : iter->second) {
      if (FindCycle(next, path, on_path, visited, abort_txn_id)) {
        return true;
      }
    }
  }

  path.pop_back();
  on_path.erase(source_txn);
  return false;
}

}  // namespace bustub
