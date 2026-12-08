//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_writer.h
//
// Identification: src/include/replication/wal_writer.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <condition_variable>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replication/wal_entry.h"

namespace bustub::replication {

class WalStorage;

/**
 * 组提交（group commit）：一个专用 IO 线程 + 队列。
 *
 * 调用方把"要落盘的记录"扔进队列，然后**阻塞在自己的任务上**；
 * IO 线程每次醒来把队列里所有任务合并成**一次 write + 一次 fsync**，
 * 再把这一批的等待者一起唤醒。
 *
 * 收益：
 *   - fsync 次数从"每条一次"降到"每一波一次"（并发越高，合并越多）；
 *   - 调用方不需要持有自己的锁等磁盘（fsync 发生在 IO 线程里）。
 *
 * 顺序保证：同一个 writer 内按入队顺序落盘；`RewindTo` 与写操作互斥，
 * 且会被排到当时队列里的任务之后执行。
 */
class WalWriter {
 public:
  explicit WalWriter(WalStorage *file);
  ~WalWriter();

  WalWriter(const WalWriter &) = delete;
  auto operator=(const WalWriter &) -> WalWriter & = delete;

  auto Start(std::string *error) -> bool;
  /**
   * 停止组提交线程：幂等（并发/重复调用安全），先拒绝新任务，再排空队列、join IO 线程。
   *
   * T05/C15-6 契约：`Submit` 与 `Stop` 的竞态已收口——"入队 + 停止判定"在同一把
   * mutex_ 下完成。旧实现里 Submit 入队后二次加锁等 done，Stop 在两步之间 join 掉
   * IO 线程 → 任务永远不会完成 → 调用方（Propose/Apply）永久阻塞。
   */
  void Stop();

  /** 提交一条记录，阻塞到它（及其之前的所有记录）落盘完成。 */
  auto Append(const WalEntry &entry, std::string *error) -> bool;

  /** 提交一批记录，阻塞到整批落盘完成；整批只付一次 fsync。 */
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool;

  /** 把文件截断到前 `records` 条记录（与写操作串行执行）。 */
  auto RewindTo(std::size_t records, std::string *error) -> bool;

  /** 清空并重写整份日志（安装快照）：先 Reset 文件，再一次性写入 entries。 */
  auto ResetAndAppend(const std::vector<WalEntry> &entries, std::string *error) -> bool;

  /**
   * 安装快照版：Reset 之前先把基准下标挪到 `base_index`，
   * 这样新段的第一条记录正好是 base_index+1（分段 WAL 的隐式下标依赖它）。
   */
  auto ResetAtBase(int base_index, const std::vector<WalEntry> &entries, std::string *error) -> bool;

  /** 回收 <= upto_index 的旧段（与写操作串行执行，不会和 append 抢文件）。 */
  auto TruncateStorage(int upto_index, std::string *error) -> bool;

  /** 实际 fsync 次数（性能指标）。 */
  auto FsyncCount() const -> std::uint64_t;

  /** 已经成功落盘的记录条数。 */
  auto RecordsAppended() const -> std::uint64_t { return appended_records_.load(); }

 private:
  struct Task {
    std::vector<WalEntry> entries;
    bool rewind{false};
    bool reset{false};
    bool truncate{false};
    int base_index{-1};
    int truncate_index{0};
    std::size_t rewind_records{0};
    bool done{false};
    bool ok{true};
    std::string error;
  };

  auto Submit(const std::shared_ptr<Task> &task) -> bool;
  void Loop();

  WalStorage *file_;
  std::thread thread_;
  /**
   * 任务队列 + 完成通知。所有 Submit 的"检查 stop_ → 入队"和 Loop 的"取批次 → 置 done"
   * 都在这把锁下，保证不会出现"Stop 之后入队、却没人消费"的丢任务（T05）。
   */
  std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable completion_cv_;
  std::deque<std::shared_ptr<Task>> queue_;
  /** 串行化 Stop()：并发 Stop 只有一个执行 join，其余直接返回（避免 double join）。 */
  std::mutex stop_latch_;
  std::mutex io_mutex_;  // 真正写文件（含 RewindTo）的互斥
  std::atomic<bool> stop_{false};
  std::atomic<bool> running_{false};
  std::atomic<std::uint64_t> appended_records_{0};
};

}  // namespace bustub::replication
