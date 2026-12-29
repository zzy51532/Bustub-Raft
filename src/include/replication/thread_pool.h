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
 * 可复用的有界 FIFO 线程池（C++17）。
 *
 * - worker_count 与 max_pending_tasks 夹取到至少 1。
 * - TrySubmit() 从不阻塞：线程池已停止或待执行队列已满时返回 std::nullopt
 *   （正在运行的任务不计入 max_pending_tasks）。
 * - 已提交任务的结果或异常通过返回的 std::future 交付。
 *   异常绝不会逃逸到 worker 循环，因此失败的任务不会杀死 worker。
 * - Stop() 幂等：唤醒全部 worker、丢弃排队任务（其 future 变为
 *   std::future_error/broken_promise）、等待正在运行的任务并 join 所有 worker。
 *   Stop() 之后 TrySubmit() 始终返回 std::nullopt。
 * - 在线程池自己的任务中调用 Stop() 是自 join 不安全的：只登记停止请求并返回，
 *   由之后外部线程的 Stop()/析构函数执行 join。不支持在池自身的 worker 线程中
 *   销毁线程池。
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
   * 在不阻塞的情况下入队 f(args...)。可调用对象与参数会被 decay 拷贝或
   * 移动进共享状态，因此支持 move-only 的可调用对象/参数。返回结果对应的
   * future；在线程池已停止或待执行队列已满时返回 std::nullopt。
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

  /** 尚未开始的排队任务数。 */
  auto Pending() const -> std::size_t {
    std::scoped_lock lock(mutex_);
    return tasks_.size();
  }

  /** 夹取后的配置 worker 数（永不为零）。 */
  auto WorkerCount() const -> std::size_t { return worker_count_; }

  /** 调用线程正在为本线程池执行任务时为 true。 */
  auto IsWorkerThread() const -> bool { return current_worker_pool_ == this; }

  /** 幂等停机：丢弃排队任务、等待运行中任务、join 全部 worker。 */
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

  /** 调用线程是任意 ThreadPool 的 worker 时为 true。 */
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
        // packaged_task 已把任务异常存入其 future；绝不能让 worker 因此退出。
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
