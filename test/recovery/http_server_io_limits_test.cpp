//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server_io_limits_test.cpp
//
// 覆盖请求头大小边界、请求头/写超时、待写输出上限以及连接数限制。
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

TEST(HttpServerIoTest, HeaderSizeBoundaryIsInclusiveForEpollBackend) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  for (const std::size_t size : {std::size_t{8191}, std::size_t{8192}}) {
    SCOPED_TRACE(size);
    const std::string request = MakeSizedHealthzHeader(size);
    ASSERT_EQ(request.size(), size);
    ASSERT_EQ(request.find("\r\n\r\n"), size - 4) << "terminator must end exactly at the size boundary";
    const ProbeOutcome probe = RunRawRequest(port, request, 2000);
    ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "ok\n");
    EXPECT_EQ(probe.raw.size(), WireSizeForOkBody(3));
  }

  // 缓冲 8192 字节但始终没有终止符：确定返回超限 503，然后关闭连接。
  {
    const std::string oversized = MakeSizedHealthzHeader(8193);
    ASSERT_EQ(oversized.size(), 8193u);
    ASSERT_EQ(oversized.find("\r\n\r\n"), 8189u);
    const std::string first_8192 = oversized.substr(0, 8192);
    ASSERT_EQ(first_8192.find("\r\n\r\n"), std::string::npos);
    ConnectResult connection = ConnectLoopback(port, 2000);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SendAll(connection.fd.Get(), first_8192));
    const RecvResult received = RecvUntilEof(connection.fd.Get(), 2000);
    EXPECT_FALSE(received.timed_out);
    ASSERT_TRUE(received.eof) << std::strerror(received.error);
    const ParsedResponse parsed = ParseResponse(received.data);
    ASSERT_TRUE(parsed.ok) << parsed.error << "\nraw response:\n" << received.data;
    EXPECT_EQ(parsed.status, 503);
    EXPECT_EQ(parsed.body, "request header too large\n");
    EXPECT_EQ(HeaderValue(parsed, "content-length"), "25");
    EXPECT_EQ(received.data.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0u);
  }

  // 一次调用发送完整的 8193 字节：请求必须被拒绝。如果 503 没有因 close() 的 RST 丢失，
  // 响应体必须与超限提示完全一致；否则连接必须直接关闭，且绝不能
  // 返回正常的 200 响应（还有未读尾部字节时 close() 可能发出 RST）。
  {
    const ProbeOutcome probe = RunRawRequest(port, MakeSizedHealthzHeader(8193), 2000);
    if (probe.ok) {
      EXPECT_EQ(probe.response.status, 503) << "raw response:\n" << probe.raw;
      EXPECT_EQ(probe.response.body, "request header too large\n") << "raw response:\n" << probe.raw;
    } else {
      EXPECT_FALSE(probe.timed_out) << "oversized request hung";
      EXPECT_TRUE(probe.eof || probe.recv_error != 0) << probe.error;
      EXPECT_EQ(probe.raw.find("200 OK"), std::string::npos)
          << "oversized request was answered normally: " << probe.raw;
    }
  }

  // 两次超限拒绝之后服务仍完全可用。
  const ProbeOutcome health = RunProbe(port, "/healthz", 2000);
  ASSERT_TRUE(health.ok) << health.error << "\nraw response:\n" << health.raw;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");
  server.Stop();
}

TEST(HttpServerIoTest, HeaderTimeoutClosesSilentPartialAndTricklingConnections) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  constexpr int kHeaderTimeoutMs = 200;
  constexpr int kBoundMs = 2000;
  HttpServer server{port,
                    MakeEpollOptions(std::chrono::milliseconds{kHeaderTimeoutMs}, std::chrono::milliseconds{2000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // 静默连接：截止时间从 accept 时开始计算；不发送任何数据即关闭。
  {
    ConnectResult connection = ConnectLoopback(port, kBoundMs);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    const auto start = Clock::now();
    const RecvResult received = RecvUntilEof(connection.fd.Get(), kBoundMs);
    const double elapsed_ms = SteadyMsSince(start);
    RecordProperty("silentCloseMs", std::to_string(elapsed_ms));
    std::cout << "[ INFO ] HeaderTimeout silent close_ms=" << elapsed_ms << std::endl;
    EXPECT_FALSE(received.timed_out) << "silent connection not closed within " << kBoundMs << " ms";
    EXPECT_TRUE(received.eof) << std::strerror(received.error);
    EXPECT_TRUE(received.data.empty()) << "unexpected data: " << received.data;
    EXPECT_LE(elapsed_ms, static_cast<double>(kBoundMs));
  }
  // 不完整的请求头：仍是同一个固定截止时间；不返回响应，直接关闭。
  {
    ConnectResult connection = ConnectLoopback(port, kBoundMs);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SendAll(connection.fd.Get(), kPartialRequest));
    const auto start = Clock::now();
    const RecvResult received = RecvUntilEof(connection.fd.Get(), kBoundMs);
    const double elapsed_ms = SteadyMsSince(start);
    RecordProperty("partialCloseMs", std::to_string(elapsed_ms));
    std::cout << "[ INFO ] HeaderTimeout partial close_ms=" << elapsed_ms << std::endl;
    EXPECT_FALSE(received.timed_out) << "partial connection not closed within " << kBoundMs << " ms";
    EXPECT_TRUE(received.eof) << std::strerror(received.error);
    EXPECT_TRUE(received.data.empty()) << "unexpected data: " << received.data;
    EXPECT_LE(elapsed_ms, static_cast<double>(kBoundMs));
  }
  // 逐字节滴流发送不能延长截止时间：12 个字节按 35 ms 间隔发送共耗时 420 ms，
  // 超过 200 ms 预算的两倍，因此滴流结束时连接必须已被关闭。
  {
    ConnectResult connection = ConnectLoopback(port, kBoundMs);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    const auto start = Clock::now();
    for (int i = 0; i < 12; ++i) {
      if (!SendAll(connection.fd.Get(), "X")) {
        break;
      }
      SleepMs(35);
    }
    const double trickle_ms = SteadyMsSince(start);
    const RecvResult received = RecvUntilEof(connection.fd.Get(), 1000);
    RecordProperty("trickleElapsedMs", std::to_string(trickle_ms));
    std::cout << "[ INFO ] HeaderTimeout trickle elapsed_ms=" << trickle_ms
              << " timed_out=" << (received.timed_out ? "true" : "false")
              << " eof=" << (received.eof ? "true" : "false") << " error=" << received.error << std::endl;
    EXPECT_FALSE(received.timed_out) << "trickling header kept the connection alive past the fixed deadline";
    EXPECT_TRUE(received.eof || received.error != 0) << "connection still open after trickling";
    EXPECT_TRUE(received.data.empty()) << "unexpected data: " << received.data;
  }
  const ProbeOutcome health = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(health.ok) << health.error;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");
  server.Stop();
}

TEST(HttpServerIoTest, WriteTimeoutClosesSlowReaderWithoutBlockingProbes) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  constexpr int kWriteTimeoutMs = 200;
  constexpr std::size_t kLargeBodyBytes = 8 * 1024 * 1024;
  HttpServer server{port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{kWriteTimeoutMs},
                                           128, 16 * 1024 * 1024)};
  const std::string large_body(kLargeBodyBytes, 'x');
  server.Route("/large", [large_body]() { return HttpResponse{200, large_body}; });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  ConnectResult slow_reader = ConnectLoopback(port, 5000, 4096);
  ASSERT_TRUE(slow_reader.fd) << std::strerror(slow_reader.error);
  const std::string large_request = "GET /large HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  ASSERT_TRUE(SendAll(slow_reader.fd.Get(), large_request));
  const auto request_sent = Clock::now();

  SleepMs(60);
  // 慢读取方卡住期间，正常探测仍必须及时完成。
  const ProbeOutcome during = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(during.ok) << during.error << "\nraw response:\n" << during.raw;
  EXPECT_EQ(during.response.status, 200);
  EXPECT_EQ(during.response.body, "ok\n");
  EXPECT_LE(during.elapsed_ms, static_cast<double>(kProbeTimeoutMs));

  // 等待超过写截止时间并留出余量，期间仍然不读取数据。
  const auto target = request_sent + std::chrono::milliseconds{kWriteTimeoutMs + 300};
  while (Clock::now() < target) {
    SleepMs(10);
  }

  const RecvResult received = RecvUntilEof(slow_reader.fd.Get(), 5000);
  const std::size_t full_wire_size = WireSizeForOkBody(kLargeBodyBytes);
  const std::string expected_header = "HTTP/1.1 200 OK\r\nContent-Type: text/plain; version=0.0.4\r\nContent-Length: " +
                                      std::to_string(kLargeBodyBytes) + "\r\nConnection: close\r\n\r\n";
  const std::string expected_wire = expected_header + large_body;
  RecordProperty("receivedBytes", std::to_string(received.data.size()));
  RecordProperty("fullWireBytes", std::to_string(full_wire_size));
  std::cout << "[ INFO ] WriteTimeout slow reader received_bytes=" << received.data.size()
            << " full_wire_bytes=" << full_wire_size << " timed_out=" << (received.timed_out ? "true" : "false")
            << " eof=" << (received.eof ? "true" : "false") << " error=" << received.error << std::endl;
  EXPECT_FALSE(received.timed_out) << "slow reader was not disconnected after the write timeout";
  EXPECT_TRUE(received.eof || received.error != 0) << "connection still open after the write timeout";
  EXPECT_LT(received.data.size(), full_wire_size)
      << "the whole 8 MiB response fit in kernel buffers; the write-timeout scenario was not exercised";
  EXPECT_LE(received.data.size(), expected_wire.size());
  if (!received.data.empty()) {
    EXPECT_EQ(expected_wire.compare(0, received.data.size(), received.data), 0)
        << "partial response is not a prefix of the expected wire bytes";
  }
  slow_reader.fd.Reset();

  const ProbeOutcome after = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(after.ok) << after.error << "\nraw response:\n" << after.raw;
  EXPECT_EQ(after.response.status, 200);
  EXPECT_EQ(after.response.body, "ok\n");
  server.Stop();
}

TEST(HttpServerIoTest, PendingOutputLimitReplacesOversizedResponseAndAllowsExactBoundary) {
  constexpr std::size_t kFitsBodyBytes = 2048;
  const std::size_t limit = WireSizeForOkBody(kFitsBodyBytes);
  {
    const int port = PickFreeLoopbackPort();
    ASSERT_GT(port, 0);
    HttpServer server{port,
                      MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000}, 128, limit)};
    const std::string fits_body(kFitsBodyBytes, 'a');
    const std::string over_body(kFitsBodyBytes + 1, 'b');
    server.Route("/fits", [fits_body]() { return HttpResponse{200, fits_body}; });
    server.Route("/over", [over_body]() { return HttpResponse{200, over_body}; });
    RouteHealth(&server);
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;

    // 响应头 + 响应体恰好等于上限时允许通过。
    const ProbeOutcome fits = RunProbe(port, "/fits", 2000);
    ASSERT_TRUE(fits.ok) << fits.error << "\nraw response:\n" << fits.raw;
    EXPECT_EQ(fits.response.status, 200);
    EXPECT_EQ(fits.response.body, fits_body);
    EXPECT_EQ(fits.raw.size(), limit);

    // 超出上限 1 个字节：整个响应会被替换为固定的小体积 503。
    const ProbeOutcome over = RunProbe(port, "/over", 2000);
    ASSERT_TRUE(over.ok) << over.error << "\nraw response:\n" << over.raw;
    EXPECT_EQ(over.response.status, 503);
    EXPECT_EQ(over.response.body, "response too large\n");
    EXPECT_EQ(over.raw.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0u);
    EXPECT_EQ(HeaderValue(over.response, "content-length"), "19");
    EXPECT_EQ(HeaderValue(over.response, "connection"), "close");

    const ProbeOutcome health = RunProbe(port, "/healthz", 2000);
    ASSERT_TRUE(health.ok) << health.error;
    EXPECT_EQ(health.response.status, 200);
    EXPECT_EQ(health.response.body, "ok\n");
    server.Stop();
  }
  {
    // limit 为 0 也是合法的：连 "ok\n" 也会被替换为不受上限约束的固定 503。
    const int port = PickFreeLoopbackPort();
    ASSERT_GT(port, 0);
    HttpServer server{port, MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000}, 128, 0)};
    RouteHealth(&server);
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;
    const ProbeOutcome probe = RunProbe(port, "/healthz", 2000);
    ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
    EXPECT_EQ(probe.response.status, 503);
    EXPECT_EQ(probe.response.body, "response too large\n");
    server.Stop();
  }
}

namespace {

auto OpenSlowHolder(int port, int timeout_ms) -> ConnectResult {
  ConnectResult holder = ConnectLoopback(port, timeout_ms);
  if (!holder.fd) {
    return holder;
  }
  if (!SendAll(holder.fd.Get(), kPartialRequest)) {
    holder.fd.Reset();
  }
  return holder;
}

auto CheckIdleExcessConnectionRejected(int port, int timeout_ms) -> void {
  ConnectResult excess = ConnectLoopback(port, timeout_ms);
  ASSERT_TRUE(excess.fd) << std::strerror(excess.error);
  const auto start = Clock::now();
  const RecvResult received = RecvUntilEof(excess.fd.Get(), timeout_ms);
  const double elapsed_ms = SteadyMsSince(start);
  const ParsedResponse parsed = ParseResponse(received.data);
  ::testing::Test::RecordProperty("idleRejectMs", std::to_string(elapsed_ms));
  EXPECT_FALSE(received.timed_out);
  ASSERT_TRUE(received.eof) << std::strerror(received.error);
  ASSERT_TRUE(parsed.ok) << parsed.error << "\nraw response:\n" << received.data;
  EXPECT_EQ(parsed.status, 503);
  EXPECT_EQ(parsed.body, "too many connections\n");
  EXPECT_EQ(received.data.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0u);
  EXPECT_LE(elapsed_ms, static_cast<double>(timeout_ms));
}

auto CheckRequestingExcessConnectionRejected(int port, int timeout_ms) -> void {
  const ProbeOutcome excess = RunProbe(port, "/healthz", timeout_ms);
  const bool got_503 = Is503WithBody(excess, "too many connections\n");
  ::testing::Test::RecordProperty("requestingExcessGot503", got_503 ? "true" : "false");
  EXPECT_TRUE(got_503 || RejectedWithout200(excess))
      << "excess connection was not rejected: ok=" << excess.ok << " error=" << excess.error << "\nraw response:\n"
      << excess.raw;
  EXPECT_FALSE(excess.timed_out);
}

auto CheckTwoSimultaneousHealthProbes(int port, int timeout_ms) -> void {
  const std::vector<ProbeOutcome> outcomes = RunConcurrentHealthProbes(port, 2, timeout_ms);
  const ProbeSummary summary = SummarizeHealthProbes(outcomes);
  EXPECT_EQ(summary.failures, 0) << "first failure: " << summary.first_failure;
}

}  // namespace

TEST(HttpServerIoTest, ConnectionLimitRejectsExcessAndReclaimsSlots) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port,
                    MakeEpollOptions(std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000}, 2, 256 * 1024)};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // 两个慢速占用连接占满两个槽位。
  ConnectResult holder_a = OpenSlowHolder(port, kProbeTimeoutMs);
  ASSERT_TRUE(holder_a.fd) << std::strerror(holder_a.error);
  ConnectResult holder_b = OpenSlowHolder(port, kProbeTimeoutMs);
  ASSERT_TRUE(holder_b.fd) << std::strerror(holder_b.error);
  SleepMs(100);

  // 空闲的第三个连接会收到简短 503；发送请求的连接同样会被拒绝。
  CheckIdleExcessConnectionRejected(port, kProbeTimeoutMs);
  CheckRequestingExcessConnectionRejected(port, kProbeTimeoutMs);

  // 释放一个占用连接；新的 /healthz 请求最终必须能拿到空出的槽位。
  holder_a.fd.Reset();
  const RetryOutcome recovery = RunHealthProbeWithRetry(port, kProbeTimeoutMs, 100);
  RecordProperty("recoveryAttempts", std::to_string(recovery.attempts));
  EXPECT_TRUE(recovery.ok) << "no /healthz success after freeing one slot (attempts=" << recovery.attempts << ")";

  // 不能泄漏槽位：B 仍占一个槽位，再新开一个占用连接填满另一个槽位后，
  // 新的空闲连接必须再次以 "too many connections" 被拒绝。
  ConnectResult holder_c = OpenSlowHolder(port, kProbeTimeoutMs);
  ASSERT_TRUE(holder_c.fd) << std::strerror(holder_c.error);
  SleepMs(80);
  CheckIdleExcessConnectionRejected(port, kProbeTimeoutMs);

  // 关闭两个占用连接后，两个槽位都必须被回收。
  holder_b.fd.Reset();
  holder_c.fd.Reset();
  const RetryOutcome drained = RunHealthProbeWithRetry(port, kProbeTimeoutMs, 100);
  ASSERT_TRUE(drained.ok) << "slots were not reclaimed after closing both holders (attempts=" << drained.attempts
                          << ")";
  SleepMs(20);

  // 上限为 2 时，两个同时发出的正常请求都能成功。
  CheckTwoSimultaneousHealthProbes(port, kProbeTimeoutMs);
  server.Stop();
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
