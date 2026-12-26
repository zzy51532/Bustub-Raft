//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server_io_functional_test.cpp
//
// T01-T05, T07 and T08: HTTP wire-format parity, routing, header framing and early-close robustness.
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

namespace {

/**
 * Connect for the tight connect/close loops below. The server intentionally keeps the original
 * listen(..., 8) accept backlog; under sanitizer/coverage instrumentation a rapid burst can
 * temporarily fill it and a blocking connect with SO_SNDTIMEO then reports EINPROGRESS.
 * Retry a few short attempts and let the event loop drain instead of treating that as failure.
 */
auto ConnectWithBacklogRetry(int port) -> ConnectResult {
  constexpr int kAttemptTimeoutMs = 200;
  constexpr int kMaxAttempts = 5;
  constexpr int kRetrySleepMs = 20;
  ConnectResult connection;
  for (int attempt = 0; attempt < kMaxAttempts && !connection.fd; ++attempt) {
    connection = ConnectLoopback(port, kAttemptTimeoutMs);
    if (!connection.fd) {
      SleepMs(kRetrySleepMs);
    }
  }
  return connection;
}

}  // namespace

TEST(HttpServerIoTest, NormalResponseMatchesExactWireFormat) {
  for (const HttpIoBackend backend : BackendsUnderTest()) {
    SCOPED_TRACE(static_cast<int>(backend));
    const int port = PickFreeLoopbackPort();
    ASSERT_GT(port, 0);
    HttpServer server{port, MakeOptions(backend, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
    RouteHealth(&server);
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;

    const ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
    const std::string expected =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; version=0.0.4\r\n"
        "Content-Length: 3\r\n"
        "Connection: close\r\n"
        "\r\n"
        "ok\n";
    EXPECT_EQ(probe.raw, expected);
    server.Stop();
  }
}

TEST(HttpServerIoTest, Custom503RouteKeepsStatusLineAndBody) {
  const std::string body = "custom failure body\n";
  for (const HttpIoBackend backend : BackendsUnderTest()) {
    SCOPED_TRACE(static_cast<int>(backend));
    const int port = PickFreeLoopbackPort();
    ASSERT_GT(port, 0);
    HttpServer server{port, MakeOptions(backend, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
    server.Route("/fail", [body]() { return HttpResponse{503, body}; });
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;

    const ProbeOutcome probe = RunProbe(port, "/fail", kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
    EXPECT_EQ(probe.response.status, 503);
    EXPECT_EQ(probe.response.body, body);
    EXPECT_EQ(probe.raw.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0u) << "raw response:\n" << probe.raw;
    EXPECT_EQ(HeaderValue(probe.response, "content-type"), "text/plain; version=0.0.4");
    EXPECT_EQ(HeaderValue(probe.response, "content-length"), std::to_string(body.size()));
    EXPECT_EQ(HeaderValue(probe.response, "connection"), "close");
    server.Stop();
  }
}

TEST(HttpServerIoTest, UnknownRouteUsesHistoricalWireFormat) {
  for (const HttpIoBackend backend : BackendsUnderTest()) {
    SCOPED_TRACE(static_cast<int>(backend));
    const int port = PickFreeLoopbackPort();
    ASSERT_GT(port, 0);
    HttpServer server{port, MakeOptions(backend, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
    RouteHealth(&server);
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;

    // The historical implementation kept a 404 marker internally but serialized every
    // non-200 status as "503 Service Unavailable"; the wire format below is the baseline.
    const ProbeOutcome missing = RunProbe(port, "/nope", kProbeTimeoutMs);
    ASSERT_TRUE(missing.ok) << missing.error << "\nraw response:\n" << missing.raw;
    EXPECT_EQ(missing.response.status, 503);
    EXPECT_EQ(missing.response.body, "not found\n");
    EXPECT_EQ(missing.raw.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0u) << "raw response:\n" << missing.raw;
    EXPECT_EQ(HeaderValue(missing.response, "content-type"), "text/plain; version=0.0.4");
    EXPECT_EQ(HeaderValue(missing.response, "content-length"), "10");
    EXPECT_EQ(HeaderValue(missing.response, "connection"), "close");

    const ProbeOutcome known = RunProbe(port, "/healthz", kProbeTimeoutMs);
    ASSERT_TRUE(known.ok) << known.error;
    EXPECT_EQ(known.response.status, 200);
    EXPECT_EQ(known.response.body, "ok\n");
    server.Stop();
  }
}

namespace {

auto HandleRoot() -> HttpResponse { return HttpResponse{200, "root\n"}; }

auto RunNonGetRequestsWithRootRoute(HttpIoBackend backend, const std::vector<std::string> &requests) -> void {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeOptions(backend, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
  server.Route("/", HandleRoot);
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // Non-GET requests (and non-request garbage) map to path "/", so the root handler answers.
  for (const std::string &request : requests) {
    const ProbeOutcome probe = RunRawRequest(port, request, kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << "request: " << request << "\nerror: " << probe.error << "\nraw response:\n" << probe.raw;
    EXPECT_EQ(probe.response.status, 200) << "request: " << request;
    EXPECT_EQ(probe.response.body, "root\n") << "request: " << request;
  }

  // A real GET still selects the route by its path.
  const ProbeOutcome health = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(health.ok) << health.error;
  EXPECT_EQ(health.response.status, 200);
  EXPECT_EQ(health.response.body, "ok\n");
  server.Stop();
}

auto RunNonGetRequestWithoutRootRoute(HttpIoBackend backend, const std::string &request) -> void {
  // Without a "/" route, non-GET requests fall through to the not-found wire response.
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeOptions(backend, std::chrono::milliseconds{5000}, std::chrono::milliseconds{5000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const ProbeOutcome probe = RunRawRequest(port, request, kProbeTimeoutMs);
  ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
  EXPECT_EQ(probe.response.status, 503);
  EXPECT_EQ(probe.response.body, "not found\n");
  server.Stop();
}

}  // namespace

TEST(HttpServerIoTest, NonGetRequestsUseRootPathSemantics) {
  const std::vector<std::string> non_get_requests = {
      "POST /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 0\r\n\r\n",
      "HEAD /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
      "garbage\r\n\r\n",
  };
  for (const HttpIoBackend backend : BackendsUnderTest()) {
    SCOPED_TRACE(static_cast<int>(backend));
    RunNonGetRequestsWithRootRoute(backend, non_get_requests);
    RunNonGetRequestWithoutRootRoute(backend, non_get_requests.front());
  }
}

TEST(HttpServerIoTest, FragmentedAndCoalescedHeadersRespondOnlyAfterTerminator) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{
      port, MakeOptions(HttpIoBackend::kAuto, std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const std::string full = "GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Pad: 0123456789abcdef\r\n\r\n";

  // 1) Header without the blank line: no response and no close until the terminator arrives.
  {
    ConnectResult connection = ConnectLoopback(port, kProbeTimeoutMs);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SetTcpNoDelay(connection.fd.Get()));
    const std::string prefix = full.substr(0, full.size() - 2);  // complete lines, no blank line
    ASSERT_EQ(prefix.find("\r\n\r\n"), std::string::npos);
    ASSERT_TRUE(SendAll(connection.fd.Get(), prefix));
    EXPECT_TRUE(WaitForNoReadable(connection.fd.Get(), 80))
        << "server answered before the blank line completed the header";
    ASSERT_TRUE(SendAll(connection.fd.Get(), "\r\n"));
    const RecvResult received = RecvUntilEof(connection.fd.Get(), kProbeTimeoutMs);
    EXPECT_EQ(HealthRecvError(received), "") << "raw response:\n" << received.data;
  }

  // 2) One byte per send with TCP_NODELAY; the final byte is withheld to prove no early routing.
  {
    ConnectResult connection = ConnectLoopback(port, kProbeTimeoutMs);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SetTcpNoDelay(connection.fd.Get()));
    for (std::size_t i = 0; i + 1 < full.size(); ++i) {
      ASSERT_TRUE(SendAll(connection.fd.Get(), std::string_view(full).substr(i, 1)));
      if (i % 8 == 0) {
        SleepMs(1);
      }
    }
    EXPECT_TRUE(WaitForNoReadable(connection.fd.Get(), 80))
        << "server answered after " << (full.size() - 1) << " header bytes without the final newline";
    ASSERT_TRUE(SendAll(connection.fd.Get(), std::string_view(full).substr(full.size() - 1)));
    const RecvResult received = RecvUntilEof(connection.fd.Get(), kProbeTimeoutMs);
    EXPECT_EQ(HealthRecvError(received), "") << "raw response:\n" << received.data;
  }

  // 3) Arbitrary chunk boundaries (some chunks split CRLF pairs), then read the response.
  {
    ConnectResult connection = ConnectLoopback(port, kProbeTimeoutMs);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SetTcpNoDelay(connection.fd.Get()));
    const std::size_t cuts[] = {3, 11, 12, 30, 31, 45};
    std::size_t offset = 0;
    for (const std::size_t cut : cuts) {
      if (cut <= offset || cut >= full.size()) {
        continue;
      }
      ASSERT_TRUE(SendAll(connection.fd.Get(), std::string_view(full).substr(offset, cut - offset)));
      offset = cut;
      SleepMs(2);
    }
    ASSERT_TRUE(SendAll(connection.fd.Get(), std::string_view(full).substr(offset)));
    const RecvResult received = RecvUntilEof(connection.fd.Get(), kProbeTimeoutMs);
    EXPECT_EQ(HealthRecvError(received), "") << "raw response:\n" << received.data;
  }

  // 4) The whole header in one send (coalesced path).
  {
    const ProbeOutcome probe = RunRawRequest(port, full, kProbeTimeoutMs);
    ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
    EXPECT_EQ(probe.response.status, 200);
    EXPECT_EQ(probe.response.body, "ok\n");
  }

  server.Stop();
}

TEST(HttpServerIoTest, EarlyEofAndIncompleteRequestsCloseSafely) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{
      port, MakeOptions(HttpIoBackend::kAuto, std::chrono::milliseconds{5000}, std::chrono::milliseconds{2000})};
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // Connect-and-close with no bytes sent.
  for (int i = 0; i < 10; ++i) {
    ConnectResult connection = ConnectWithBacklogRetry(port);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    connection.fd.Reset();
    SleepMs(5);
  }

  // Connect, half-close immediately: the server drops the connection without a response.
  {
    ConnectResult connection = ConnectWithBacklogRetry(port);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_EQ(::shutdown(connection.fd.Get(), SHUT_WR), 0);
    const RecvResult received = RecvUntilEof(connection.fd.Get(), kProbeTimeoutMs);
    EXPECT_FALSE(received.timed_out);
    EXPECT_TRUE(received.eof) << std::strerror(received.error);
    EXPECT_TRUE(received.data.empty()) << "unexpected response: " << received.data;
  }

  // Half a request line, then half-close: still dropped silently.
  {
    ConnectResult connection = ConnectWithBacklogRetry(port);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SendAll(connection.fd.Get(), "GET /healthz HTTP/1.1\r\nHost: 127.0"));
    ASSERT_EQ(::shutdown(connection.fd.Get(), SHUT_WR), 0);
    const RecvResult received = RecvUntilEof(connection.fd.Get(), kProbeTimeoutMs);
    EXPECT_FALSE(received.timed_out);
    EXPECT_TRUE(received.eof) << std::strerror(received.error);
    EXPECT_TRUE(received.data.empty()) << "unexpected response: " << received.data;
  }

  // Partial header then hard close, repeated; the event loop must reap every entry.
  for (int i = 0; i < 10; ++i) {
    ConnectResult connection = ConnectWithBacklogRetry(port);
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SendAll(connection.fd.Get(), kPartialRequest));
    connection.fd.Reset();
    SleepMs(5);
  }
  SleepMs(50);

  const ProbeOutcome probe = RunProbe(port, "/healthz", kProbeTimeoutMs);
  ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
  EXPECT_EQ(probe.response.status, 200);
  EXPECT_EQ(probe.response.body, "ok\n");
  server.Stop();
}

TEST(HttpServerIoTest, ClientClosingBeforeReadingDoesNotBreakServer) {
  const int port = PickFreeLoopbackPort();
  ASSERT_GT(port, 0);
  HttpServer server{port, MakeOptions(HttpIoBackend::kAuto, std::chrono::milliseconds{5000},
                                      std::chrono::milliseconds{2000}, 128, 256 * 1024)};
  const std::string blob(200 * 1024, 'b');
  server.Route("/blob", [blob]() { return HttpResponse{200, blob}; });
  RouteHealth(&server);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const std::string large_request = "GET /blob HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  const std::string health_request = "GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  for (int i = 0; i < 20; ++i) {
    ConnectResult connection;
    for (int attempt = 0; attempt < 5 && !connection.fd; ++attempt) {
      connection = ConnectLoopback(port, 200, 4096);
      if (!connection.fd) {
        SleepMs(10);
      }
    }
    ASSERT_TRUE(connection.fd) << std::strerror(connection.error);
    ASSERT_TRUE(SetLingerReset(connection.fd.Get()));
    ASSERT_TRUE(SendAll(connection.fd.Get(), (i % 2 == 0) ? large_request : health_request));
    // RST with unread response data pending: the server's send() must fail without SIGPIPE
    // killing the process, and without wedging the event loop.
    connection.fd.Reset();
    // The server keeps the original listen(..., 8) backlog; pace this client so the burst
    // does not overflow the accept queue before the event loop gets scheduled.
    SleepMs(5);
  }
  SleepMs(80);

  const ProbeOutcome probe = RunProbe(port, "/healthz", 2000);
  ASSERT_TRUE(probe.ok) << probe.error << "\nraw response:\n" << probe.raw;
  EXPECT_EQ(probe.response.status, 200);
  EXPECT_EQ(probe.response.body, "ok\n");
  server.Stop();
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
