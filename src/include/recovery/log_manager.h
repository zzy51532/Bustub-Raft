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
#include <atomic>              // NOLINT
#include <condition_variable>  // NOLINT
#include <future>              // NOLINT
#include <mutex>               // NOLINT

#include "recovery/log_record.h"
// P2-4：`ReplicatedLogPort` 是 P4b 为"legacy 进程内 Raft harness 与生产 LogManager 解耦"
// 引入的桥接端口。它只在 legacy 构建（BUSTUB_ENABLE_LEGACY_REPLICATION=ON）里需要；
// 默认生产构建（OFF）整体编译掉，生产 target 连该头文件都不 include。
#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
#include "replication/replicated_log_port.h"
#endif

#include "storage/disk/disk_manager.h"

namespace bustub {

/**
 * LogManager maintains a separate thread that is awakened whenever the log buffer is full or whenever a timeout
 * happens. When the thread is awakened, the log buffer's content is written into the disk log file.
 */
class LogManager {
 public:
  /** 构造时分配日志缓冲、清空 LSN 状态；刷盘线程需 RunFlushThread() 显式启动。 */
  explicit LogManager(DiskManager *disk_manager)
      : next_lsn_(0), persistent_lsn_(INVALID_LSN), flush_thread_(nullptr), disk_manager_(disk_manager) {
    log_buffer_ = new char[LOG_BUFFER_SIZE];
    flush_buffer_ = new char[LOG_BUFFER_SIZE];
  }

  /** 释放两块日志缓冲；不 join 刷盘线程，须先 StopFlushThread()。 */
  ~LogManager() {
    delete[] log_buffer_;
    delete[] flush_buffer_;
    log_buffer_ = nullptr;
    flush_buffer_ = nullptr;
  }

  /** 启动唯一刷盘线程：日志写盘全由它串行完成，须对应一次 StopFlushThread。 */
  void RunFlushThread();
  /** 停机并 join 刷盘线程：先让它写完缓冲残量再退出，返回后不再刷盘。 */
  void StopFlushThread();

  /** 先分配 LSN 再写入日志缓冲；接复制层时多数派未存下则返回 INVALID_LSN。 */
  auto AppendLogRecord(LogRecord *log_record) -> lsn_t;

  /**
   * P2-4：legacy harness 的**测试后门**。只有 `BUSTUB_ENABLE_LEGACY_REPLICATION=ON`（legacy
   * job）才编译该接口；默认生产构建（OFF）连这个符号都不存在 —— 生产 target 因此没有任何
   * legacy 依赖，也没有可被误用的运行期 attach 入口。
   *
   * **TEST HOOK**：仅 legacy 回归测试（`test/recovery/log_replication_test.cpp` 等）使用，
   * 生产代码 0 个调用点。契约：
   *   1) 必须在**产生并发 `AppendLogRecord` 之前**调用（通常 `BusTubInstance` 构造后立刻
   *      attach），之后运行期不再改变；`replicated_wal_` 用 `std::atomic` 承载，
   *      store(release) / load(acquire) 只消除"测试线程 attach vs 复制线程读取"的理论
   *      data race，**不承诺运行期热替换**；
   *   2) 重复 attach 视为契约违反（Debug 构建断言失败）；
   *   3) `LogManager` 不拥有 `wal`，调用方必须保证其生命周期覆盖整个使用期。
   *
   * 语义：attach 后 `AppendLogRecord` 只有在多数派副本存下记录后才返回 LSN。
   */
#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
  /** 仅 legacy 构建的测试后门：attach 复制端口，须在并发追加前调用且只调一次。 */
  void AttachReplicatedWal(replication::ReplicatedLogPort *wal);
#endif

  /**
   * Largest LSN committed by the replicated log.
   *
   * P2-4：默认生产构建（legacy OFF）没有复制层，恒返回本地 `persistent_lsn_`；legacy 构建
   * attach 后返回复制层已提交 LSN。
   */
  auto GetReplicatedCommittedLsn() -> lsn_t;

  /**
   * Block until LSN `lsn` has been committed by the replicated log.
   *
   * P2-4：默认生产构建（legacy OFF）恒立即返回 true（本地单机模式，无复制承诺）——这是
   * `TransactionManager` commit 路径的既有语义；legacy 构建 attach 后才真正等待多数派。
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

#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
  /**
   * 可选的 legacy 复制层（桥接端口，见 replicated_log_port.h）；非空时日志记录必须获得
   * 多数派确认才算追加成功。P2-4：整个成员只在 legacy 构建存在，默认生产构建没有该字段。
   * 原子化只服务测试后门的 attach/load 时序，见 AttachReplicatedWal 的契约注释。
   */
  std::atomic<replication::ReplicatedLogPort *> replicated_wal_{nullptr};
#endif

  std::mutex latch_;

  std::thread *flush_thread_ __attribute__((__unused__));

  std::condition_variable cv_;

  DiskManager *disk_manager_ __attribute__((__unused__));
};

}  // namespace bustub
