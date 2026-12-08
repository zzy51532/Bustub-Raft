//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_manager.h
//
// Identification: src/include/recovery/log_manager.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <condition_variable>  // NOLINT
#include <future>              // NOLINT
#include <mutex>               // NOLINT

#include "recovery/log_record.h"
#include "replication/replicated_log_port.h"
#include "storage/disk/disk_manager.h"

namespace bustub {

/**
 * LogManager maintains a separate thread that is awakened whenever the log buffer is full or whenever a timeout
 * happens. When the thread is awakened, the log buffer's content is written into the disk log file.
 */
class LogManager {
 public:
  explicit LogManager(DiskManager *disk_manager)
      : next_lsn_(0), persistent_lsn_(INVALID_LSN), flush_thread_(nullptr), disk_manager_(disk_manager) {
    log_buffer_ = new char[LOG_BUFFER_SIZE];
    flush_buffer_ = new char[LOG_BUFFER_SIZE];
  }

  ~LogManager() {
    delete[] log_buffer_;
    delete[] flush_buffer_;
    log_buffer_ = nullptr;
    flush_buffer_ = nullptr;
  }

  void RunFlushThread();
  void StopFlushThread();

  auto AppendLogRecord(LogRecord *log_record) -> lsn_t;

  /**
   * Attach a replicated log (Raft). Once attached, AppendLogRecord returns only
   * after a majority of replicas has stored the record, i.e. the returned LSN is
   * durable on a quorum rather than merely buffered locally.
   *
   * The LogManager does not own `wal`; the caller must keep it alive.
   *
   * P4b：参数是复制日志的生产端口 `ReplicatedLogPort`（不再是 legacy 的
   * `ReplicatedWal` 具体类型）：生产 target 因此不再链接 legacy 库；直接传
   * `ReplicatedWal *` 的旧调用点由 C++ 的派生→基类指针转换保持源码兼容。
   */
  void AttachReplicatedWal(replication::ReplicatedLogPort *wal) { replicated_wal_ = wal; }

  /** Largest LSN committed by the replicated log (falls back to persistent_lsn_ when no WAL is attached). */
  auto GetReplicatedCommittedLsn() -> lsn_t;

  /**
   * Block until LSN `lsn` has been committed by the replicated log.
   * Returns true immediately when no replicated log is attached (local-only mode).
   * Returns false on timeout, i.e. the record never reached a majority.
   */
  auto WaitForReplicated(lsn_t lsn, int timeout_ms = 5000) -> bool;

  /**
   * Force the flush thread to write all log records with LSN <= next_lsn_ - 1 to disk,
   * and block until they are durable. Used by CheckpointManager::BeginCheckpoint.
   */
  void ForceFlush();

  inline auto GetNextLSN() -> lsn_t { return next_lsn_; }
  inline auto GetPersistentLSN() -> lsn_t { return persistent_lsn_; }
  inline void SetPersistentLSN(lsn_t lsn) { persistent_lsn_ = lsn; }
  inline auto GetLogBuffer() -> char * { return log_buffer_; }

 private:
  // TODO(students): you may add your own member variables

  /** The atomic counter which records the next log sequence number. */
  std::atomic<lsn_t> next_lsn_;
  /** The log records before and including the persistent lsn have been written to disk. */
  std::atomic<lsn_t> persistent_lsn_;

  char *log_buffer_;
  char *flush_buffer_;

  // ---- 参考实现新增的成员 ----
  /** 日志缓冲（log_buffer_）的当前写偏移（字节），AppendLogRecord 追加的落点 */
  int offset_{0};
  /** 已追加进日志缓冲的最大 LSN；刷盘线程在锁内读取它，写盘后推进 persistent_lsn_ */
  lsn_t flush_lsn_{INVALID_LSN};
  /** 强制刷盘请求标志（检查点置位；仅在 latch_ 保护下读写，与刷盘线程的等待谓词联动） */
  bool force_flush_{false};
  // ----------------------------

  /** 可选的 Raft 复制层（生产端口，见 replicated_log_port.h）；非空时，日志记录必须获得多数派确认才算追加成功 */
  replication::ReplicatedLogPort *replicated_wal_{nullptr};

  std::mutex latch_;

  std::thread *flush_thread_ __attribute__((__unused__));

  std::condition_variable cv_;

  DiskManager *disk_manager_ __attribute__((__unused__));
};

}  // namespace bustub
