//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_writer.cpp
//
// Identification: src/replication/wal_writer.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/wal_writer.h"

#include <chrono>  // NOLINT
#include <utility>

#include "replication/wal_storage.h"

namespace bustub::replication {

namespace {
// 组提交窗口：IO 线程被唤醒后再等一小会儿，把窗口内到达的任务合并成一次 fsync。
// 太小 = 合并不到（退化成逐条 fsync）；太大 = 平白增加延迟。0.5ms 是常见折中。
constexpr int kGroupCommitWindowUs = 500;
}  // namespace

WalWriter::WalWriter(WalStorage *file) : file_(file) {}

WalWriter::~WalWriter() { Stop(); }

auto WalWriter::Start(std::string *error) -> bool {
  std::scoped_lock stop_lock(stop_latch_);
  if (file_ == nullptr) {
    if (error != nullptr) {
      *error = "wal writer has no file";
    }
    return false;
  }
  if (running_.load()) {
    return true;
  }
  if (stop_.load()) {
    // T05：Stop 之后不可重启（与 ReplicaServer 生命周期一致，避免"假启动"）。
    if (error != nullptr) {
      *error = "wal writer already stopped";
    }
    return false;
  }
  stop_ = false;
  running_ = true;
  thread_ = std::thread([this]() { Loop(); });
  return true;
}

void WalWriter::Stop() {
  // T05 竞态修复：Stop 全程被 stop_latch_ 串行化。并发 Stop 的第二个调用在第一个
  // join 完成后进来，看到 running_ 已为 false 直接返回——旧实现两个线程都会走到
  // thread_.join()（对同一 std::thread join 两次是 UB / std::terminate）。
  std::scoped_lock stop_lock(stop_latch_);
  // Stop 是终态：即使 writer 还没 Start（例如 RecoverFromWal 失败后直接析构），也置
  // stop_，保证之后不会被"重启"（T05 生命周期语义与 ReplicaServer 的 Stop 一致）。
  {
    std::scoped_lock lock(mutex_);
    stop_ = true;
  }
  if (!running_.load()) {
    return;
  }
  running_ = false;
  cv_.notify_all();
  completion_cv_.notify_all();  // 唤醒可能在等 done 的调用方，让它们重新检查（随后返回失败）
  if (thread_.joinable()) {
    thread_.join();
  }
  // 兜底：正常路径下 Loop 会在退出前把队列排空并置 done；这里仅防御"Submit 与 Stop
  // 真正并发时任务漏置 done"，把残留任务标成失败并唤醒等待者，绝不让调用方永久阻塞。
  {
    std::scoped_lock lock(mutex_);
    for (auto &task : queue_) {
      if (!task->done) {
        task->ok = false;
        task->error = "wal writer stopped";
        task->done = true;
      }
    }
    queue_.clear();
  }
  completion_cv_.notify_all();
}

auto WalWriter::Submit(const std::shared_ptr<Task> &task) -> bool {
  std::unique_lock<std::mutex> lock(mutex_);
  // "停止判定 + 入队"必须是同一个临界区：旧实现先在 mutex_ 下入队、释放后再加锁等 done；
  // 若 Stop 在这两步之间 join 掉 IO 线程，任务永远不会被消费/置 done → 调用方永久阻塞
  // （Propose/Apply 在停机中挂死就是这个原因，T05/C15-6）。
  if (stop_.load() || !running_.load()) {
    task->ok = false;
    task->error = "wal writer is stopping";
    task->done = true;
    return false;
  }
  queue_.push_back(task);
  cv_.notify_one();
  // 等待完成期间锁由 wait 释放；Loop 在 mutex_ 下置 done 后 notify。
  completion_cv_.wait(lock, [&task] { return task->done; });
  return task->ok;
}

auto WalWriter::Append(const WalEntry &entry, std::string *error) -> bool {
  return AppendBatch(std::vector<WalEntry>{entry}, error);
}

auto WalWriter::AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool {
  if (entries.empty()) {
    return true;
  }
  if (!running_.load()) {
    if (error != nullptr) {
      *error = "wal writer is not running";
    }
    return false;
  }
  auto task = std::make_shared<Task>();
  task->entries = entries;
  if (!Submit(task)) {
    if (error != nullptr) {
      *error = task->error;
    }
    return false;
  }
  return true;
}

auto WalWriter::RewindTo(std::size_t records, std::string *error) -> bool {
  if (!running_.load()) {
    if (error != nullptr) {
      *error = "wal writer is not running";
    }
    return false;
  }
  auto task = std::make_shared<Task>();
  task->rewind = true;
  task->rewind_records = records;
  if (!Submit(task)) {
    if (error != nullptr) {
      *error = task->error;
    }
    return false;
  }
  return true;
}

auto WalWriter::ResetAndAppend(const std::vector<WalEntry> &entries, std::string *error) -> bool {
  return ResetAtBase(-1, entries, error);
}

auto WalWriter::ResetAtBase(int base_index, const std::vector<WalEntry> &entries, std::string *error) -> bool {
  if (!running_.load()) {
    if (error != nullptr) {
      *error = "wal writer is not running";
    }
    return false;
  }
  auto task = std::make_shared<Task>();
  task->reset = true;
  task->base_index = base_index;
  task->entries = entries;
  if (!Submit(task)) {
    if (error != nullptr) {
      *error = task->error;
    }
    return false;
  }
  return true;
}

auto WalWriter::TruncateStorage(int upto_index, std::string *error) -> bool {
  if (!running_.load()) {
    if (error != nullptr) {
      *error = "wal writer is not running";
    }
    return false;
  }
  auto task = std::make_shared<Task>();
  task->truncate = true;
  task->truncate_index = upto_index;
  task->base_index = upto_index;  // 回收同时把基准下标推上去
  if (!Submit(task)) {
    if (error != nullptr) {
      *error = task->error;
    }
    return false;
  }
  return true;
}

auto WalWriter::FsyncCount() const -> std::uint64_t { return file_ == nullptr ? 0 : file_->FsyncCount(); }

void WalWriter::Loop() {
  while (true) {
    std::deque<std::shared_ptr<Task>> batch;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return stop_.load() || !queue_.empty(); });
      if (queue_.empty() && stop_.load()) {
        break;
      }
      // 窗口内到达的任务会被一起写盘：这是 fsync 次数能降下来的关键。
      cv_.wait_for(lock, std::chrono::microseconds(kGroupCommitWindowUs), [this] { return stop_.load(); });
      batch.swap(queue_);
    }

    std::string failure;
    {
      std::scoped_lock io(io_mutex_);
      bool has_rewind = false;
      for (const auto &task : batch) {
        if (task->rewind || task->reset || task->truncate) {
          has_rewind = true;
          break;
        }
      }

      if (!has_rewind) {
        // 关键：这一批所有任务合并成**一次** write + **一次** fsync。
        std::vector<WalEntry> merged;
        std::size_t total = 0;
        for (const auto &task : batch) {
          total += task->entries.size();
        }
        merged.reserve(total);
        for (const auto &task : batch) {
          merged.insert(merged.end(), task->entries.begin(), task->entries.end());
        }
        const bool ok = file_->AppendBatch(merged, &failure);
        for (auto &task : batch) {
          task->ok = ok;
          if (!ok) {
            task->error = failure;
          }
        }
        if (ok) {
          appended_records_ += merged.size();
        }
      } else {
        // 含截断时按顺序执行：截断必须排在"它之前"的写入之后。
        for (auto &task : batch) {
          if (!failure.empty()) {
            task->ok = false;
            task->error = failure;
            continue;
          }
          if (task->reset) {
            if (task->base_index >= 0) {
              file_->SetBaseIndex(task->base_index);
            }
            task->ok = file_->Reset(&task->error);
            if (task->ok && !task->entries.empty()) {
              task->ok = file_->AppendBatch(task->entries, &task->error);
            }
            if (task->ok) {
              appended_records_ += task->entries.size();
            }
          } else if (task->truncate) {
            if (task->base_index >= 0) {
              file_->SetBaseIndex(task->base_index);
            }
            task->ok = file_->TruncateBefore(task->truncate_index, &task->error);
          } else if (task->rewind) {
            task->ok = file_->RewindTo(task->rewind_records, &task->error);
          } else {
            task->ok = file_->AppendBatch(task->entries, &task->error);
            if (task->ok) {
              appended_records_ += task->entries.size();
            }
          }
          if (!task->ok) {
            failure = task->error;
          }
        }
      }
    }

    {
      std::scoped_lock lock(mutex_);
      for (auto &task : batch) {
        task->done = true;
      }
    }
    completion_cv_.notify_all();
  }
}

}  // namespace bustub::replication
