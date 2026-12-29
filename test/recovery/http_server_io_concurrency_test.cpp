//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server_io_concurrency_test.cpp
//
// Tests cover slow-client isolation (with stronger variants), concurrent normal connections and Route() rewrites.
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

TEST(HttpServerIoTest, SlowClientHeldWhileTenSequentialProbesSucceedThenReceivesOwnResponse) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{
      port, MakeOptions(HttpIoBackend::kAuto, std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  ConnectResult slow_a = ConnectLoopback(port, kProbeTimeoutMs);
  ASSERT_TRUE(slow_a.fd) << "slow client connect failed: " << std::strerror(slow_a.error);
  ASSERT_TRUE(SendAll(slow_a.fd.Get(), kPartialRequest));
  SleepMs(100);  // A is accepted and waiting for the rest of its header.

  double max_probe_ms = 0.0;
  int succeeded = 0;
  for (int i = 0; i < 10; ++i) {
    const ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    max_probe_ms = std::max(max_probe_ms, probe.elapsed_ms);
    EXPECT_FALSE(probe.timed_out) << "probe " << i << " timed out after " << probe.elapsed_ms << " ms";
    EXPECT_TRUE(probe.ok) << "probe " << i << ": " << probe.error << "\nraw response:\n" << probe.raw;
    EXPECT_EQ(probe.response.status, 200) << "probe " << i;
    EXPECT_EQ(probe.response.body, "ok\n") << "probe " << i;
    EXPECT_LE(probe.elapsed_ms, static_cast<double>(kProbeTimeoutMs)) << "probe " << i;
    if (probe.ok && probe.response.status == 200 && probe.response.body == "ok\n") {
      ++succeeded;
    }
  }
  RecordProperty("probesSucceeded", std::to_string(succeeded));
  RecordProperty("maxProbeElapsedMs", std::to_string(max_probe_ms));
  std::cout << "[ INFO ] SlowClientHeldWhileTenSequentialProbesSucceed: succeeded=" << succeeded
            << "/10 max_probe_ms=" << max_probe_ms << std::endl;
  EXPECT_EQ(succeeded, 10);

  // A is still within its header deadline: completing it must produce A's own response.
  ASSERT_TRUE(SendAll(slow_a.fd.Get(), "\r\n\r\n")) << "failed to complete slow header: " << std::strerror(errno);
  const RecvResult received = RecvUntilEof(slow_a.fd.Get(), kProbeTimeoutMs);
  EXPECT_EQ(HealthRecvError(received), "") << "raw response:\n" << received.data;
  slow_a.fd.Reset();

  const ProbeOutcome after = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(after.ok) << after.error << "\nraw response:\n" << after.raw;
  EXPECT_EQ(after.response.status, 200);
  EXPECT_EQ(after.response.body, "ok\n");
  server.Stop();
}

#if defined(__linux__)

TEST(HttpServerIoTest, ConcurrentNormalConnectionsAllSucceed) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  for (const int concurrency : {16, 64}) {
    SCOPED_TRACE(concurrency);
    const std::vector<ProbeOutcome> outcomes = RunConcurrentHealthProbes(port, concurrency, 5000);
    const ProbeSummary summary = SummarizeHealthProbes(outcomes);
    RecordProperty("concurrency" + std::to_string(concurrency) + "MaxElapsedMs",
                   std::to_string(summary.max_elapsed_ms));
    std::cout << "[ INFO ] ConcurrentNormalConnectionsAllSucceed: concurrency=" << concurrency
              << " failures=" << summary.failures << " max_elapsed_ms=" << summary.max_elapsed_ms << std::endl;
    EXPECT_EQ(summary.failures, 0) << "concurrency=" << concurrency << " first failure: " << summary.first_failure;
  }
  server.Stop();
}

namespace {

auto RouteCounterRewrites(HttpServer *server, int rewrites, std::atomic<bool> *writer_done) -> void {
  for (int i = 1; i <= rewrites; ++i) {
    server->Route("/counter", [i]() { return HttpResponse{200, "v" + std::to_string(i) + "\n"}; });
    if (i % 10 == 0) {
      std::this_thread::yield();
    }
  }
  writer_done->store(true, std::memory_order_release);
}

auto IsPlausibleCounterBody(const std::string &body, int max_value) -> bool {
  if (body.size() < 3 || body.front() != 'v' || body.back() != '\n' || body.size() > 5) {
    return false;
  }
  const std::string digits = body.substr(1, body.size() - 2);
  for (const char c : digits) {
    if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
      return false;
    }
  }
  const int value = std::stoi(digits);
  return value >= 0 && value <= max_value;
}

auto RunCounterClient(int port, int client, int max_iterations, const std::atomic<bool> *writer_done, int rewrites,
                      FailureRecorder *failures) -> void {
  for (int i = 0; i < max_iterations; ++i) {
    if (i >= 20 && writer_done->load(std::memory_order_acquire)) {
      break;
    }
    const ProbeOutcome probe = RunProbe(port, "/counter", 2000);
    const bool valid =
        probe.ok && probe.response.status == 200 && IsPlausibleCounterBody(probe.response.body, rewrites);
    if (!valid) {
      failures->Fail("client " + std::to_string(client) + " iter " + std::to_string(i) + ": " + probe.error +
                     " status=" + std::to_string(probe.response.status) + " body=" + probe.response.body +
                     " raw=" + probe.raw);
    }
  }
}

}  // namespace

TEST(HttpServerIoTest, ConcurrentRouteRewritesKeepServingValidResponses) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000})};
  server.Route("/counter", []() { return HttpResponse{200, "v0\n"}; });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  constexpr int kRewrites = 200;
  constexpr int kClientIterations = 200;
  std::atomic<bool> writer_done{false};
  FailureRecorder failures;
  std::thread writer(RouteCounterRewrites, &server, kRewrites, &writer_done);
  std::vector<std::thread> clients;
  for (int client = 0; client < 2; ++client) {
    clients.emplace_back(RunCounterClient, port, client, kClientIterations, &writer_done, kRewrites, &failures);
  }
  writer.join();
  for (auto &client : clients) {
    client.join();
  }
  EXPECT_EQ(failures.Count(), 0) << failures.First();

  const ProbeOutcome final_probe = RunProbe(port, "/counter", kProbeTimeoutMs);
  ASSERT_TRUE(final_probe.ok) << final_probe.error;
  EXPECT_EQ(final_probe.response.status, 200);
  EXPECT_EQ(final_probe.response.body, "v" + std::to_string(kRewrites) + "\n");
  const ProbeOutcome health = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(health.ok) << health.error;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");
  server.Stop();
}

#endif  // defined(__linux__)

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
