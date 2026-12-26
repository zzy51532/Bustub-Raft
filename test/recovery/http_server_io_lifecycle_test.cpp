//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server_io_lifecycle_test.cpp
//
// T17-T19 and T21: fd churn, reconnect/fd-reuse safety, Stop() with active clients and Start/Stop lifecycle.
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include "http_server_io_test_helpers.h"

#if !defined(_WIN32)

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace bustub::replication {

TEST(HttpServerIoTest, ChurnDoesNotLeakDescriptors) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  const int fds_before_start = CountOpenFds();
  ASSERT_GE(fds_before_start, 0) << "cannot count /proc/self/fd";
  HttpServer server{port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  SleepMs(50);
  const int fds_idle = CountOpenFds();
  ASSERT_GE(fds_idle, fds_before_start);

  constexpr int kCycles = 500;
  int connect_failures = 0;
  int probe_failures = 0;
  for (int i = 0; i < kCycles; ++i) {
    ConnectResult connection;
    for (int attempt = 0; attempt < 5; ++attempt) {
      connection = ConnectLoopback(port, 200);
      if (connection.fd) {
        break;
      }
      SleepMs(10);
    }
    if (!connection.fd) {
      ++connect_failures;
      continue;
    }
    if (!SendAll(connection.fd.Get(), kPartialRequest)) {
      ++connect_failures;
    }
    connection.fd.Reset();  // RAII close while the header is still incomplete
    // Pace the churn slightly so connect() never overflows the listen(..., 8) accept queue.
    SleepMs(1);
    if ((i + 1) % 50 == 0) {
      const ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
      if (!probe.ok || probe.response.status != 200 || probe.response.body != "ok\n") {
        ++probe_failures;
      }
    }
  }
  // Give the loop a brief, bounded window to reap the final close events.
  int fds_after = -1;
  int delta = 0;
  for (int attempt = 0; attempt < 200; ++attempt) {
    fds_after = CountOpenFds();
    delta = fds_after - fds_idle;
    if (delta <= 2) {
      break;
    }
    SleepMs(10);
  }
  RecordProperty("fdsBeforeStart", std::to_string(fds_before_start));
  RecordProperty("fdsIdle", std::to_string(fds_idle));
  RecordProperty("fdsAfterChurn", std::to_string(fds_after));
  RecordProperty("fdDelta", std::to_string(delta));
  std::cout << "[ INFO ] ChurnDoesNotLeakDescriptors: cycles=" << kCycles << " fds_before=" << fds_before_start
            << " fds_idle=" << fds_idle << " fds_after=" << fds_after << " delta=" << delta << std::endl;
  EXPECT_EQ(connect_failures, 0);
  EXPECT_EQ(probe_failures, 0);
  EXPECT_LE(delta, 2) << "fd count grew from " << fds_idle << " to " << fds_after << " over " << kCycles << " cycles";

  const ProbeOutcome health = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(health.ok) << health.error;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");

  server.Stop();
  SleepMs(50);
  const int fds_after_stop = CountOpenFds();
  RecordProperty("fdsAfterStop", std::to_string(fds_after_stop));
  std::cout << "[ INFO ] ChurnDoesNotLeakDescriptors: fds_after_stop=" << fds_after_stop
            << " fds_before_start=" << fds_before_start << std::endl;
  EXPECT_LE(fds_after_stop, fds_before_start + 2)
      << "descriptors not released after Stop(): before=" << fds_before_start << " after=" << fds_after_stop;
}

#if defined(__linux__)

namespace {

auto RunReconnectWorker(int port, int worker, int iterations, FailureRecorder *failures) -> void {
  for (int i = 0; i < iterations; ++i) {
    const bool want_alpha = ((i + worker) % 2 == 0);
    const std::string path = want_alpha ? "/alpha" : "/beta";
    const std::string expected = want_alpha ? "alpha-body\n" : "beta-body\n";
    if ((i + worker) % 7 == 0) {
      // Early close: frees the server-side fd while its response may be in flight.
      ConnectResult connection = ConnectLoopback(port, kProbeTimeoutMs);
      if (!connection.fd) {
        failures->Fail("worker " + std::to_string(worker) + " connect failed: " + std::strerror(connection.error));
        continue;
      }
      const std::string request = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
      (void)SendAll(connection.fd.Get(), request);
      connection.fd.Reset();
      continue;
    }
    const ProbeOutcome probe = RunProbe(port, path, 2000);
    if (!probe.ok || probe.response.status != 200 || probe.response.body != expected) {
      failures->Fail("worker " + std::to_string(worker) + " iter " + std::to_string(i) + " path " + path +
                     ": ok=" + (probe.ok ? "true" : "false") + " status=" + std::to_string(probe.response.status) +
                     " body=" + probe.response.body + " error=" + probe.error + " raw=" + probe.raw);
    }
  }
}

}  // namespace

TEST(HttpServerIoTest, RapidReconnectAcrossRoutesNeverCrossesResponses) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000})};
  server.Route("/alpha", []() { return HttpResponse{200, "alpha-body\n"}; });
  server.Route("/beta", []() { return HttpResponse{200, "beta-body\n"}; });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  constexpr int kWorkers = 4;
  constexpr int kIterations = 100;
  FailureRecorder failures;
  std::vector<std::thread> workers;
  workers.reserve(kWorkers);
  for (int worker = 0; worker < kWorkers; ++worker) {
    workers.emplace_back(RunReconnectWorker, port, worker, kIterations, &failures);
  }
  for (auto &worker : workers) {
    worker.join();
  }
  EXPECT_EQ(failures.Count(), 0) << failures.First();

  for (const std::string &path : {std::string("/alpha"), std::string("/beta")}) {
    const std::string expected = path == "/alpha" ? "alpha-body\n" : "beta-body\n";
    const ProbeOutcome probe = RunProbe(port, path, kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, expected);
  }
  server.Stop();
}

#endif  // defined(__linux__)

TEST(HttpServerIoTest, StopWithActiveClientsReturnsPromptlyAndRejectsNewWork) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{
      port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000}, 128, 16 * 1024 * 1024)};
  const std::string large_body(8 * 1024 * 1024, 'y');
  server.Route("/large", [large_body]() { return HttpResponse{200, large_body}; });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // A: slow partial header. B: slow reader waiting on a large response. C: normal request.
  ConnectResult slow_a = ConnectLoopback(port, kProbeTimeoutMs);
  ASSERT_TRUE(slow_a.fd) << std::strerror(slow_a.error);
  ASSERT_TRUE(SendAll(slow_a.fd.Get(), kPartialRequest));

  ConnectResult slow_reader = ConnectLoopback(port, 5000, 4096);
  ASSERT_TRUE(slow_reader.fd) << std::strerror(slow_reader.error);
  ASSERT_TRUE(SendAll(slow_reader.fd.Get(), "GET /large HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"));
  SleepMs(120);  // both A and B accepted; B's response is queued and partially written.

  const ProbeOutcome completed = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(completed.ok) << completed.error;
  EXPECT_EQ(completed.response.status, 200);
  EXPECT_EQ(completed.response.body, "ok\n");

  std::atomic<bool> stop_returned{false};
  std::atomic<std::int64_t> stop_elapsed_us{-1};
  std::thread stopper([&server, &stop_returned, &stop_elapsed_us]() {
    const auto start = Clock::now();
    server.Stop();
    stop_elapsed_us.store(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count(),
                          std::memory_order_release);
    stop_returned.store(true, std::memory_order_release);
  });
  const auto wait_start = Clock::now();
  while (!stop_returned.load(std::memory_order_acquire) && SteadyMsSince(wait_start) < kStopBoundMs) {
    SleepMs(2);
  }
  const bool returned_in_bound = stop_returned.load(std::memory_order_acquire);
  const double waited_ms = SteadyMsSince(wait_start);

  // If Stop returned, the server must already have closed both active connections; if it
  // did not, close the clients so the stopper thread can be joined before asserting.
  RecvResult a_closed;
  RecvResult b_closed;
  if (returned_in_bound) {
    a_closed = RecvUntilEof(slow_a.fd.Get(), kProbeTimeoutMs);
    b_closed = RecvUntilEof(slow_reader.fd.Get(), kProbeTimeoutMs);
  }
  slow_a.fd.Reset();
  slow_reader.fd.Reset();
  if (stopper.joinable()) {
    stopper.join();
  }

  const double stop_ms = static_cast<double>(stop_elapsed_us.load(std::memory_order_acquire)) / 1000.0;
  RecordProperty("stopElapsedMs", std::to_string(stop_ms));
  RecordProperty("stopReturnedWithActiveClients", returned_in_bound ? "true" : "false");
  std::cout << "[ INFO ] StopWithActiveClients: returned_in_bound=" << (returned_in_bound ? "true" : "false")
            << " wait_ms=" << waited_ms << " stop_elapsed_ms=" << stop_ms << std::endl;
  EXPECT_TRUE(returned_in_bound) << "Stop() did not return within " << kStopBoundMs
                                 << " ms with active slow clients; waited " << waited_ms << " ms";
  EXPECT_LE(stop_ms, static_cast<double>(kStopBoundMs));
  EXPECT_FALSE(stopper.joinable());
  if (returned_in_bound) {
    EXPECT_FALSE(a_closed.timed_out) << "slow partial connection A was not closed by Stop()";
    EXPECT_TRUE(a_closed.eof || a_closed.error != 0) << "A still open";
    EXPECT_TRUE(a_closed.data.empty()) << "unexpected data on A: " << a_closed.data;
    EXPECT_FALSE(b_closed.timed_out) << "slow reader B was not closed by Stop()";
    EXPECT_TRUE(b_closed.eof || b_closed.error != 0) << "B still open";
  }

  // Repeated Stop() is safe and bounded.
  const auto second_start = Clock::now();
  server.Stop();
  const double second_ms = SteadyMsSince(second_start);
  RecordProperty("secondStopElapsedMs", std::to_string(second_ms));
  EXPECT_LE(second_ms, static_cast<double>(kStopBoundMs));

  // The listener is closed: a new request fails quickly instead of hanging.
  const ProbeOutcome after_stop = RunProbe(port, "/healthz", 500);
  EXPECT_FALSE(after_stop.ok) << "request after Stop() unexpectedly succeeded";
  EXPECT_FALSE(after_stop.timed_out) << "request after Stop() hung for 500 ms";
  server.Stop();  // still idempotent
}

TEST(HttpServerIoTest, LifecycleStartStopAndBindFailureSemantics) {
  // Stop before Start is safe, and Start after Stop works; repeated Stop is idempotent.
  for (const HttpIoBackend backend : {HttpIoBackend::kEpoll, HttpIoBackend::kBlocking}) {
    SCOPED_TRACE(static_cast<int>(backend));
    const int port = PickFreeLoopbackPort();
    ASSERT_GT(port, 0);
    HttpServer server{port, MakeOptions(backend, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
    RouteHealth(&server);
    server.Stop();
    server.Stop();  // safe before Start

    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;
    ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "ok\n");

    // Duplicate Start while running fails and leaves the running server untouched.
    std::string duplicate_error;
    EXPECT_FALSE(server.Start(&duplicate_error));
    EXPECT_FALSE(duplicate_error.empty()) << "duplicate Start should report an error";
    probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "ok\n");

    server.Stop();
    server.Stop();  // repeated Stop after a running server

    // Start after Stop rebinds the same port and serves again.
    error.clear();
    ASSERT_TRUE(server.Start(&error)) << error;
    probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "ok\n");
    server.Stop();
  }

  // A never-started server is safe to destroy.
  {
    HttpServer never_started{PickFreeLoopbackPort()};
    RouteHealth(&never_started);
  }

  // Occupied port: Start fails with the historical error text; once the port is released,
  // the same server object can Start successfully.
  {
    const int port = PickFreeLoopbackPort();
    ASSERT_GT(port, 0);
    UniqueFd occupier = ListenOnLoopback(port);
    ASSERT_TRUE(occupier) << "failed to occupy port " << port << ": " << std::strerror(errno);
    const std::string expected_error = "cannot bind metrics port " + std::to_string(port);

    HttpServer blocking_server{
        port, MakeOptions(HttpIoBackend::kBlocking, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
    RouteHealth(&blocking_server);
    std::string error;
    EXPECT_FALSE(blocking_server.Start(&error));
    EXPECT_EQ(error, expected_error);

    HttpServer epoll_server{
        port, MakeOptions(HttpIoBackend::kEpoll, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
    RouteHealth(&epoll_server);
    error.clear();
    EXPECT_FALSE(epoll_server.Start(&error));
    EXPECT_EQ(error, expected_error);

    occupier.Reset();
    error.clear();
    ASSERT_TRUE(epoll_server.Start(&error)) << error;
    ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "ok\n");
    epoll_server.Stop();

    error.clear();
    ASSERT_TRUE(blocking_server.Start(&error)) << error;
    probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "ok\n");
    blocking_server.Stop();
  }
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
