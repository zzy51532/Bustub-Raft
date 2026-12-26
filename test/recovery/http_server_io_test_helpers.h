//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server_io_test_helpers.h
//
// Shared helpers for the replication::HttpServer Phase 1 test matrix (T01-T21).
// POSIX-only header included by test/recovery/http_server_io*_test.cpp. It is not
// named *_test.cpp, so CMake's test glob does not create a target for it.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "replication/http_server.h"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace bustub::replication {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int kProbeTimeoutMs = 1000;
constexpr int kStopBoundMs = 1000;
constexpr int kSettleMs = 300;
constexpr char kPartialRequest[] = "GET /healthz HTTP/1.1\r\nHost:";

auto SteadyMsSince(Clock::time_point start) -> double {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

auto Lower(std::string text) -> std::string {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return text;
}

auto Trim(std::string text) -> std::string {
  const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
  text.erase(text.begin(), std::find_if_not(text.begin(), text.end(), is_space));
  text.erase(std::find_if_not(text.rbegin(), text.rend(), is_space).base(), text.end());
  return text;
}

/** RAII owner for a POSIX socket descriptor. */
class UniqueFd {
 public:
  UniqueFd() = default;
  explicit UniqueFd(int fd) : fd_(fd) {}

  ~UniqueFd() { Reset(); }

  UniqueFd(const UniqueFd &) = delete;
  auto operator=(const UniqueFd &) -> UniqueFd & = delete;

  UniqueFd(UniqueFd &&other) noexcept : fd_(other.Release()) {}

  auto operator=(UniqueFd &&other) noexcept -> UniqueFd & {
    if (this != &other) {
      Reset(other.Release());
    }
    return *this;
  }

  auto Get() const -> int { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }

  auto Release() -> int { return std::exchange(fd_, -1); }

  void Reset(int fd = -1) {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_{-1};
};

/** Reserve a free loopback port by binding port 0 and releasing it again. */
auto PickFreeLoopbackPort() -> int {
  for (int attempt = 0; attempt < 5; ++attempt) {
    UniqueFd fd{::socket(AF_INET, SOCK_STREAM, 0)};
    if (!fd) {
      continue;
    }
    int reuse = 1;
    ::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd.Get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
      continue;
    }
    socklen_t length = sizeof(address);
    if (::getsockname(fd.Get(), reinterpret_cast<sockaddr *>(&address), &length) != 0) {
      continue;
    }
    return static_cast<int>(ntohs(address.sin_port));
  }
  return -1;
}

struct ConnectResult {
  UniqueFd fd;
  int error{0};
};

auto ConnectLoopback(int port, int timeout_ms, int recv_buf_bytes = 0) -> ConnectResult {
  ConnectResult result;
  result.fd.Reset(::socket(AF_INET, SOCK_STREAM, 0));
  if (!result.fd) {
    result.error = errno;
    return result;
  }
  if (recv_buf_bytes > 0) {
    // Must be set before connect() so the peer's initial window reflects the small buffer.
    const int value = recv_buf_bytes;
    ::setsockopt(result.fd.Get(), SOL_SOCKET, SO_RCVBUF, &value, sizeof(value));
  }
  timeval timeout{};
  timeout.tv_sec = timeout_ms / 1000;
  timeout.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
  ::setsockopt(result.fd.Get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(result.fd.Get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(result.fd.Get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    result.error = errno;
    result.fd.Reset();
  }
  return result;
}

auto SendAll(int fd, std::string_view data) -> bool {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

struct RecvResult {
  std::string data;
  bool eof{false};
  bool timed_out{false};
  int error{0};
  double elapsed_ms{0.0};
};

/** Read until EOF with a total receive budget of timeout_ms (per iteration SO_RCVTIMEO). */
auto RecvUntilEof(int fd, int timeout_ms) -> RecvResult {
  RecvResult result;
  const auto start = Clock::now();
  const auto deadline = start + std::chrono::milliseconds(timeout_ms);
  char buffer[4096];
  while (true) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (remaining <= 0) {
      result.timed_out = true;
      result.error = EAGAIN;
      break;
    }
    timeval timeout{};
    timeout.tv_sec = static_cast<time_t>(remaining / 1000);
    timeout.tv_usec = static_cast<suseconds_t>((remaining % 1000) * 1000);
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
    if (n > 0) {
      result.data.append(buffer, static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      result.eof = true;
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      result.timed_out = true;
      result.error = errno;
      break;
    }
    result.error = errno;
    break;
  }
  result.elapsed_ms = SteadyMsSince(start);
  return result;
}

struct ParsedResponse {
  bool ok{false};
  int status{0};
  std::map<std::string, std::string> headers;  // lower-case header names
  std::string body;
  std::string error;
};

auto ParseResponse(const std::string &raw) -> ParsedResponse {
  ParsedResponse parsed;
  const auto header_end = raw.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    parsed.error = "missing header terminator";
    return parsed;
  }
  const auto first_line_end = raw.find("\r\n");
  if (first_line_end == std::string::npos || first_line_end > header_end) {
    parsed.error = "missing status line";
    return parsed;
  }
  const std::string status_line = raw.substr(0, first_line_end);
  if (status_line.rfind("HTTP/1.1 ", 0) != 0 || status_line.size() < 12) {
    parsed.error = "bad status line: " + status_line;
    return parsed;
  }
  const std::string code = status_line.substr(9, 4);
  if (!std::isdigit(static_cast<unsigned char>(code[0])) || !std::isdigit(static_cast<unsigned char>(code[1])) ||
      !std::isdigit(static_cast<unsigned char>(code[2])) || code[3] != ' ') {
    parsed.error = "bad status code in status line: " + status_line;
    return parsed;
  }
  parsed.status = std::stoi(code.substr(0, 3));

  std::size_t position = first_line_end + 2;
  while (position < header_end) {
    const auto next = raw.find("\r\n", position);
    if (next == std::string::npos || next > header_end) {
      parsed.error = "malformed header block";
      return parsed;
    }
    const std::string line = raw.substr(position, next - position);
    const auto colon = line.find(':');
    if (colon == std::string::npos) {
      parsed.error = "malformed header: " + line;
      return parsed;
    }
    parsed.headers[Lower(Trim(line.substr(0, colon)))] = Trim(line.substr(colon + 1));
    position = next + 2;
  }
  parsed.body = raw.substr(header_end + 4);
  parsed.ok = true;
  return parsed;
}

struct ProbeOutcome {
  bool ok{false};
  bool timed_out{false};
  bool eof{false};
  int recv_error{0};
  double elapsed_ms{0.0};
  std::string error;
  std::string raw;
  ParsedResponse response;
};

/**
 * Send arbitrary request bytes on a fresh loopback connection and read to EOF.
 * `ok` is true only for a clean EOF plus a well-formed response whose Content-Length
 * matches the received body; `response` is populated whenever the raw bytes parse.
 */
auto RunRawRequest(int port, const std::string &request, int timeout_ms, int recv_buf_bytes = 0) -> ProbeOutcome {
  ProbeOutcome outcome;
  ConnectResult connection = ConnectLoopback(port, timeout_ms, recv_buf_bytes);
  if (!connection.fd) {
    outcome.error = std::string("connect failed: ") + std::strerror(connection.error);
    return outcome;
  }
  if (!SendAll(connection.fd.Get(), request)) {
    outcome.error = std::string("send failed: ") + std::strerror(errno);
    return outcome;
  }
  const auto request_sent_at = Clock::now();
  const RecvResult received = RecvUntilEof(connection.fd.Get(), timeout_ms);
  outcome.elapsed_ms = SteadyMsSince(request_sent_at);
  outcome.raw = received.data;
  outcome.timed_out = received.timed_out;
  outcome.eof = received.eof;
  outcome.recv_error = received.error;
  outcome.response = ParseResponse(received.data);
  if (received.timed_out) {
    outcome.error = "receive timeout after " + std::to_string(timeout_ms) + " ms (no complete response)";
    return outcome;
  }
  if (!received.eof) {
    outcome.error = std::string("receive failed: ") + std::strerror(received.error);
    return outcome;
  }

  if (!outcome.response.ok) {
    outcome.error = outcome.response.error;
    return outcome;
  }
  const auto content_length = outcome.response.headers.find("content-length");
  if (content_length == outcome.response.headers.end()) {
    outcome.error = "missing Content-Length header";
    return outcome;
  }
  try {
    const auto expected = static_cast<std::size_t>(std::stoull(content_length->second));
    if (expected != outcome.response.body.size()) {
      outcome.error = "Content-Length mismatch: expected " + content_length->second + ", read " +
                      std::to_string(outcome.response.body.size());
      return outcome;
    }
  } catch (const std::exception &) {
    outcome.error = "invalid Content-Length: " + content_length->second;
    return outcome;
  }
  outcome.ok = true;
  return outcome;
}

/** One raw HTTP/1.1 GET on a fresh loopback connection, read fully to EOF. */
auto RunProbe(int port, const std::string &path, int timeout_ms) -> ProbeOutcome {
  const std::string request = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  return RunRawRequest(port, request, timeout_ms);
}

auto RouteHealth(HttpServer *server) -> void {
  server->Route("/healthz", []() { return HttpResponse{200, "ok\n"}; });
}

/** Build explicit options; every field is set so tests never depend on defaults by accident. */
auto MakeOptions(HttpIoBackend backend, std::chrono::milliseconds header_timeout,
                 std::chrono::milliseconds write_timeout, std::size_t max_connections = 128,
                 std::size_t max_pending_output_bytes = 256 * 1024) -> HttpServerOptions {
  HttpServerOptions options;
  options.backend = backend;
  options.header_timeout = header_timeout;
  options.write_timeout = write_timeout;
  options.max_connections = max_connections;
  options.max_pending_output_bytes = max_pending_output_bytes;
  return options;
}

auto MakeEpollOptions(std::chrono::milliseconds header_timeout, std::chrono::milliseconds write_timeout,
                      std::size_t max_connections = 128, std::size_t max_pending_output_bytes = 256 * 1024)
    -> HttpServerOptions {
  return MakeOptions(HttpIoBackend::kEpoll, header_timeout, write_timeout, max_connections, max_pending_output_bytes);
}

/** Wire size of SerializeResponse(HttpResponse{200, body}) for a body of `body_len` bytes. */
auto WireSizeForOkBody(std::size_t body_len) -> std::size_t {
  const std::string header =
      "HTTP/1.1 200 OK\r\nContent-Type: text/plain; version=0.0.4\r\nContent-Length: " + std::to_string(body_len) +
      "\r\nConnection: close\r\n\r\n";
  return header.size() + body_len;
}

/** Complete GET /healthz header padded with an X-Pad header to exactly `total_bytes`. */
auto MakeSizedHealthzHeader(std::size_t total_bytes) -> std::string {
  const std::string prefix = "GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Pad: ";
  const std::string suffix = "\r\n\r\n";
  if (total_bytes <= prefix.size() + suffix.size()) {
    return {};
  }
  return prefix + std::string(total_bytes - prefix.size() - suffix.size(), 'a') + suffix;
}

/** True when the probe saw a clean 503 response with exactly `expected_body`. */
auto Is503WithBody(const ProbeOutcome &probe, const std::string &expected_body) -> bool {
  return probe.ok && probe.response.status == 503 && probe.response.body == expected_body;
}

/**
 * True when the connection ended without delivering a complete 200 response: either
 * nothing/a partial response arrived before EOF/reset. Used for best-effort rejections
 * where the kernel may turn close() into RST while the client is still sending.
 */
auto RejectedWithout200(const ProbeOutcome &probe) -> bool {
  if (probe.timed_out) {
    return false;
  }
  if (!probe.eof && probe.recv_error == 0) {
    return false;
  }
  return !(probe.response.ok && probe.response.status == 200);
}

/** True when the socket produced no readable event (data, EOF, error) for the whole window. */
auto WaitForNoReadable(int fd, int duration_ms) -> bool {
  const auto deadline = Clock::now() + std::chrono::milliseconds(duration_ms);
  for (;;) {
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (remaining <= 0) {
      return true;
    }
    pollfd pfd{fd, POLLIN, 0};
    const int rc = ::poll(&pfd, 1, static_cast<int>(remaining));
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (rc > 0) {
      return false;
    }
  }
}

auto SetTcpNoDelay(int fd) -> bool {
  const int one = 1;
  return ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0;
}

/** Close with RST instead of FIN so the server's send path observes a hard peer failure. */
auto SetLingerReset(int fd) -> bool {
  linger option{1, 0};
  return ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &option, sizeof(option)) == 0;
}

/** Bind and listen on 127.0.0.1:port; used to hold a port occupied for Start() failure tests. */
auto ListenOnLoopback(int port) -> UniqueFd {
  UniqueFd fd{::socket(AF_INET, SOCK_STREAM, 0)};
  if (!fd) {
    return fd;
  }
  int reuse = 1;
  ::setsockopt(fd.Get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd.Get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(fd.Get(), 8) != 0) {
    fd.Reset();
  }
  return fd;
}

/** Number of descriptors currently open in this process (the opendir fd is closed before returning). */
auto CountOpenFds() -> int {
  DIR *dir = ::opendir("/proc/self/fd");
  if (dir == nullptr) {
    return -1;
  }
  int count = 0;
  while (dirent *entry = ::readdir(dir)) {
    if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
      continue;
    }
    ++count;
  }
  ::closedir(dir);
  return count;
}

/** Thread-safe collector for failures observed inside client/worker threads. */
class FailureRecorder {
 public:
  void Fail(std::string message) {
    std::scoped_lock lock(mutex_);
    if (first_failure_.empty()) {
      first_failure_ = std::move(message);
    }
    ++count_;
  }

  auto Count() const -> int {
    std::scoped_lock lock(mutex_);
    return count_;
  }

  auto First() const -> std::string {
    std::scoped_lock lock(mutex_);
    return first_failure_;
  }

 private:
  mutable std::mutex mutex_;
  int count_{0};
  std::string first_failure_;
};

auto SleepMs(int ms) -> void { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

/** Backends exercised by parity tests: epoll + blocking baseline on Linux, default elsewhere. */
auto BackendsUnderTest() -> std::vector<HttpIoBackend> {
#if defined(__linux__)
  return {HttpIoBackend::kEpoll, HttpIoBackend::kBlocking};
#else
  return {HttpIoBackend::kAuto};
#endif
}

auto HeaderValue(const ParsedResponse &response, const std::string &name) -> std::string {
  const auto it = response.headers.find(name);
  return it == response.headers.end() ? "<missing>" : it->second;
}

/** Empty string when the raw receive is a clean 200 /healthz response; otherwise a description. */
auto HealthRecvError(const RecvResult &received) -> std::string {
  if (received.timed_out) {
    return "timed out";
  }
  if (!received.eof) {
    return std::string("receive failed: ") + std::strerror(received.error);
  }
  const ParsedResponse parsed = ParseResponse(received.data);
  if (!parsed.ok) {
    return "parse error: " + parsed.error;
  }
  if (parsed.status != 200) {
    return "unexpected status " + std::to_string(parsed.status);
  }
  if (parsed.body != "ok\n") {
    return "unexpected body: " + parsed.body;
  }
  const auto content_length = parsed.headers.find("content-length");
  if (content_length == parsed.headers.end() || content_length->second != "3") {
    return "bad Content-Length";
  }
  return {};
}

#if defined(__linux__)

struct ProbeSummary {
  int failures{0};
  double max_elapsed_ms{0.0};
  std::string first_failure;
};

/** Summarize a batch of /healthz probes: success needs ok, status 200, body "ok\n" and no timeout. */
auto SummarizeHealthProbes(const std::vector<ProbeOutcome> &outcomes) -> ProbeSummary {
  ProbeSummary summary;
  for (std::size_t i = 0; i < outcomes.size(); ++i) {
    const ProbeOutcome &probe = outcomes[i];
    summary.max_elapsed_ms = std::max(summary.max_elapsed_ms, probe.elapsed_ms);
    if (!probe.ok || probe.response.status != 200 || probe.response.body != "ok\n" || probe.timed_out) {
      if (summary.first_failure.empty()) {
        summary.first_failure = "probe " + std::to_string(i) + ": " + probe.error + " raw=" + probe.raw;
      }
      ++summary.failures;
    }
  }
  return summary;
}

/** Launch `concurrency` simultaneous /healthz probes, each on a fresh thread and connection. */
auto RunConcurrentHealthProbes(int port, int concurrency, int timeout_ms) -> std::vector<ProbeOutcome> {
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
      outcomes[static_cast<std::size_t>(i)] = RunProbe(port, "/healthz", timeout_ms);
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

struct RetryOutcome {
  bool ok{false};
  int attempts{0};
};

/** Retry GET /healthz until it returns 200 "ok\n"; bounded by max_attempts with 20 ms pauses. */
auto RunHealthProbeWithRetry(int port, int timeout_ms, int max_attempts) -> RetryOutcome {
  RetryOutcome result;
  for (int attempt = 1; attempt <= max_attempts; ++attempt) {
    result.attempts = attempt;
    const ProbeOutcome probe = RunProbe(port, "/healthz", timeout_ms);
    if (probe.ok && probe.response.status == 200 && probe.response.body == "ok\n") {
      result.ok = true;
      break;
    }
    SleepMs(20);
  }
  return result;
}

#endif  // defined(__linux__)

}  // namespace
}  // namespace bustub::replication

#endif  // !defined(_WIN32)
