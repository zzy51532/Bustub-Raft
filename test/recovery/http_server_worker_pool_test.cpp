//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server_worker_pool_test.cpp
//
// Phase 2A: bounded ThreadPool and optional HttpServer handler offload tests.
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include "http_server_io_test_helpers.h"
#include "replication/thread_pool.h"

#if !defined(_WIN32)

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace bustub::replication {
namespace {

using std::chrono::milliseconds;

/** One-shot gate with RAII unlock so a failing assertion cannot strand its waiters forever. */
class ManualGate {
 public:
  ManualGate() = default;
  ManualGate(const ManualGate &) = delete;
  auto operator=(const ManualGate &) -> ManualGate & = delete;
  ~ManualGate() { Open(); }

  void Open() {
    std::scoped_lock lock(mutex_);
    open_ = true;
    cv_.notify_all();
  }

  auto WaitOpen(int timeout_ms) -> bool {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, milliseconds(timeout_ms), [this]() { return open_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_{false};
};

/** Opens a gate when leaving scope; declare after the objects whose cleanup waits on the gate. */
class GateOpener {
 public:
  explicit GateOpener(ManualGate *gate) : gate_(gate) {}
  GateOpener(const GateOpener &) = delete;
  auto operator=(const GateOpener &) -> GateOpener & = delete;
  ~GateOpener() { gate_->Open(); }

 private:
  ManualGate *gate_;
};

/** Joins a thread on scope exit so ASSERT/early returns never destroy a joinable std::thread. */
class ThreadJoiner {
 public:
  explicit ThreadJoiner(std::thread thread) : thread_(std::move(thread)) {}
  ThreadJoiner(const ThreadJoiner &) = delete;
  auto operator=(const ThreadJoiner &) -> ThreadJoiner & = delete;
  ~ThreadJoiner() { Join(); }

  void Join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::thread thread_;
};

/** A barrier for proving that two tasks really run on different worker threads. */
class StartBarrier {
 public:
  explicit StartBarrier(int participants) : participants_(participants) {}

  auto ArriveAndWait(int timeout_ms) -> bool {
    std::unique_lock<std::mutex> lock(mutex_);
    ++arrived_;
    cv_.notify_all();
    return cv_.wait_for(lock, milliseconds(timeout_ms), [this]() { return arrived_ >= participants_; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  int participants_;
  int arrived_{0};
};

auto WaitUntil(const std::atomic<bool> &flag, int timeout_ms) -> bool {
  const auto deadline = Clock::now() + milliseconds(timeout_ms);
  while (!flag.load(std::memory_order_acquire) && Clock::now() < deadline) {
    SleepMs(1);
  }
  return flag.load(std::memory_order_acquire);
}

auto WaitForCountAtLeast(const std::atomic<int> &counter, int target, int timeout_ms) -> bool {
  const auto deadline = Clock::now() + milliseconds(timeout_ms);
  while (counter.load(std::memory_order_acquire) < target && Clock::now() < deadline) {
    SleepMs(1);
  }
  return counter.load(std::memory_order_acquire) >= target;
}

auto RawGet(const char *path) -> std::string {
  return std::string("GET ") + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
}

auto MakeWorkerOptions(std::size_t handler_threads, std::size_t max_pending_tasks,
                       milliseconds write_timeout = milliseconds{5000}) -> HttpServerOptions {
  HttpServerOptions options = MakeEpollOptions(milliseconds{5000}, write_timeout);
  options.handler_threads = handler_threads;
  options.max_pending_handler_tasks = max_pending_tasks;
  return options;
}

struct MoveOnlyTask {
  explicit MoveOnlyTask(std::unique_ptr<int> input) : value(std::move(input)) {}
  MoveOnlyTask(const MoveOnlyTask &) = delete;
  auto operator=(const MoveOnlyTask &) -> MoveOnlyTask & = delete;
  MoveOnlyTask(MoveOnlyTask &&) = default;
  auto operator=(MoveOnlyTask &&) -> MoveOnlyTask & = default;
  ~MoveOnlyTask() = default;

  auto operator()() -> int { return *value; }

  std::unique_ptr<int> value;
};

#if defined(__linux__)

auto CountThreads() -> int {
  DIR *dir = ::opendir("/proc/self/task");
  if (dir == nullptr) {
    return -1;
  }
  int count = 0;
  while (dirent *entry = ::readdir(dir)) {
    if (std::strcmp(entry->d_name, ".") != 0 && std::strcmp(entry->d_name, "..") != 0) {
      ++count;
    }
  }
  ::closedir(dir);
  return count;
}

#endif  // defined(__linux__)

}  // namespace

TEST(HttpServerWorkerPoolTest, ThreadPoolReturnsResultsAndReusesWorkers) {
  ThreadPool pool{4, 16};
  EXPECT_EQ(pool.WorkerCount(), 4U);
  EXPECT_EQ(pool.Pending(), 0U);

  std::vector<std::future<int>> futures;
  for (int i = 0; i < 8; ++i) {
    auto future = pool.TrySubmit([i]() { return i * i; });
    ASSERT_TRUE(future.has_value());
    futures.push_back(std::move(*future));
  }
  for (int i = 0; i < 8; ++i) {
    EXPECT_EQ(futures[static_cast<std::size_t>(i)].get(), i * i);
  }

  // A two-party barrier can only pass when at least two tasks execute at the same time.
  StartBarrier barrier{2};
  auto first = pool.TrySubmit([&barrier]() { return barrier.ArriveAndWait(3000); });
  auto second = pool.TrySubmit([&barrier]() { return barrier.ArriveAndWait(3000); });
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(first->get());
  EXPECT_TRUE(second->get());

  auto reused = pool.TrySubmit([](int a, int b) { return a + b; }, 19, 23);
  ASSERT_TRUE(reused.has_value());
  EXPECT_EQ(reused->get(), 42);
  EXPECT_EQ(pool.Pending(), 0U);
}

TEST(HttpServerWorkerPoolTest, ThreadPoolRejectsWhenPendingQueueIsFull) {
  ManualGate gate;
  ThreadPool pool{1, 1};
  GateOpener opener{&gate};
  std::atomic<int> started{0};
  std::atomic<int> invocations{0};
  auto running = pool.TrySubmit([&]() {
    invocations.fetch_add(1, std::memory_order_acq_rel);
    started.fetch_add(1, std::memory_order_release);
    return gate.WaitOpen(4000) ? 11 : -1;
  });
  ASSERT_TRUE(running.has_value());
  ASSERT_TRUE(WaitForCountAtLeast(started, 1, 1500));
  EXPECT_EQ(pool.Pending(), 0U);

  auto queued = pool.TrySubmit([&invocations]() {
    invocations.fetch_add(1, std::memory_order_acq_rel);
    return 22;
  });
  ASSERT_TRUE(queued.has_value());
  EXPECT_EQ(pool.Pending(), 1U);
  EXPECT_FALSE(pool.TrySubmit([]() { return 33; }).has_value());
  EXPECT_EQ(pool.Pending(), 1U);

  gate.Open();
  EXPECT_EQ(running->get(), 11);
  EXPECT_EQ(queued->get(), 22);
  EXPECT_EQ(pool.Pending(), 0U);
  EXPECT_EQ(invocations.load(std::memory_order_acquire), 2);
  auto after = pool.TrySubmit([]() { return 44; });
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(after->get(), 44);
}

TEST(HttpServerWorkerPoolTest, ThreadPoolPropagatesExceptionsAndKeepsWorker) {
  ThreadPool pool{1, 4};
  auto failing = pool.TrySubmit([]() -> int { throw std::runtime_error("boom"); });
  ASSERT_TRUE(failing.has_value());
  EXPECT_THROW(failing->get(), std::runtime_error);

  auto non_std = pool.TrySubmit([]() -> int { throw 7; });
  ASSERT_TRUE(non_std.has_value());
  EXPECT_THROW(non_std->get(), int);

  // The single worker must still be alive and serving after both exceptions.
  auto healthy = pool.TrySubmit([]() { return 7; });
  ASSERT_TRUE(healthy.has_value());
  EXPECT_EQ(healthy->get(), 7);
  EXPECT_EQ(pool.WorkerCount(), 1U);
}

TEST(HttpServerWorkerPoolTest, ThreadPoolAcceptsMoveOnlyCallablesAndArguments) {
  ThreadPool pool{2, 4};
  auto captured = pool.TrySubmit([value = std::make_unique<int>(41)]() mutable { return *value + 1; });
  ASSERT_TRUE(captured.has_value());
  EXPECT_EQ(captured->get(), 42);

  auto argument = pool.TrySubmit([](std::unique_ptr<int> input) { return *input; }, std::make_unique<int>(7));
  ASSERT_TRUE(argument.has_value());
  EXPECT_EQ(argument->get(), 7);

  auto callable = pool.TrySubmit(MoveOnlyTask{std::make_unique<int>(9)});
  ASSERT_TRUE(callable.has_value());
  EXPECT_EQ(callable->get(), 9);
}

TEST(HttpServerWorkerPoolTest, ThreadPoolSanitizesZeroSizes) {
  ManualGate gate;
  ThreadPool pool{0, 0};
  GateOpener opener{&gate};
  EXPECT_EQ(pool.WorkerCount(), 1U);
  std::atomic<bool> started{false};
  auto running = pool.TrySubmit([&]() {
    started.store(true, std::memory_order_release);
    return gate.WaitOpen(4000) ? 1 : -1;
  });
  ASSERT_TRUE(running.has_value());
  ASSERT_TRUE(WaitUntil(started, 1500));

  // Queue capacity 0 was clamped to 1: one pending task fits, a second is rejected.
  auto queued = pool.TrySubmit([]() { return 2; });
  ASSERT_TRUE(queued.has_value());
  EXPECT_FALSE(pool.TrySubmit([]() { return 3; }).has_value());
  gate.Open();
  EXPECT_EQ(queued->get(), 2);
  EXPECT_EQ(running->get(), 1);
}

TEST(HttpServerWorkerPoolTest, ThreadPoolStopDropsQueuedTasksAndJoinsWorkers) {
  int threads_before = -1;
#if defined(__linux__)
  threads_before = CountThreads();
  ASSERT_GE(threads_before, 1);
#endif
  ManualGate gate;
  std::atomic<int> started{0};
  std::atomic<bool> running_returned{false};
  {
    ThreadPool pool{1, 4};
    auto running = pool.TrySubmit([&]() {
      started.fetch_add(1, std::memory_order_release);
      const bool opened = gate.WaitOpen(4000);
      running_returned.store(true, std::memory_order_release);
      return opened ? 11 : -1;
    });
    ASSERT_TRUE(running.has_value());
    ASSERT_TRUE(WaitForCountAtLeast(started, 1, 1500));
    auto queued = pool.TrySubmit([]() { return 22; });
    ASSERT_TRUE(queued.has_value());
    EXPECT_EQ(pool.Pending(), 1U);

    std::atomic<bool> stop_returned{false};
    ThreadJoiner stopper(std::thread([&pool, &stop_returned]() {
      pool.Stop();
      stop_returned.store(true, std::memory_order_release);
    }));
    GateOpener opener{&gate};
    const auto ready_deadline = Clock::now() + milliseconds(1500);
    while (queued->wait_for(milliseconds(0)) != std::future_status::ready && Clock::now() < ready_deadline) {
      SleepMs(1);
    }
    EXPECT_EQ(queued->wait_for(milliseconds(0)), std::future_status::ready);
    EXPECT_THROW(queued->get(), std::future_error);
    EXPECT_FALSE(stop_returned.load(std::memory_order_acquire)) << "Stop() must wait for the running task";
    EXPECT_FALSE(running_returned.load(std::memory_order_acquire));
    EXPECT_FALSE(pool.TrySubmit([]() { return 33; }).has_value());
    EXPECT_EQ(pool.Pending(), 0U);

    gate.Open();
    stopper.Join();
    EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
    EXPECT_EQ(running->get(), 11);
    EXPECT_TRUE(running_returned.load(std::memory_order_acquire));

    const auto second_start = Clock::now();
    pool.Stop();  // idempotent
    EXPECT_LE(SteadyMsSince(second_start), 1000.0);
    EXPECT_FALSE(pool.TrySubmit([]() { return 44; }).has_value());
  }
#if defined(__linux__)
  EXPECT_EQ(CountThreads(), threads_before) << "worker threads leaked after Stop()";
#endif
}

#if defined(__linux__)

namespace {

/** Launch `concurrency` simultaneous probes of one path, each on a fresh thread and connection. */
auto RunConcurrentProbes(int port, const std::string &path, int concurrency, int timeout_ms)
    -> std::vector<ProbeOutcome> {
  std::vector<ProbeOutcome> outcomes(static_cast<std::size_t>(concurrency));
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(concurrency));
  for (int i = 0; i < concurrency; ++i) {
    threads.emplace_back([&, i]() {
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      outcomes[static_cast<std::size_t>(i)] = RunProbe(port, path, timeout_ms);
    });
  }
  while (ready.load(std::memory_order_acquire) < concurrency) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (auto &thread : threads) {
    thread.join();
  }
  return outcomes;
}

}  // namespace

TEST(HttpServerWorkerPoolTest, DefaultOptionsKeepInlineHandlerBehavior) {
  HttpServerOptions defaults;
  EXPECT_EQ(defaults.handler_threads, 0U);
  EXPECT_EQ(defaults.max_pending_handler_tasks, 64U);
  EXPECT_EQ(defaults.backend, HttpIoBackend::kAuto);

  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, defaults};
  std::atomic<bool> started{false};
  server.Route("/slow", [&started]() {
    started.store(true, std::memory_order_release);
    SleepMs(300);
    return HttpResponse{200, "slow\n"};
  });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  ProbeOutcome slow;
  ThreadJoiner slow_request(std::thread([&slow, port]() { slow = RunProbe(port, "/slow", 3000); }));
  ASSERT_TRUE(WaitUntil(started, 1500)) << "slow handler did not start";
  const ProbeOutcome fast = RunProbe(port, "/healthz", 2000);
  slow_request.Join();

  RecordProperty("healthElapsedMs", std::to_string(fast.elapsed_ms));
  std::cout << "[ INFO ] DefaultOptionsKeepInlineHandlerBehavior: health_elapsed_ms=" << fast.elapsed_ms
            << " slow_ok=" << (slow.ok ? "true" : "false") << std::endl;
  ASSERT_TRUE(fast.ok) << fast.error << "\nraw:\n" << fast.raw;
  EXPECT_EQ(fast.response.status, 200);
  EXPECT_EQ(fast.response.body, "ok\n");
  EXPECT_GE(fast.elapsed_ms, 150.0) << "handler_threads=0 must keep running handlers inline on the event loop";
  ASSERT_TRUE(slow.ok) << slow.error;
  EXPECT_EQ(slow.response.status, 200);
  EXPECT_EQ(slow.response.body, "slow\n");
  server.Stop();
}

TEST(HttpServerWorkerPoolTest, HandlerOffloadIsolatesSlowRoute) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeWorkerOptions(2, 8)};
  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  server.Route("/slow", [&started, &finished]() {
    started.store(true, std::memory_order_release);
    SleepMs(300);
    finished.store(true, std::memory_order_release);
    return HttpResponse{200, "slow\n"};
  });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  ProbeOutcome slow;
  ThreadJoiner slow_request(std::thread([&slow, port]() { slow = RunProbe(port, "/slow", 3000); }));
  ASSERT_TRUE(WaitUntil(started, 1500)) << "slow handler did not start";
  const ProbeOutcome fast = RunProbe(port, "/healthz", 2000);
  const bool fast_while_slow_pending = !finished.load(std::memory_order_acquire);
  slow_request.Join();

  RecordProperty("healthElapsedMs", std::to_string(fast.elapsed_ms));
  RecordProperty("healthCompletedWhileSlowPending", fast_while_slow_pending ? "true" : "false");
  std::cout << "[ INFO ] HandlerOffloadIsolatesSlowRoute: health_elapsed_ms=" << fast.elapsed_ms
            << " health_while_slow_pending=" << (fast_while_slow_pending ? "true" : "false")
            << " slow_ok=" << (slow.ok ? "true" : "false") << std::endl;
  ASSERT_TRUE(fast.ok) << fast.error << "\nraw:\n" << fast.raw;
  EXPECT_EQ(fast.response.status, 200);
  EXPECT_EQ(fast.response.body, "ok\n");
  EXPECT_LT(fast.elapsed_ms, 200.0) << "/healthz was blocked behind the 300 ms offloaded handler";
  ASSERT_TRUE(slow.ok) << slow.error;
  EXPECT_EQ(slow.response.status, 200);
  EXPECT_EQ(slow.response.body, "slow\n");
  server.Stop();
}

TEST(HttpServerWorkerPoolTest, HandlerPoolRunsMultipleWorkersConcurrently) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeWorkerOptions(2, 8)};
  std::atomic<int> active{0};
  std::atomic<int> max_active{0};
  server.Route("/parallel", [&active, &max_active]() {
    const int now = active.fetch_add(1, std::memory_order_acq_rel) + 1;
    int observed = max_active.load(std::memory_order_acquire);
    while (observed < now && !max_active.compare_exchange_weak(observed, now)) {
    }
    SleepMs(120);
    active.fetch_sub(1, std::memory_order_acq_rel);
    return HttpResponse{200, "parallel\n"};
  });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const std::vector<ProbeOutcome> outcomes = RunConcurrentProbes(port, "/parallel", 2, 3000);
  for (const ProbeOutcome &probe : outcomes) {
    ASSERT_TRUE(probe.ok) << probe.error << "\nraw:\n" << probe.raw;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "parallel\n");
  }
  RecordProperty("maxActiveHandlers", std::to_string(max_active.load(std::memory_order_acquire)));
  std::cout << "[ INFO ] HandlerPoolRunsMultipleWorkersConcurrently: max_active="
            << max_active.load(std::memory_order_acquire) << std::endl;
  EXPECT_GE(max_active.load(std::memory_order_acquire), 2) << "handlers did not overlap on two workers";
  server.Stop();
}

TEST(HttpServerWorkerPoolTest, HandlerQueueFullReturnsBusyAndRecovers) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  ManualGate gate;
  HttpServer server{port, MakeWorkerOptions(1, 1)};
  GateOpener opener{&gate};
  std::atomic<int> started{0};
  std::atomic<int> invocations{0};
  server.Route("/hold", [&gate, &started, &invocations]() {
    invocations.fetch_add(1, std::memory_order_acq_rel);
    started.fetch_add(1, std::memory_order_release);
    return gate.WaitOpen(4000) ? HttpResponse{200, "held\n"} : HttpResponse{503, "gate timeout\n"};
  });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // First request occupies the single worker; second request fills the single queue slot.
  ConnectResult first = ConnectLoopback(port, 3000);
  ASSERT_TRUE(first.fd) << std::strerror(first.error);
  ASSERT_TRUE(SendAll(first.fd.Get(), RawGet("/hold")));
  ASSERT_TRUE(WaitForCountAtLeast(started, 1, 1500));
  ConnectResult second = ConnectLoopback(port, 3000);
  ASSERT_TRUE(second.fd) << std::strerror(second.error);
  ASSERT_TRUE(SendAll(second.fd.Get(), RawGet("/hold")));
  SleepMs(150);  // the event loop has read the second header and queued it behind the running handler

  const ProbeOutcome busy = RunProbe(port, "/healthz", 1500);
  const ProbeOutcome busy_again = RunProbe(port, "/healthz", 1500);
  EXPECT_EQ(invocations.load(std::memory_order_acquire), 1);
  gate.Open();
  const RecvResult first_received = RecvUntilEof(first.fd.Get(), 3000);
  const RecvResult second_received = RecvUntilEof(second.fd.Get(), 3000);
  first.fd.Reset();
  second.fd.Reset();

  ASSERT_TRUE(Is503WithBody(busy, "server busy\n")) << busy.error << "\nraw:\n" << busy.raw;
  ASSERT_TRUE(Is503WithBody(busy_again, "server busy\n")) << busy_again.error << "\nraw:\n" << busy_again.raw;
  ASSERT_TRUE(first_received.eof && !first_received.timed_out) << "first response incomplete: " << first_received.data;
  ASSERT_TRUE(second_received.eof && !second_received.timed_out)
      << "second response incomplete: " << second_received.data;
  const ParsedResponse first_response = ParseResponse(first_received.data);
  const ParsedResponse second_response = ParseResponse(second_received.data);
  ASSERT_TRUE(first_response.ok) << first_response.error;
  ASSERT_TRUE(second_response.ok) << second_response.error;
  EXPECT_EQ(first_response.status, 200);
  EXPECT_EQ(first_response.body, "held\n");
  EXPECT_EQ(second_response.status, 200);
  EXPECT_EQ(second_response.body, "held\n");
  EXPECT_EQ(invocations.load(std::memory_order_acquire), 2);

  const ProbeOutcome health = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(health.ok) << health.error;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");
  server.Stop();
}

TEST(HttpServerWorkerPoolTest, ConcurrentRequestsWithPoolAllSucceed) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeWorkerOptions(4, 64)};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const std::vector<ProbeOutcome> outcomes = RunConcurrentHealthProbes(port, 16, 5000);
  const ProbeSummary summary = SummarizeHealthProbes(outcomes);
  RecordProperty("maxElapsedMs", std::to_string(summary.max_elapsed_ms));
  std::cout << "[ INFO ] ConcurrentRequestsWithPoolAllSucceed: concurrency=16 failures=" << summary.failures
            << " max_elapsed_ms=" << summary.max_elapsed_ms << std::endl;
  EXPECT_EQ(summary.failures, 0) << summary.first_failure;
  server.Stop();
}

TEST(HttpServerWorkerPoolTest, HandlerFailuresAndAbandonedClientsKeepServerAlive) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServerOptions options = MakeWorkerOptions(2, 8);
  options.max_pending_output_bytes = 1024;
  HttpServer server{port, options};
  std::atomic<bool> delayed_started{false};
  std::atomic<bool> delayed_finished{false};
  server.Route("/throw", []() -> HttpResponse { throw std::runtime_error("boom"); });
  server.Route("/throw-int", []() -> HttpResponse { throw 7; });
  server.Route("/big", []() { return HttpResponse{200, std::string(4096, 'x')}; });
  server.Route("/delayed", [&delayed_started, &delayed_finished]() {
    delayed_started.store(true, std::memory_order_release);
    SleepMs(150);
    delayed_finished.store(true, std::memory_order_release);
    return HttpResponse{200, "late\n"};
  });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const ProbeOutcome thrown = RunProbe(port, "/throw", kProbeTimeoutMs);
  ASSERT_TRUE(Is503WithBody(thrown, "handler error\n")) << thrown.error << "\nraw:\n" << thrown.raw;
  const ProbeOutcome thrown_int = RunProbe(port, "/throw-int", kProbeTimeoutMs);
  ASSERT_TRUE(Is503WithBody(thrown_int, "handler error\n")) << thrown_int.error << "\nraw:\n" << thrown_int.raw;
  const ProbeOutcome oversized = RunProbe(port, "/big", kProbeTimeoutMs);
  ASSERT_TRUE(Is503WithBody(oversized, "response too large\n")) << oversized.error << "\nraw:\n" << oversized.raw;

  ConnectResult abandoned = ConnectLoopback(port, kProbeTimeoutMs);
  ASSERT_TRUE(abandoned.fd) << std::strerror(abandoned.error);
  ASSERT_TRUE(SendAll(abandoned.fd.Get(), RawGet("/delayed")));
  ASSERT_TRUE(WaitUntil(delayed_started, 1500));
  EXPECT_TRUE(SetLingerReset(abandoned.fd.Get()));
  abandoned.fd.Reset();  // RST while the handler is still running; its completion must be ignored
  ASSERT_TRUE(WaitUntil(delayed_finished, 1500));
  SleepMs(80);  // let the worker post its late completion and the loop drain it

  const ProbeOutcome health = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(health.ok) << health.error;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");
  const ProbeOutcome still_throws = RunProbe(port, "/throw", kProbeTimeoutMs);
  ASSERT_TRUE(Is503WithBody(still_throws, "handler error\n")) << still_throws.error;
  server.Stop();
}

TEST(HttpServerWorkerPoolTest, StopWithActiveHandlerIsBoundedAndRestartable) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeWorkerOptions(2, 8, milliseconds{3000})};
  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  server.Route("/slow", [&started, &finished]() {
    started.store(true, std::memory_order_release);
    SleepMs(220);
    finished.store(true, std::memory_order_release);
    return HttpResponse{200, "slow\n"};
  });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  ConnectResult slow_client = ConnectLoopback(port, kProbeTimeoutMs);
  ASSERT_TRUE(slow_client.fd) << std::strerror(slow_client.error);
  ASSERT_TRUE(SendAll(slow_client.fd.Get(), kPartialRequest));
  ProbeOutcome slow_probe;
  ThreadJoiner slow_request(std::thread([&slow_probe, port]() { slow_probe = RunProbe(port, "/slow", 3000); }));
  ASSERT_TRUE(WaitUntil(started, 1500)) << "slow handler did not start";
  SleepMs(20);  // ensure the partial-header client is accepted as well

  const auto stop_start = Clock::now();
  server.Stop();
  const double stop_ms = SteadyMsSince(stop_start);
  const bool finished_before_stop_returned = finished.load(std::memory_order_acquire);
  slow_request.Join();
  slow_client.fd.Reset();
  RecordProperty("stopElapsedMs", std::to_string(stop_ms));
  RecordProperty("handlerFinishedBeforeStopReturned", finished_before_stop_returned ? "true" : "false");
  std::cout << "[ INFO ] StopWithActiveHandlerIsBoundedAndRestartable: stop_elapsed_ms=" << stop_ms
            << " handler_finished_before_stop_returned=" << (finished_before_stop_returned ? "true" : "false")
            << " slow_probe_ok=" << (slow_probe.ok ? "true" : "false") << std::endl;
  EXPECT_TRUE(finished_before_stop_returned) << "Stop() returned while a handler was still running";
  EXPECT_LE(stop_ms, static_cast<double>(kStopBoundMs));

  const auto second_start = Clock::now();
  server.Stop();  // idempotent
  EXPECT_LE(SteadyMsSince(second_start), static_cast<double>(kStopBoundMs));

  // Start after Stop must create a fresh pool and serve normally.
  error.clear();
  ASSERT_TRUE(server.Start(&error)) << error;
  const ProbeOutcome health = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(health.ok) << health.error;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");
  server.Stop();
}

TEST(HttpServerWorkerPoolTest, FailedStartWithHandlerThreadsLeavesNoPoolThreads) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  UniqueFd occupier = ListenOnLoopback(port);
  ASSERT_TRUE(occupier) << "failed to occupy port " << port << ": " << std::strerror(errno);
  const int threads_before = CountThreads();
  ASSERT_GE(threads_before, 1);

  HttpServer server{port, MakeWorkerOptions(2, 4)};
  RouteHealth(&server);
  EXPECT_EQ(CountThreads(), threads_before) << "constructing HttpServer must not start handler workers";
  std::string error;
  EXPECT_FALSE(server.Start(&error)) << "Start unexpectedly succeeded while the port was occupied";
  EXPECT_EQ(CountThreads(), threads_before) << "failed Start must not leave handler workers behind";

  // Releasing the port lets the same server object start with a fresh pool.
  occupier.Reset();
  error.clear();
  ASSERT_TRUE(server.Start(&error)) << error;
  const ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(probe.ok) << probe.error;
  EXPECT_EQ(probe.response.status, 200);
  EXPECT_EQ(probe.response.body, "ok\n");
  server.Stop();
  EXPECT_EQ(CountThreads(), threads_before) << "handler workers survived Stop()";
}

TEST(HttpServerWorkerPoolTest, StartStopChurnWithHandlerPoolDoesNotLeakFdsOrThreads) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  const int fds_before = CountOpenFds();
  ASSERT_GE(fds_before, 0) << "cannot count /proc/self/fd";
  const int threads_before = CountThreads();
  ASSERT_GE(threads_before, 1) << "cannot count /proc/self/task";
  HttpServer server{port, MakeWorkerOptions(2, 4)};
  RouteHealth(&server);

  constexpr int kCycles = 12;
  int failures = 0;
  for (int cycle = 0; cycle < kCycles; ++cycle) {
    std::string error;
    if (!server.Start(&error)) {
      ADD_FAILURE() << "cycle " << cycle << " Start failed: " << error;
      break;
    }
    const ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    if (!probe.ok || probe.response.status != 200 || probe.response.body != "ok\n") {
      ++failures;
      ADD_FAILURE() << "cycle " << cycle << " probe failed: " << probe.error << " raw=" << probe.raw;
    }
    server.Stop();
  }
  SleepMs(50);
  const int fds_after = CountOpenFds();
  const int threads_after = CountThreads();
  RecordProperty("fdsBefore", std::to_string(fds_before));
  RecordProperty("fdsAfter", std::to_string(fds_after));
  RecordProperty("threadsBefore", std::to_string(threads_before));
  RecordProperty("threadsAfter", std::to_string(threads_after));
  std::cout << "[ INFO ] StartStopChurnWithHandlerPool: cycles=" << kCycles << " failures=" << failures
            << " fds_before=" << fds_before << " fds_after=" << fds_after << " threads_before=" << threads_before
            << " threads_after=" << threads_after << std::endl;
  EXPECT_EQ(failures, 0);
  EXPECT_LE(fds_after - fds_before, 2) << "fds grew from " << fds_before << " to " << fds_after;
  EXPECT_LE(threads_after - threads_before, 1) << "threads grew from " << threads_before << " to " << threads_after;
  server.Stop();
}

#endif  // defined(__linux__)

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
