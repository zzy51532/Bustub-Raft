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
#include <exception>
#include <memory>
#include <utility>

#include "replication/log.h"
#include "replication/wal_storage.h"
#include "replication/wal_timeline.h"

namespace bustub::replication {

namespace {
// 组提交窗口：IO 线程被唤醒后再等一小会儿，把窗口内到达的任务合并成一次 fsync。
// 太小 = 合并不到（退化成逐条 fsync）；太大 = 平白增加延迟。0.5ms 是常见折中。
constexpr int kGroupCommitWindowUs = 500;
// 时间线失败告警节流：第一次 + 每 N 次，避免坏盘把日志刷爆（metric 计数不丢）。
constexpr std::uint64_t kTimelineWarnEvery = 1000;
}  // namespace

WalWriter::WalWriter(WalStorage *file) : file_(file) { AttachTimelineFromStorage(); }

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

void WalWriter::SetIoTestHook(IoTestHook hook) { io_test_hook_.store(hook, std::memory_order_relaxed); }

// ────────────────────────────────────────────────────────────────────────────
// Phase 7 P2a：WAL 时间线 sidecar（纯旁路）
//
// 契约：时间线只在"物理 append 已经成功"之后追加；它的任何失败（打不开、写失败、
// fsync 失败、index 重复）都只计 metric + 告警，**不改变** task->ok，也不阻塞组提交。
// `SetTimelinePath`/`TrimTimelineTo` 与 IO 线程通过 timeline_mutex_ 串行；该锁永远
// 在 io_mutex_ 之后获取，不存在反向锁序。
// ────────────────────────────────────────────────────────────────────────────

void WalWriter::AttachTimelineFromStorage() {
  if (file_ == nullptr) {
    return;
  }
  const auto options = file_->GetTimelineOptions();
  if (options.timeline != nullptr) {
    // Builder 已经创建/打开（生产路径）：复用同一实例，metrics gauge 与写入共享计数。
    std::scoped_lock lock(timeline_mutex_);
    timeline_ = options.timeline;
    return;
  }
  if (options.path.empty()) {
    return;
  }
  std::scoped_lock lock(timeline_mutex_);
  AttachTimelineLocked(options.path, options.fsync);
}

void WalWriter::AttachTimelineLocked(const std::string &path, bool fsync) {
  timeline_.reset();
  timeline_last_error_.clear();
  if (path.empty()) {
    return;
  }
  auto timeline = std::make_shared<WalTimeline>(path, fsync);
  std::string error;
  if (!timeline->Open(&error)) {
    timeline_errors_.fetch_add(1, std::memory_order_relaxed);
    timeline_last_error_ = error;
    Logger::Event(LogLevel::kWarn, "wal_timeline_open_failed", {{"path", path}, {"error", error}});
    return;
  }
  timeline_ = std::move(timeline);
  Logger::Event(LogLevel::kInfo, "wal_timeline_open", {{"path", path}, {"fsync", fsync ? "true" : "false"}});
}

void WalWriter::SetTimelinePath(std::string path) {
  std::scoped_lock lock(timeline_mutex_);
  const bool fsync = timeline_ != nullptr && timeline_->FsyncEnabled();
  AttachTimelineLocked(path, fsync);
}

void WalWriter::SetTimelineFsync(bool enabled) {
  std::scoped_lock lock(timeline_mutex_);
  if (timeline_ != nullptr) {
    timeline_->SetFsyncEnabled(enabled);
  }
}

auto WalWriter::TimelineEnabled() const -> bool {
  std::scoped_lock lock(timeline_mutex_);
  return timeline_ != nullptr;
}

auto WalWriter::TimelinePath() const -> std::string {
  std::scoped_lock lock(timeline_mutex_);
  return timeline_ != nullptr ? timeline_->Path() : std::string{};
}

auto WalWriter::TimelineWrites() const -> std::uint64_t { return timeline_writes_.load(std::memory_order_relaxed); }

auto WalWriter::TimelineErrors() const -> std::uint64_t { return timeline_errors_.load(std::memory_order_relaxed); }

auto WalWriter::TimelineTrims() const -> std::uint64_t { return timeline_trims_.load(std::memory_order_relaxed); }

auto WalWriter::TimelineLastError() const -> std::string {
  std::scoped_lock lock(timeline_mutex_);
  return timeline_last_error_;
}

void WalWriter::RecordTimelineEntries(const std::vector<WalEntry> &entries, int first_index) {
  if (entries.empty()) {
    return;
  }
  std::scoped_lock lock(timeline_mutex_);
  if (timeline_ == nullptr) {
    return;  // 未启用：零开销（不加日志、不计数）
  }
  const auto now_ms = WalTimeline::NowMs();
  for (std::size_t offset = 0; offset < entries.size(); offset++) {
    WalTimelineRecord record;
    record.index = static_cast<std::int64_t>(first_index) + static_cast<std::int64_t>(offset);
    record.term = entries[offset].term;
    record.ts_ms = now_ms;  // 同一批共用一个时刻；WalTimeline 内部保证 ts 非降序
    std::string error;
    if (timeline_->Append(record, &error)) {
      timeline_writes_.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    const auto errors = timeline_errors_.fetch_add(1, std::memory_order_relaxed) + 1;
    timeline_last_error_ = error;
    if (errors == 1 || errors % kTimelineWarnEvery == 0) {
      Logger::Event(LogLevel::kWarn, "wal_timeline_append_failed",
                    {{"path", timeline_->Path()},
                     {"index", std::to_string(record.index)},
                     {"error", error},
                     {"errors", std::to_string(errors)}});
    }
  }
}

void WalWriter::TrimTimelineTo(int max_index) {
  if (max_index < 0) {
    return;
  }
  std::scoped_lock lock(timeline_mutex_);
  if (timeline_ == nullptr) {
    return;
  }
  std::string error;
  if (timeline_->TruncateAfter(static_cast<std::int64_t>(max_index), &error)) {
    timeline_trims_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const auto errors = timeline_errors_.fetch_add(1, std::memory_order_relaxed) + 1;
  timeline_last_error_ = error;
  if (errors == 1 || errors % kTimelineWarnEvery == 0) {
    Logger::Event(LogLevel::kWarn, "wal_timeline_truncate_failed",
                  {{"path", timeline_->Path()}, {"max_index", std::to_string(max_index)}, {"error", error}});
  }
}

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
    try {
      std::scoped_lock io(io_mutex_);
      // 方向一 C2/C5：P-2 崩溃点探针——批次已出队、尚无任何物理 write+fsync。
      // 默认 nullptr（生产零行为变化）；在 io 临界区内调用、不持有 mutex_，
      // 回调只允许记录/崩溃，不得重入 writer。
      if (const auto hook = io_test_hook_.load(std::memory_order_relaxed); hook != nullptr) {
        hook();
      }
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
        const int first_index = file_->NextAppendIndex();
        const bool ok = file_->AppendBatch(merged, &failure);
        for (auto &task : batch) {
          task->ok = ok;
          if (!ok) {
            task->error = failure;
          }
          task->processed = true;
        }
        if (ok) {
          appended_records_ += merged.size();
          RecordTimelineEntries(merged, first_index);
        }
      } else {
        // 含截断时按顺序执行：截断必须排在"它之前"的写入之后。
        for (auto &task : batch) {
          if (!failure.empty()) {
            task->ok = false;
            task->error = failure;
            task->processed = true;
            continue;
          }
          if (task->reset) {
            if (task->base_index >= 0) {
              file_->SetBaseIndex(task->base_index);
            }
            task->ok = file_->Reset(&task->error);
            if (task->ok) {
              // Reset 之后 WAL 的下一条下标 = base+1：时间线里更大的历史尾部必须先裁掉，
              // 否则新记录（index 变小）会被时间线的单调校验拒绝。
              TrimTimelineTo(file_->BaseIndex());
            }
            if (task->ok && !task->entries.empty()) {
              const int first_index = file_->NextAppendIndex();
              task->ok = file_->AppendBatch(task->entries, &task->error);
              if (task->ok) {
                RecordTimelineEntries(task->entries, first_index);
              }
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
            if (task->ok) {
              // 回退后下一条下标 = NextAppendIndex()；时间线只保留 <= 它-1 的记录。
              TrimTimelineTo(file_->NextAppendIndex() - 1);
            }
          } else {
            const int first_index = file_->NextAppendIndex();
            task->ok = file_->AppendBatch(task->entries, &task->error);
            if (task->ok) {
              appended_records_ += task->entries.size();
              RecordTimelineEntries(task->entries, first_index);
            }
          }
          if (!task->ok) {
            failure = task->error;
          }
          // 到这里本任务已处理完（成功或失败）；若异常发生在中途则保持 false，
          // 由外层 catch 统一标失败，避免"Reset 成功但 append 抛异常"被当成成功。
          task->processed = true;
        }
      }
    } catch (const std::exception &e) {
      // 方向一 C2：Loop 异常路径审计——异常绝不能穿出 IO 线程（会 std::terminate），
      // 必须转成"本批任务失败 + 唤醒等待者"。已处理成功的任务保持自己的结果。
      failure = std::string("wal io exception: ") + e.what();
      Logger::Event(LogLevel::kError, "wal_io_exception", {{"error", e.what()}});
    } catch (...) {
      failure = "wal io exception: unknown";
      Logger::Event(LogLevel::kError, "wal_io_exception", {{"error", "unknown"}});
    }

    {
      std::scoped_lock lock(mutex_);
      for (auto &task : batch) {
        // 异常兜底：没被处理过的任务一律标失败（绝不能让调用方永久阻塞或误以为成功）；
        // 已处理过的任务保留自己的 ok/error。
        if (!task->processed) {
          task->ok = false;
          task->error = failure.empty() ? "wal io loop aborted" : failure;
          task->processed = true;
        }
        task->done = true;
      }
    }
    completion_cv_.notify_all();
  }
}

}  // namespace bustub::replication
