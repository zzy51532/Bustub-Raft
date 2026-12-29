//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server_io_test.cpp
//
// replication::HttpServer I/O 隔离与 Stop() 的基线测试。更完整的 I/O 测试矩阵位于
// http_server_io_{functional,concurrency,limits,lifecycle}_test.cpp。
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

TEST(HttpServerIoTest, NormalRequestWorks) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0) << "failed to reserve a free loopback port";
  HttpServer server{port};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
  RecordProperty("elapsedMs", std::to_string(probe.elapsed_ms));
  std::cout << "[ INFO ] NormalRequestWorks: status=" << probe.response.status << " elapsed_ms=" << probe.elapsed_ms
            << " ok=" << (probe.ok ? "true" : "false") << " error=" << (probe.error.empty() ? "<none>" : probe.error)
            << std::endl;

  EXPECT_FALSE(probe.timed_out) << "probe timed out after " << probe.elapsed_ms << " ms";
  EXPECT_TRUE(probe.ok) << "probe failed: " << probe.error << "\nraw response:\n" << probe.raw;
  EXPECT_EQ(probe.response.status, 200);
  EXPECT_EQ(probe.response.body, "ok\n");
  EXPECT_TRUE(probe.raw.find("\r\n\r\n") != std::string::npos) << "missing header terminator";
  const auto header = [&probe](const std::string &name) -> std::string {
    const auto it = probe.response.headers.find(name);
    return it == probe.response.headers.end() ? "<missing>" : it->second;
  };
  EXPECT_EQ(header("content-type"), "text/plain; version=0.0.4");
  EXPECT_EQ(header("content-length"), "3");
  EXPECT_EQ(header("connection"), "close");

  server.Stop();
}

TEST(HttpServerIoTest, SlowClientDoesNotBlockHealthProbe) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0) << "failed to reserve a free loopback port";
  HttpServer server{port};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // 客户端 A：只发送不完整的请求头，并保持连接不关闭。
  ConnectResult slow_a = ConnectLoopback(port, kProbeTimeoutMs);
  ASSERT_TRUE(slow_a.fd) << "slow client connect failed: " << std::strerror(slow_a.error);
  ASSERT_TRUE(SendAll(slow_a.fd.Get(), kPartialRequest)) << "failed to send partial header: " << std::strerror(errno);
  // 超过两个 100 ms 的监听轮询周期：服务端已 accept A，并阻塞在读它的请求头上。
  std::this_thread::sleep_for(std::chrono::milliseconds(kSettleMs));

  // 客户端 B：在 A 仍被挂起时发送完整的 /healthz 请求（接收预算 1000 ms）。
  const ProbeOutcome probe_b = RunProbe(port, "/healthz", kProbeTimeoutMs);
  RecordProperty("bProbeElapsedMs", std::to_string(probe_b.elapsed_ms));
  RecordProperty("bProbeOk", probe_b.ok ? "true" : "false");
  RecordProperty("bProbeTimedOut", probe_b.timed_out ? "true" : "false");
  std::cout << "[ INFO ] SlowClientDoesNotBlockHealthProbe: client B elapsed_ms=" << probe_b.elapsed_ms
            << " ok=" << (probe_b.ok ? "true" : "false") << " timed_out=" << (probe_b.timed_out ? "true" : "false")
            << " status=" << probe_b.response.status << " error=" << (probe_b.error.empty() ? "<none>" : probe_b.error)
            << std::endl;

  EXPECT_FALSE(probe_b.timed_out) << "client B timed out after " << probe_b.elapsed_ms
                                  << " ms while slow client A held a partial request";
  EXPECT_TRUE(probe_b.ok) << "client B did not get a complete valid /healthz response in " << probe_b.elapsed_ms
                          << " ms: " << probe_b.error << "\nraw response:\n"
                          << probe_b.raw;
  EXPECT_EQ(probe_b.response.status, 200);
  EXPECT_EQ(probe_b.response.body, "ok\n");

  // 在请求服务端恢复或调用 Stop() 之前，务必先关闭 A。
  slow_a.fd.Reset();

  bool recovered = false;
  int attempts = 0;
  double recovery_ms = 0.0;
  for (int attempt = 1; attempt <= 5 && !recovered; ++attempt) {
    attempts = attempt;
    const ProbeOutcome recovery = RunProbe(port, "/healthz", 2000);
    recovery_ms = recovery.elapsed_ms;
    recovered = recovery.ok && recovery.response.status == 200 && recovery.response.body == "ok\n";
    if (!recovered) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  RecordProperty("recoveryAttempts", std::to_string(attempts));
  RecordProperty("recoveryElapsedMs", std::to_string(recovery_ms));
  std::cout << "[ INFO ] SlowClientDoesNotBlockHealthProbe: recovery_after_closing_A recovered="
            << (recovered ? "true" : "false") << " attempts=" << attempts << " elapsed_ms=" << recovery_ms << std::endl;
  EXPECT_TRUE(recovered) << "no valid /healthz response after closing slow client A (attempts=" << attempts << ")";

  server.Stop();
}

TEST(HttpServerIoTest, StopReturnsWithinBoundWithSlowClient) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0) << "failed to reserve a free loopback port";
  HttpServer server{port};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // 保持一个不完整请求不关闭，使基线监听线程阻塞在 HandleOne() 内。
  ConnectResult slow_a = ConnectLoopback(port, kProbeTimeoutMs);
  ASSERT_TRUE(slow_a.fd) << "slow client connect failed: " << std::strerror(slow_a.error);
  ASSERT_TRUE(SendAll(slow_a.fd.Get(), kPartialRequest)) << "failed to send partial header: " << std::strerror(errno);
  std::this_thread::sleep_for(std::chrono::milliseconds(kSettleMs));

  std::atomic<bool> stop_returned{false};
  std::atomic<std::int64_t> stop_elapsed_us{-1};
  std::thread stopper([&server, &stop_returned, &stop_elapsed_us]() {
    const auto start = Clock::now();
    server.Stop();
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    stop_elapsed_us.store(elapsed, std::memory_order_release);
    stop_returned.store(true, std::memory_order_release);
  });

  const auto wait_start = Clock::now();
  const auto deadline = wait_start + std::chrono::milliseconds(kStopBoundMs);
  while (!stop_returned.load(std::memory_order_acquire) && Clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const bool returned_with_slow_client = stop_returned.load(std::memory_order_acquire);
  const double waited_ms = SteadyMsSince(wait_start);

  // 断言前先清理：关闭 A（解除阻塞基线服务端），然后 join stopper 线程。
  slow_a.fd.Reset();
  if (stopper.joinable()) {
    stopper.join();
  }

  const double stop_ms = static_cast<double>(stop_elapsed_us.load(std::memory_order_acquire)) / 1000.0;
  RecordProperty("stopReturnedWithSlowClient", returned_with_slow_client ? "true" : "false");
  RecordProperty("stopElapsedMs", std::to_string(stop_ms));
  RecordProperty("waitBeforeClosingSlowClientMs", std::to_string(waited_ms));
  std::cout << "[ INFO ] StopReturnsWithinBoundWithSlowClient: returned_without_closing_A="
            << (returned_with_slow_client ? "true" : "false") << " wait_ms=" << waited_ms
            << " stop_elapsed_ms=" << stop_ms << std::endl;

  EXPECT_TRUE(returned_with_slow_client) << "HttpServer::Stop() did not return within " << kStopBoundMs
                                         << " ms while slow client A was held; waited " << waited_ms
                                         << " ms before closing A; Stop() completed in " << stop_ms << " ms";
  EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
  EXPECT_FALSE(stopper.joinable()) << "Stop() thread is still joinable after cleanup";
  EXPECT_LE(stop_ms, static_cast<double>(kStopBoundMs))
      << "Stop() took " << stop_ms << " ms while slow client A was held (bound " << kStopBoundMs << " ms)";
}

TEST(HttpServerIoTest, StopWithoutActiveConnectionsIsBounded) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0) << "failed to reserve a free loopback port";
  HttpServer server{port};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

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
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  const bool returned_in_bound = stop_returned.load(std::memory_order_acquire);
  if (stopper.joinable()) {
    stopper.join();
  }
  const double stop_ms = static_cast<double>(stop_elapsed_us.load(std::memory_order_acquire)) / 1000.0;
  RecordProperty("stopElapsedMs", std::to_string(stop_ms));
  std::cout << "[ INFO ] StopWithoutActiveConnectionsIsBounded: returned_in_bound="
            << (returned_in_bound ? "true" : "false") << " stop_elapsed_ms=" << stop_ms << std::endl;

  EXPECT_TRUE(returned_in_bound) << "Stop() without active connections did not finish within " << kStopBoundMs
                                 << " ms (measured " << stop_ms << " ms)";
  EXPECT_LE(stop_ms, static_cast<double>(kStopBoundMs));
  EXPECT_FALSE(stopper.joinable()) << "Stop() thread is still joinable after cleanup";

  // 重复 Stop() 必须安全；下面的析构函数还会再调用一次。
  const auto second_start = Clock::now();
  server.Stop();
  const double second_ms = SteadyMsSince(second_start);
  RecordProperty("secondStopElapsedMs", std::to_string(second_ms));
  EXPECT_LE(second_ms, static_cast<double>(kStopBoundMs));
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
