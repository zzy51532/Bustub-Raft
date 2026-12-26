//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// thread_pool.h
//
// Identification: src/include/replication/thread_pool.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>  // NOLINT
#include <optional>
#include <thread>  // NOLINT
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace bustub::replication {

/**
 * Reusable bounded FIFO thread pool (C++17).
 *
 * - worker_count and max_pending_tasks are clamped to at least 1.
 * - TrySubmit() never blocks: it returns std::nullopt when the pool is stopped or the
 *   pending queue is full (running tasks do not count against max_pending_tasks).
 * - A submitted task's result or exception is delivered through the returned std::future.
 *   Exceptions never escape into the worker loop, so a failed task cannot kill a worker.
 * - Stop() is idempotent: it wakes all workers, drops queued tasks (their futures become
 *   std::future_error/broken_promise), waits for running tasks and joins every worker.
 *   After Stop(), TrySubmit() always returns std::nullopt.
 * - Calling Stop() from one of the pool's own tasks is self-join-unsafe; it only requests
 *   shutdown and returns, and a later Stop()/destructor from an external thread performs
 *   the joins. Destroying the pool from one of its own worker threads is not supported.
 */
class ThreadPool {
 public:
  ThreadPool(std::size_t worker_count, std::size_t max_pending_tasks)
      : worker_count_(std::max<std::size_t>(1, worker_count)),
        max_pending_tasks_(std::max<std::size_t>(1, max_pending_tasks)) {
    workers_.reserve(worker_count_);
    try {
      for (std::size_t i = 0; i < worker_count_; ++i) {
        workers_.emplace_back([this]() { WorkerLoop(); });
      }
    } catch (...) {
      Stop();
      throw;
    }
  }

  ~ThreadPool() { Stop(); }

  ThreadPool(const ThreadPool &) = delete;
  auto operator=(const ThreadPool &) -> ThreadPool & = delete;
  ThreadPool(ThreadPool &&) = delete;
  auto operator=(ThreadPool &&) -> ThreadPool & = delete;

  /**
   * Enqueue f(args...) without blocking. The callable and arguments are decay-copied or
   * moved into shared state, so move-only callables/arguments are supported. Returns the
   * future for the result, or std::nullopt when stopped or the pending queue is full.
   */
  template <typename F, typename... Args>
  auto TrySubmit(F &&f, Args &&...args) -> std::optional<std::future<std::invoke_result_t<F, Args...>>> {
    using Result = std::invoke_result_t<F, Args...>;
    auto callable = std::make_shared<std::decay_t<F>>(std::forward<F>(f));
    auto bound_args = std::make_shared<std::tuple<std::decay_t<Args>...>>(std::forward<Args>(args)...);
    auto task = std::make_shared<std::packaged_task<Result()>>([callable, bound_args]() -> Result {
      return std::apply(
          [&callable](auto &&...unpacked) -> Result {
            return std::invoke(std::move(*callable), std::forward<decltype(unpacked)>(unpacked)...);
          },
          std::move(*bound_args));
    });

    std::future<Result> future = task->get_future();
    {
      std::scoped_lock lock(mutex_);
      if (stopped_ || tasks_.size() >= max_pending_tasks_) {
        return std::nullopt;
      }
      tasks_.emplace_back([task]() { (*task)(); });
    }
    not_empty_.notify_one();
    return future;
  }

  /** Number of queued tasks that have not started yet. */
  auto Pending() const -> std::size_t {
    std::scoped_lock lock(mutex_);
    return tasks_.size();
  }

  /** Configured worker count after clamping (never zero). */
  auto WorkerCount() const -> std::size_t { return worker_count_; }

  /** True when the calling thread is running a task for this pool. */
  auto IsWorkerThread() const -> bool { return current_worker_pool_ == this; }

  /** Idempotent shutdown: drop queued tasks, wait for running tasks, join all workers. */
  void Stop() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (IsWorkerThread()) {
      stopped_ = true;
      tasks_.clear();
      not_empty_.notify_all();
      return;
    }
    while (join_in_progress_) {
      join_done_.wait(lock);
    }
    stopped_ = true;
    tasks_.clear();
    not_empty_.notify_all();
    join_in_progress_ = true;
    std::vector<std::thread> workers;
    workers.swap(workers_);
    lock.unlock();

    for (auto &worker : workers) {
      if (worker.joinable()) {
        worker.join();
      }
    }

    lock.lock();
    join_in_progress_ = false;
    join_done_.notify_all();
  }

  /** True when the calling thread is a worker of any ThreadPool. */
  static auto OnWorkerThread() -> bool { return current_worker_pool_ != nullptr; }

 private:
  void WorkerLoop() {
    current_worker_pool_ = this;
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this]() { return stopped_ || !tasks_.empty(); });
        if (stopped_) {
          break;
        }
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      try {
        task();
      } catch (...) {
        // packaged_task already stored any task exception in its future; never kill the worker.
      }
    }
    current_worker_pool_ = nullptr;
  }

  static inline thread_local const ThreadPool *current_worker_pool_{nullptr};

  std::size_t worker_count_;
  std::size_t max_pending_tasks_;
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::condition_variable join_done_;
  std::deque<std::function<void()>> tasks_;
  std::vector<std::thread> workers_;
  bool stopped_{false};
  bool join_in_progress_{false};
};

}  // namespace bustub::replication
