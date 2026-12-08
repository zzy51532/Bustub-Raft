//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_manager.cpp
//
// Identification: src/recovery/log_manager.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <cassert>
#include <chrono>   // std::chrono
#include <cstring>  // memcpy
#include <string>   // std::string
#include <thread>   // std::thread

#include "recovery/log_manager.h"
// P4b/P2-4：生产侧只依赖复制层的最小端口（ReplicatedLogPort），不再 include legacy 的
// replicated_wal.h —— 这样 `bustub`（生产 target）不链接 legacy 进程内 Raft harness。
// P2-4 起该端口 include 也只在 legacy 构建（BUSTUB_ENABLE_LEGACY_REPLICATION=ON）可见：
// 默认生产构建（OFF）连端口头都不需要，生产 target 与 legacy 源码/符号彻底解耦。

namespace bustub {

/*
 * set enable_logging = true
 * Start a separate thread to execute flush to disk operation periodically
 * The flush can be triggered when timeout or the log buffer is full or buffer
 * pool manager wants to force flush (it only happens when the flushed page has
 * a larger LSN than persistent LSN)
 *
 * This thread runs forever until system shutdown/StopFlushThread
 */
void LogManager::RunFlushThread() {
  // 开启日志（全局标志；调用方以 enable_logging 判断日志模块是否在运行）
  enable_logging = true;

  // 启动独立的刷盘线程：日志文件的写入全部由该线程串行完成（单一写者），
  // 保证日志记录按 LSN 顺序落盘。
  flush_thread_ = new std::thread([this]() {
    while (enable_logging) {
      std::unique_lock<std::mutex> lck(latch_);
      // 唤醒条件（满足其一即执行一轮刷盘）：
      //   ① 日志缓冲已满（offset_ 达到 LOG_BUFFER_SIZE）；
      //   ② 有人请求强制刷盘（检查点调用 ForceFlush 时置位 force_flush_）；
      //   ③ 系统停机（StopFlushThread 置 enable_logging = false；退出前顺带把剩余日志刷完）。
      cv_.wait_for(lck, log_timeout, [this]() { return offset_ >= LOG_BUFFER_SIZE || force_flush_ || !enable_logging; });

      // 本次强制刷盘请求已被服务
      force_flush_ = false;

      // 交换日志缓冲与刷盘缓冲：刷盘期间 AppendLogRecord 继续写入 log_buffer_
      std::swap(log_buffer_, flush_buffer_);
      // 待写盘字节数 = 交换前已追加的数据量
      const int flush_size = offset_;
      offset_ = 0;
      // 在锁内读取本次刷盘覆盖到的最大 LSN（与换出的缓冲内容一致）
      const lsn_t flushed_lsn = flush_lsn_;

      // 释放锁后再写盘，避免磁盘 I/O 阻塞日志追加
      lck.unlock();
      if (flush_size > 0) {
        disk_manager_->WriteLog(flush_buffer_, flush_size);
      }
      // 只有真正写完才推进持久化 LSN（WAL 语义：persistent_lsn_ 表示磁盘上已确认的最大 LSN）
      persistent_lsn_ = flushed_lsn;
    }
  });
}

/*
 * Stop and join the flush thread, set enable_logging = false
 */
void LogManager::StopFlushThread() {
  // 置停机标志并唤醒刷盘线程：
  // 线程被唤醒后（谓词 !enable_logging 为真）还会再执行一轮刷盘，
  // 把日志缓冲中剩余的记录写完，然后 while (enable_logging) 退出。
  enable_logging = false;
  cv_.notify_all();

  // 等待刷盘线程结束并回收资源
  if (flush_thread_ != nullptr) {
    if (flush_thread_->joinable()) {
      flush_thread_->join();
    }
    delete flush_thread_;
    flush_thread_ = nullptr;
  }
}

#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
/*
 * P2-4：legacy harness 测试后门（只有 legacy 构建才编译；默认生产构建连符号都不存在）。
 *
 * 契约见 log_manager.h 的声明注释：必须在并发 AppendLogRecord 之前调用、运行期不热替换；
 * 原子 store(release) 与读侧 load(acquire) 配对，消除"测试线程 attach vs 复制线程读取"的
 * 理论 data race；Debug 构建断言重复 attach / 运行期中途 attach 视为契约违反。
 */
void LogManager::AttachReplicatedWal(replication::ReplicatedLogPort *wal) {
  assert(replicated_wal_.load(std::memory_order_acquire) == nullptr);
  replicated_wal_.store(wal, std::memory_order_release);
}
#endif

/*
 * append a log record into log buffer
 * you MUST set the log record's lsn within this method
 * @return: lsn that is assigned to this log record
 *
 * 接上 Raft 复制层后（AttachReplicatedWal），本方法只有在**多数派副本**
 * 都存下这条记录后才返回；否则返回 INVALID_LSN，表示"本地已缓冲、但尚未
 * 获得可承诺的持久性"。这就是"WAL 记录 = 复制日志条目"的接线点。
 */
auto LogManager::AppendLogRecord(LogRecord *log_record) -> lsn_t {
#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
  // legacy 构建才需要把序列化后的记录字节交给复制层；OFF 构建省掉这次额外拷贝。
  std::string payload;
#endif
  lsn_t lsn = INVALID_LSN;
  {
    // 整个追加过程在 latch_ 保护下完成：缓冲偏移、LSN 分配、flush_lsn_ 三者保持一致
    std::scoped_lock latch(latch_);

    const int start_offset = offset_;

    // 1. 分配 LSN（WAL 语义：LSN 分配顺序即落盘顺序）
    log_record->lsn_ = next_lsn_++;

    // 2. 序列化固定头部（size_ | lsn_ | txn_id_ | prev_lsn_ | log_record_type_，共 24 字节）。
    //    注意：log_record.h 的 HEADER_SIZE 已从 20 改为 24（txn_id_t 为 int64_t，
    //    五个头部字段在内存中连续占用 24 字节；构造器用 HEADER_SIZE 计算 size_）。
    memcpy(log_buffer_ + offset_, log_record, LogRecord::HEADER_SIZE);
    int pos = offset_ + LogRecord::HEADER_SIZE;

    // 3. 按类型序列化变长负载（布局见 log_record.h 头注释，字节数必须与构造器计算的 size_ 一致）
    switch (log_record->log_record_type_) {
      case LogRecordType::INSERT: {
        // | tuple_rid | tuple_size(int32) | tuple_data |
        memcpy(log_buffer_ + pos, &log_record->insert_rid_, sizeof(RID));
        pos += sizeof(RID);
        log_record->insert_tuple_.SerializeTo(log_buffer_ + pos);
        break;
      }
      case LogRecordType::MARKDELETE:
      case LogRecordType::APPLYDELETE:
      case LogRecordType::ROLLBACKDELETE: {
        // | tuple_rid | tuple_size(int32) | tuple_data |（delete_tuple_ 供 UNDO 回滚使用）
        memcpy(log_buffer_ + pos, &log_record->delete_rid_, sizeof(RID));
        pos += sizeof(RID);
        log_record->delete_tuple_.SerializeTo(log_buffer_ + pos);
        break;
      }
      case LogRecordType::UPDATE: {
        // | tuple_rid | old_tuple_size | old_tuple_data | new_tuple_size | new_tuple_data |
        memcpy(log_buffer_ + pos, &log_record->update_rid_, sizeof(RID));
        pos += sizeof(RID);
        log_record->old_tuple_.SerializeTo(log_buffer_ + pos);
        pos += static_cast<int>(sizeof(int32_t)) + static_cast<int>(log_record->old_tuple_.GetLength());
        log_record->new_tuple_.SerializeTo(log_buffer_ + pos);
        break;
      }
      case LogRecordType::NEWPAGE: {
        // | prev_page_id | page_id |（构造器 size_ = HEADER_SIZE + 2 * sizeof(page_id_t)）
        memcpy(log_buffer_ + pos, &log_record->prev_page_id_, sizeof(page_id_t));
        pos += sizeof(page_id_t);
        memcpy(log_buffer_ + pos, &log_record->page_id_, sizeof(page_id_t));
        break;
      }
      case LogRecordType::BEGIN:
      case LogRecordType::COMMIT:
      case LogRecordType::ABORT:
        // 事务控制记录无负载
        break;
      default:
        break;
    }

    // 4. 推进写偏移（防御性断言；LOG_BUFFER_SIZE ≈ 1MB，单条记录远小于缓冲，正常不会越界）
    offset_ += log_record->size_;
    assert(offset_ <= LOG_BUFFER_SIZE);

    // 5. 记录"已入缓冲的最大 LSN"，刷盘线程在锁内读取它来推进 persistent_lsn_
    flush_lsn_ = log_record->lsn_;

    // 6. 缓冲写满则唤醒刷盘线程（其等待谓词 offset_ >= LOG_BUFFER_SIZE 立即为真，执行一轮刷盘）
    if (offset_ >= LOG_BUFFER_SIZE) {
      cv_.notify_one();
    }

    lsn = log_record->lsn_;
#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
    // 7. 拷贝出这条记录的字节，供 Raft 复制（复制在锁外进行，避免阻塞日志追加）
    payload.assign(log_buffer_ + start_offset, static_cast<size_t>(log_record->size_));
#endif
  }

#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
  // 8. 若接上了 legacy 复制层：把这条 WAL 记录当作 Raft 日志条目复制到多数派。
  //    多数派确认前不能返回 LSN —— 否则调用方会把"仅本地缓冲"当成"已持久化"。
  //    默认生产构建（legacy OFF）整段编译掉，行为与 P4b 后"未 attach"时一致。
  auto *replicated_wal = replicated_wal_.load(std::memory_order_acquire);
  if (replicated_wal != nullptr) {
    if (replicated_wal->Append(payload, lsn) < 0) {
      return INVALID_LSN;
    }
  }
#endif
  return lsn;
}

/** 已由复制层提交的最大 LSN；未接复制层时退化为本地持久化 LSN。 */
auto LogManager::GetReplicatedCommittedLsn() -> lsn_t {
#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
  auto *replicated_wal = replicated_wal_.load(std::memory_order_acquire);
  if (replicated_wal != nullptr) {
    return replicated_wal->CommittedLsn();
  }
#endif
  // 默认生产构建（legacy OFF）恒走这里：没有复制层，退化成本地持久化 LSN。
  return persistent_lsn_.load();
}

/**
 * 等待某个 LSN 被复制层提交（多数派持久化）。
 * 默认生产构建（legacy OFF）：恒立即返回 true —— 单机模式下"落盘"由刷盘线程负责，
 * 这里不做额外承诺；该空操作语义与 P4b 后"未 attach"时逐字一致。
 */
auto LogManager::WaitForReplicated(lsn_t lsn, int timeout_ms) -> bool {
#ifdef BUSTUB_ENABLE_LEGACY_REPLICATION
  auto *replicated_wal = replicated_wal_.load(std::memory_order_acquire);
  if (replicated_wal != nullptr && lsn != INVALID_LSN) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (replicated_wal->CommittedLsn() < lsn) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
#else
  (void)lsn;
  (void)timeout_ms;
#endif
  return true;
}

/*
 * Force the flush thread to persist all log records with LSN <= next_lsn_ - 1 to disk,
 * and block until they are durable. Used by CheckpointManager::BeginCheckpoint.
 */
void LogManager::ForceFlush() {
  std::unique_lock<std::mutex> lck(latch_);
  // 需要落盘的最大 LSN；持锁期间 next_lsn_ 不会被 AppendLogRecord 修改，值稳定
  const lsn_t target_lsn = next_lsn_ - 1;

  // 唤醒刷盘线程：置强制刷盘标志并 notify（其等待谓词包含 force_flush_，立即醒来）
  force_flush_ = true;
  cv_.notify_one();

  // 轮询等待持久化进度追上 target_lsn：
  // 刷盘线程完成一轮后会更新 persistent_lsn_（原子变量），5ms 轮询即可观察到；
  // 用 wait_for 而非 wait 是为了不依赖刷盘线程的额外 notify，避免死锁。
  while (persistent_lsn_.load() < target_lsn) {
    cv_.wait_for(lck, std::chrono::milliseconds(5));
  }
}

}  // namespace bustub
