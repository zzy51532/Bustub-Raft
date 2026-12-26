//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_load_gen.cpp
//
// Standalone closed-loop HTTP/1.1 load generator (POSIX, C++17, no libbustub).
//
// Workload matches scripts/linux/http_server_bench.py's normal scenario:
//   * one fresh TCP connection per request, Connection: close;
//   * request bytes:
//       GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n
//   * C closed-loop worker threads, N measured requests total;
//   * W sequential warmup requests first, excluded from all statistics;
//   * per-request latency is measured from after the complete request has been
//     written to reading EOF, in milliseconds;
//   * success requires a complete HTTP/1.1 status 200 response whose framing /
//     Content-Length is valid and whose body is exactly "ok\n".
//
// Sequence assignment: the first min(C, N) requests are assigned one per worker
// as sequence numbers 0..min(C, N)-1 (the initial in-flight wave). Remaining
// sequence numbers come from one shared atomic counter. This mirrors the
// Python harness, where sequence numbers 0..C-1 acquire the concurrency
// semaphore first and seq < C defines the first wave.
//
// Every connect/send/read shares one monotonic per-request deadline
// (--timeout-ms); sockets are non-blocking and waited on with poll(). Failures
// are categorized as connect, send, recv, timeout, eof, or bad_response.
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint64_t kMaxConcurrency = 4096;
constexpr uint64_t kMaxRequests = 100000000;
constexpr uint64_t kMaxWarmup = 10000000;
constexpr uint64_t kMaxTimeoutMs = 3600000;
constexpr int kMinTimeoutMs = 1;
constexpr std::size_t kMaxResponseBytes = 1024 * 1024;

struct Config {
  std::string host = "127.0.0.1";
  uint16_t port = 0;
  uint64_t concurrency = 0;
  uint64_t requests = 0;
  uint64_t warmup = 100;
  int timeout_ms = 5000;
  std::string json_path;
  std::string csv_path;
  std::string label = "http-load-gen";
};

enum class ParseResult { kOk, kHelp, kError };

void PrintUsage(std::ostream &out, const char *program) {
  out << "usage: " << program << " --port P --concurrency C --requests N [options]\n"
      << "  --host HOST         IPv4 target host (default 127.0.0.1)\n"
      << "  --port PORT         target port, 1..65535 (required)\n"
      << "  --concurrency C     closed-loop worker threads, 1.." << kMaxConcurrency
      << " (required)\n"
      << "  --requests N        measured requests, 1.." << kMaxRequests << " (required)\n"
      << "  --warmup W          sequential warmup requests, 0.." << kMaxWarmup
      << " (default 100)\n"
      << "  --timeout-ms T      overall per-request deadline in ms, " << kMinTimeoutMs << ".."
      << kMaxTimeoutMs << " (default 5000)\n"
      << "  --json PATH         write result JSON to PATH (default: stdout)\n"
      << "  --csv PATH          write raw rows seq,ok,latency_ms,error to PATH\n"
      << "  --label STR         label copied into JSON (default http-load-gen)\n"
      << "  --help, -h          show this help\n";
}

bool ParseUnsignedDecimal(std::string_view text, uint64_t *value) {
  if (text.empty()) {
    return false;
  }
  uint64_t parsed = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (parsed > (std::numeric_limits<uint64_t>::max() - digit) / 10U) {
      return false;
    }
    parsed = parsed * 10U + digit;
  }
  *value = parsed;
  return true;
}

ParseResult ParseArgs(int argc, char **argv, Config *config, std::string *error) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      return ParseResult::kHelp;
    }
    if (i + 1 >= argc) {
      *error = "missing value for " + arg;
      return ParseResult::kError;
    }
    const std::string value = argv[++i];
    if (arg == "--host") {
      config->host = value;
    } else if (arg == "--port" || arg == "--concurrency" || arg == "--requests" ||
               arg == "--warmup" || arg == "--timeout-ms") {
      uint64_t parsed = 0;
      if (!ParseUnsignedDecimal(value, &parsed)) {
        *error = "invalid unsigned integer for " + arg + ": " + value;
        return ParseResult::kError;
      }
      if (arg == "--port") {
        if (parsed == 0 || parsed > 65535) {
          *error = "--port must be in 1..65535";
          return ParseResult::kError;
        }
        config->port = static_cast<uint16_t>(parsed);
      } else if (arg == "--concurrency") {
        if (parsed == 0 || parsed > kMaxConcurrency) {
          *error = "--concurrency must be in 1.." + std::to_string(kMaxConcurrency);
          return ParseResult::kError;
        }
        config->concurrency = parsed;
      } else if (arg == "--requests") {
        if (parsed == 0 || parsed > kMaxRequests) {
          *error = "--requests must be in 1.." + std::to_string(kMaxRequests);
          return ParseResult::kError;
        }
        config->requests = parsed;
      } else if (arg == "--warmup") {
        if (parsed > kMaxWarmup) {
          *error = "--warmup must be in 0.." + std::to_string(kMaxWarmup);
          return ParseResult::kError;
        }
        config->warmup = parsed;
      } else {  // --timeout-ms
        if (parsed < static_cast<uint64_t>(kMinTimeoutMs) || parsed > kMaxTimeoutMs) {
          *error = "--timeout-ms must be in " + std::to_string(kMinTimeoutMs) + ".." +
                   std::to_string(kMaxTimeoutMs);
          return ParseResult::kError;
        }
        config->timeout_ms = static_cast<int>(parsed);
      }
    } else if (arg == "--json") {
      if (value.empty()) {
        *error = "--json path must not be empty";
        return ParseResult::kError;
      }
      config->json_path = value;
    } else if (arg == "--csv") {
      if (value.empty()) {
        *error = "--csv path must not be empty";
        return ParseResult::kError;
      }
      config->csv_path = value;
    } else if (arg == "--label") {
      config->label = value;
    } else {
      *error = "unknown argument: " + arg;
      return ParseResult::kError;
    }
  }

  if (config->port == 0) {
    *error = "--port is required";
    return ParseResult::kError;
  }
  if (config->concurrency == 0) {
    *error = "--concurrency is required";
    return ParseResult::kError;
  }
  if (config->requests == 0) {
    *error = "--requests is required";
    return ParseResult::kError;
  }
  if (config->host.empty()) {
    *error = "--host must not be empty";
    return ParseResult::kError;
  }
  for (const unsigned char ch : config->host) {
    if (ch <= 0x20 || ch == 0x7f) {
      *error = "--host must not contain whitespace or control characters";
      return ParseResult::kError;
    }
  }
  return ParseResult::kOk;
}

struct ResolvedAddress {
  sockaddr_storage storage{};
  socklen_t length = 0;
};

bool ResolveIPv4(const std::string &host, uint16_t port, ResolvedAddress *result, std::string *error) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  hints.ai_flags = AI_NUMERICSERV;
  const std::string port_text = std::to_string(port);
  addrinfo *resolved = nullptr;
  const int rc = ::getaddrinfo(host.c_str(), port_text.c_str(), &hints, &resolved);
  if (rc != 0) {
    *error = "getaddrinfo(" + host + ") failed: " + ::gai_strerror(rc);
    return false;
  }
  if (resolved == nullptr || resolved->ai_addr == nullptr ||
      resolved->ai_addrlen > sizeof(result->storage)) {
    if (resolved != nullptr) {
      ::freeaddrinfo(resolved);
    }
    *error = "getaddrinfo returned no usable IPv4 address";
    return false;
  }
  std::memset(&result->storage, 0, sizeof(result->storage));
  std::memcpy(&result->storage, resolved->ai_addr, resolved->ai_addrlen);
  result->length = static_cast<socklen_t>(resolved->ai_addrlen);
  ::freeaddrinfo(resolved);
  return true;
}

bool IsDigits(std::string_view text) {
  if (text.empty()) {
    return false;
  }
  for (const char ch : text) {
    if (ch < '0' || ch > '9') {
      return false;
    }
  }
  return true;
}

std::string_view TrimHttpWhitespace(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
}

std::string LowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    if (ch >= 'A' && ch <= 'Z') {
      out.push_back(static_cast<char>(ch - 'A' + 'a'));
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

enum class ErrorKind : uint8_t { kNone, kConnect, kSend, kRecv, kTimeout, kEof, kBadResponse };

const char *ErrorName(ErrorKind kind) {
  switch (kind) {
    case ErrorKind::kNone:
      return "";
    case ErrorKind::kConnect:
      return "connect";
    case ErrorKind::kSend:
      return "send";
    case ErrorKind::kRecv:
      return "recv";
    case ErrorKind::kTimeout:
      return "timeout";
    case ErrorKind::kEof:
      return "eof";
    case ErrorKind::kBadResponse:
      return "bad_response";
  }
  return "bad_response";
}

struct ErrorCounts {
  uint64_t connect = 0;
  uint64_t send = 0;
  uint64_t recv = 0;
  uint64_t timeout = 0;
  uint64_t eof = 0;
  uint64_t bad_response = 0;

  void Add(ErrorKind kind) {
    switch (kind) {
      case ErrorKind::kConnect:
        ++connect;
        break;
      case ErrorKind::kSend:
        ++send;
        break;
      case ErrorKind::kRecv:
        ++recv;
        break;
      case ErrorKind::kTimeout:
        ++timeout;
        break;
      case ErrorKind::kEof:
        ++eof;
        break;
      case ErrorKind::kBadResponse:
        ++bad_response;
        break;
      case ErrorKind::kNone:
        break;
    }
  }

  uint64_t Total() const {
    return connect + send + recv + timeout + eof + bad_response;
  }
};

struct Result {
  uint64_t seq = 0;
  bool ok = false;
  double latency_ms = 0.0;
  ErrorKind error = ErrorKind::kNone;
  double connect_ms = 0.0;
};

// Classifies a response read until EOF on a Connection: close exchange.
// "eof" means EOF arrived before a complete header block or before the
// Content-Length body was complete; "bad_response" means a complete read did
// not match HTTP/1.1 status 200, valid headers/framing, and body "ok\n".
ErrorKind ValidateResponse(const std::string &raw) {
  if (raw.empty()) {
    return ErrorKind::kEof;
  }
  const std::size_t header_end = raw.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return ErrorKind::kEof;
  }

  const std::string_view header_block(raw.data(), header_end);
  const std::size_t first_line_end = header_block.find("\r\n");
  const std::string_view status_line =
      header_block.substr(0, first_line_end == std::string_view::npos ? header_block.size() : first_line_end);
  constexpr std::string_view kHttpPrefix = "HTTP/1.1 ";
  if (status_line.size() < kHttpPrefix.size() + 3 ||
      status_line.substr(0, kHttpPrefix.size()) != kHttpPrefix) {
    return ErrorKind::kBadResponse;
  }
  const std::string_view status_code = status_line.substr(kHttpPrefix.size(), 3);
  if (!IsDigits(status_code)) {
    return ErrorKind::kBadResponse;
  }
  if (status_line.size() > kHttpPrefix.size() + 3) {
    const char after_code = status_line[kHttpPrefix.size() + 3];
    if (after_code != ' ' && after_code != '\t') {
      return ErrorKind::kBadResponse;
    }
  }
  if (status_code != "200") {
    return ErrorKind::kBadResponse;
  }

  bool has_content_length = false;
  std::size_t content_length = 0;
  std::size_t pos = (first_line_end == std::string_view::npos) ? header_block.size() : first_line_end + 2;
  while (pos < header_block.size()) {
    const std::size_t line_end = header_block.find("\r\n", pos);
    const std::string_view line = header_block.substr(
        pos, line_end == std::string_view::npos ? header_block.size() - pos : line_end - pos);
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) {
      return ErrorKind::kBadResponse;
    }
    const std::string name = LowerAscii(TrimHttpWhitespace(line.substr(0, colon)));
    const std::string_view value = TrimHttpWhitespace(line.substr(colon + 1));
    if (name.empty()) {
      return ErrorKind::kBadResponse;
    }
    if (name == "content-length" && !has_content_length) {
      if (!IsDigits(value)) {
        return ErrorKind::kBadResponse;
      }
      uint64_t parsed = 0;
      if (!ParseUnsignedDecimal(value, &parsed) || parsed > std::numeric_limits<std::size_t>::max()) {
        return ErrorKind::kBadResponse;
      }
      content_length = static_cast<std::size_t>(parsed);
      has_content_length = true;
    }
    if (line_end == std::string_view::npos) {
      break;
    }
    pos = line_end + 2;
  }

  const std::string_view body(raw.data() + header_end + 4, raw.size() - (header_end + 4));
  if (has_content_length) {
    if (body.size() < content_length) {
      return ErrorKind::kEof;
    }
    if (body.size() != content_length) {
      return ErrorKind::kBadResponse;
    }
  }
  if (body != "ok\n") {
    return ErrorKind::kBadResponse;
  }
  return ErrorKind::kNone;
}

int RemainingPollMs(Clock::time_point deadline) {
  const Clock::time_point now = Clock::now();
  if (now >= deadline) {
    return 0;
  }
  const int64_t remaining_us =
      std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
  int64_t ms = (remaining_us + 999) / 1000;
  if (ms < 1) {
    ms = 1;
  }
  if (ms > std::numeric_limits<int>::max()) {
    ms = std::numeric_limits<int>::max();
  }
  return static_cast<int>(ms);
}

enum class WaitStatus { kReady, kTimeout, kError };

WaitStatus WaitFor(int fd, short events, Clock::time_point deadline) {
  for (;;) {
    const int timeout_ms = RemainingPollMs(deadline);
    if (timeout_ms <= 0) {
      return WaitStatus::kTimeout;
    }
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    const int rc = ::poll(&pfd, 1, timeout_ms);
    if (rc > 0) {
      if ((pfd.revents & POLLNVAL) != 0) {
        return WaitStatus::kError;
      }
      return WaitStatus::kReady;
    }
    if (rc == 0) {
      if (Clock::now() >= deadline) {
        return WaitStatus::kTimeout;
      }
      continue;
    }
    if (errno == EINTR) {
      continue;
    }
    return WaitStatus::kError;
  }
}

class RequestRunner {
 public:
  RequestRunner(ResolvedAddress address, std::string request, std::chrono::milliseconds timeout)
      : address_(address), request_(std::move(request)), timeout_(timeout) {}

  Result Perform(uint64_t seq) const {
    struct FdGuard {
      int fd = -1;
      ~FdGuard() {
        if (fd >= 0) {
          ::close(fd);
        }
      }
    };

    const Clock::time_point started = Clock::now();
    const Clock::time_point deadline = started + timeout_;
    auto fail = [seq](ErrorKind kind) -> Result { return Result{seq, false, 0.0, kind}; };

    FdGuard guard;
    guard.fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (guard.fd < 0) {
      return fail(ErrorKind::kConnect);
    }
    const int flags = ::fcntl(guard.fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(guard.fd, F_SETFL, flags | O_NONBLOCK) < 0) {
      return fail(ErrorKind::kConnect);
    }

    const int connect_rc =
        ::connect(guard.fd, reinterpret_cast<const sockaddr *>(&address_.storage), address_.length);
    if (connect_rc != 0) {
      const int connect_errno = errno;
      if (connect_errno == EINPROGRESS || connect_errno == EINTR || connect_errno == EALREADY) {
        for (;;) {
          if (Clock::now() >= deadline) {
            return fail(ErrorKind::kTimeout);
          }
          const WaitStatus wait_status = WaitFor(guard.fd, POLLOUT, deadline);
          if (wait_status == WaitStatus::kTimeout) {
            return fail(ErrorKind::kTimeout);
          }
          if (wait_status == WaitStatus::kError) {
            return fail(ErrorKind::kConnect);
          }
          int socket_error = 0;
          socklen_t error_length = sizeof(socket_error);
          if (::getsockopt(guard.fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_length) != 0) {
            return fail(ErrorKind::kConnect);
          }
          if (socket_error == 0 || socket_error == EISCONN) {
            break;
          }
          if (socket_error == EINPROGRESS || socket_error == EINTR || socket_error == EALREADY) {
            continue;
          }
          return fail(ErrorKind::kConnect);
        }
      } else if (connect_errno != EISCONN) {
        return fail(ErrorKind::kConnect);
      }
    }
    const double connect_ms =
        std::chrono::duration<double, std::milli>(Clock::now() - started).count();

    std::size_t sent = 0;
    while (sent < request_.size()) {
      if (Clock::now() >= deadline) {
        return fail(ErrorKind::kTimeout);
      }
      const ssize_t n =
          ::send(guard.fd, request_.data() + sent, request_.size() - sent, MSG_NOSIGNAL);
      if (n > 0) {
        sent += static_cast<std::size_t>(n);
        continue;
      }
      if (n == 0) {
        return fail(ErrorKind::kSend);
      }
      const int send_errno = errno;
      if (send_errno == EINTR) {
        continue;
      }
      if (send_errno == EAGAIN || send_errno == EWOULDBLOCK) {
        const WaitStatus wait_status = WaitFor(guard.fd, POLLOUT, deadline);
        if (wait_status == WaitStatus::kTimeout) {
          return fail(ErrorKind::kTimeout);
        }
        if (wait_status == WaitStatus::kError) {
          return fail(ErrorKind::kSend);
        }
        continue;
      }
      return fail(ErrorKind::kSend);
    }
    const Clock::time_point sent_at = Clock::now();

    std::string response;
    response.reserve(256);
    Clock::time_point eof_at{};
    for (;;) {
      if (Clock::now() >= deadline) {
        return fail(ErrorKind::kTimeout);
      }
      const WaitStatus wait_status = WaitFor(guard.fd, POLLIN, deadline);
      if (wait_status == WaitStatus::kTimeout) {
        return fail(ErrorKind::kTimeout);
      }
      if (wait_status == WaitStatus::kError) {
        return fail(ErrorKind::kRecv);
      }
      char chunk[4096];
      const ssize_t n = ::recv(guard.fd, chunk, sizeof(chunk), 0);
      if (n > 0) {
        if (response.size() + static_cast<std::size_t>(n) > kMaxResponseBytes) {
          return fail(ErrorKind::kBadResponse);
        }
        response.append(chunk, static_cast<std::size_t>(n));
        continue;
      }
      if (n == 0) {
        eof_at = Clock::now();
        break;
      }
      const int recv_errno = errno;
      if (recv_errno == EINTR) {
        continue;
      }
      if (recv_errno == EAGAIN || recv_errno == EWOULDBLOCK) {
        continue;
      }
      return fail(ErrorKind::kRecv);
    }

    const double latency_ms = std::chrono::duration<double, std::milli>(eof_at - sent_at).count();
    const ErrorKind validation = ValidateResponse(response);
    if (validation != ErrorKind::kNone) {
      return Result{seq, false, 0.0, validation};
    }
    return Result{seq, true, latency_ms, ErrorKind::kNone, connect_ms};
  }

 private:
  ResolvedAddress address_;
  std::string request_;
  std::chrono::milliseconds timeout_;
};

struct Stats {
  bool has_values = false;
  uint64_t count = 0;
  double min_ms = 0.0;
  double max_ms = 0.0;
  double mean_ms = 0.0;
  double p50_ms = 0.0;
  double p95_ms = 0.0;
  double p99_ms = 0.0;
};

double NearestRank(const std::vector<double> &sorted_values, double percentile) {
  if (sorted_values.empty()) {
    return 0.0;
  }
  std::size_t rank = static_cast<std::size_t>(
      std::ceil(percentile / 100.0 * static_cast<double>(sorted_values.size())));
  rank = std::max<std::size_t>(rank, 1);
  rank = std::min<std::size_t>(rank, sorted_values.size());
  return sorted_values[rank - 1];
}

Stats Summarize(std::vector<double> values) {
  Stats stats;
  if (values.empty()) {
    return stats;
  }
  std::sort(values.begin(), values.end());
  double sum = 0.0;
  for (const double value : values) {
    sum += value;
  }
  stats.has_values = true;
  stats.count = static_cast<uint64_t>(values.size());
  stats.min_ms = values.front();
  stats.max_ms = values.back();
  stats.mean_ms = sum / static_cast<double>(values.size());
  stats.p50_ms = NearestRank(values, 50.0);
  stats.p95_ms = NearestRank(values, 95.0);
  stats.p99_ms = NearestRank(values, 99.0);
  return stats;
}

struct PhaseOutcome {
  std::vector<Result> results;
  double wall_seconds = 0.0;
};

bool RunMeasuredPhase(const Config &config, const RequestRunner &runner, PhaseOutcome *outcome,
                      std::string *error) {
  const uint64_t concurrency = config.concurrency;
  const uint64_t requests = config.requests;
  const uint64_t initial_count = std::min(concurrency, requests);
  std::atomic<uint64_t> next_seq{initial_count};

  std::vector<std::vector<Result>> per_worker(static_cast<std::size_t>(concurrency));
  for (auto &results : per_worker) {
    results.reserve(static_cast<std::size_t>((requests + concurrency - 1) / concurrency + 2));
  }

  std::mutex start_mutex;
  std::condition_variable ready_cv;
  std::condition_variable start_cv;
  uint64_t ready_workers = 0;
  bool start = false;

  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(concurrency));
  try {
    for (uint64_t worker = 0; worker < concurrency; ++worker) {
      threads.emplace_back([&, worker]() {
        {
          std::unique_lock<std::mutex> lock(start_mutex);
          ++ready_workers;
          ready_cv.notify_one();
          start_cv.wait(lock, [&start]() { return start; });
        }
        if (worker < initial_count) {
          per_worker[static_cast<std::size_t>(worker)].push_back(runner.Perform(worker));
        }
        for (;;) {
          const uint64_t seq = next_seq.fetch_add(1, std::memory_order_relaxed);
          if (seq >= requests) {
            break;
          }
          per_worker[static_cast<std::size_t>(worker)].push_back(runner.Perform(seq));
        }
      });
    }
  } catch (const std::exception &exc) {
    {
      std::lock_guard<std::mutex> lock(start_mutex);
      start = true;
    }
    start_cv.notify_all();
    for (auto &thread : threads) {
      if (thread.joinable()) {
        thread.join();
      }
    }
    *error = std::string("failed to create worker threads: ") + exc.what();
    return false;
  }

  {
    std::unique_lock<std::mutex> lock(start_mutex);
    ready_cv.wait(lock, [&ready_workers, concurrency]() { return ready_workers == concurrency; });
  }
  const Clock::time_point wall_start = Clock::now();
  {
    std::lock_guard<std::mutex> lock(start_mutex);
    start = true;
  }
  start_cv.notify_all();
  for (auto &thread : threads) {
    thread.join();
  }
  const Clock::time_point wall_end = Clock::now();
  outcome->wall_seconds = std::chrono::duration<double>(wall_end - wall_start).count();

  outcome->results.assign(static_cast<std::size_t>(requests), Result{});
  std::vector<uint8_t> seen(static_cast<std::size_t>(requests), 0);
  for (const auto &worker_results : per_worker) {
    for (const Result &result : worker_results) {
      if (result.seq >= requests) {
        *error = "internal error: sequence number out of range";
        return false;
      }
      if (seen[static_cast<std::size_t>(result.seq)] != 0) {
        *error = "internal error: duplicate sequence number";
        return false;
      }
      seen[static_cast<std::size_t>(result.seq)] = 1;
      outcome->results[static_cast<std::size_t>(result.seq)] = result;
    }
  }
  for (uint64_t seq = 0; seq < requests; ++seq) {
    if (seen[static_cast<std::size_t>(seq)] == 0) {
      *error = "internal error: missing measured sequence number";
      return false;
    }
  }
  return true;
}

std::string JsonEscape(std::string_view text) {
  std::ostringstream escaped;
  for (const unsigned char ch : text) {
    switch (ch) {
      case '"':
        escaped << "\\\"";
        break;
      case '\\':
        escaped << "\\\\";
        break;
      case '\b':
        escaped << "\\b";
        break;
      case '\f':
        escaped << "\\f";
        break;
      case '\n':
        escaped << "\\n";
        break;
      case '\r':
        escaped << "\\r";
        break;
      case '\t':
        escaped << "\\t";
        break;
      default:
        if (ch < 0x20) {
          escaped << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                  << static_cast<unsigned int>(ch) << std::dec;
        } else {
          escaped << static_cast<char>(ch);
        }
        break;
    }
  }
  return escaped.str();
}

void WriteNumberOrNull(std::ostream &out, bool has_value, double value, int precision) {
  if (!has_value) {
    out << "null";
    return;
  }
  out << std::fixed << std::setprecision(precision) << value;
}

void WriteErrorCountsJson(std::ostream &out, const ErrorCounts &counts, const std::string &indent) {
  out << "{\n"
      << indent << "  \"connect\": " << counts.connect << ",\n"
      << indent << "  \"send\": " << counts.send << ",\n"
      << indent << "  \"recv\": " << counts.recv << ",\n"
      << indent << "  \"timeout\": " << counts.timeout << ",\n"
      << indent << "  \"eof\": " << counts.eof << ",\n"
      << indent << "  \"bad_response\": " << counts.bad_response << "\n"
      << indent << "}";
}

std::string BuildJson(const Config &config, double wall_seconds, uint64_t successes, uint64_t failures,
                      const ErrorCounts &error_counts, const Stats &all_stats, const Stats &first_stats,
                      uint64_t first_attempted, const Stats &steady_stats, uint64_t steady_attempted,
                      const Stats &connect_stats, uint64_t connect_over_100ms,
                      uint64_t warmup_successes, uint64_t warmup_failures,
                      const ErrorCounts &warmup_error_counts, double warmup_wall_seconds) {
  const double throughput_rps =
      wall_seconds > 0.0 ? static_cast<double>(successes) / wall_seconds : 0.0;
  std::ostringstream out;
  out << "{\n";
  out << "  \"label\": \"" << JsonEscape(config.label) << "\",\n";
  out << "  \"host\": \"" << JsonEscape(config.host) << "\",\n";
  out << "  \"port\": " << config.port << ",\n";
  out << "  \"concurrency\": " << config.concurrency << ",\n";
  out << "  \"requests\": " << config.requests << ",\n";
  out << "  \"warmup\": " << config.warmup << ",\n";
  out << "  \"timeout_ms\": " << config.timeout_ms << ",\n";
  out << "  \"wall_seconds\": " << std::fixed << std::setprecision(9) << wall_seconds << ",\n";
  out << "  \"throughput_rps\": " << std::fixed << std::setprecision(6) << throughput_rps << ",\n";
  out << "  \"successes\": " << successes << ",\n";
  out << "  \"failures\": " << failures << ",\n";
  out << "  \"timeouts\": " << error_counts.timeout << ",\n";
  out << "  \"error_counts\": ";
  WriteErrorCountsJson(out, error_counts, "  ");
  out << ",\n";
  out << "  \"p50_ms\": ";
  WriteNumberOrNull(out, all_stats.has_values, all_stats.p50_ms, 6);
  out << ",\n  \"p95_ms\": ";
  WriteNumberOrNull(out, all_stats.has_values, all_stats.p95_ms, 6);
  out << ",\n  \"p99_ms\": ";
  WriteNumberOrNull(out, all_stats.has_values, all_stats.p99_ms, 6);
  out << ",\n  \"min_ms\": ";
  WriteNumberOrNull(out, all_stats.has_values, all_stats.min_ms, 6);
  out << ",\n  \"max_ms\": ";
  WriteNumberOrNull(out, all_stats.has_values, all_stats.max_ms, 6);
  out << ",\n  \"connect_ms\": {\n";
  out << "    \"min_ms\": ";
  WriteNumberOrNull(out, connect_stats.has_values, connect_stats.min_ms, 6);
  out << ",\n    \"mean_ms\": ";
  WriteNumberOrNull(out, connect_stats.has_values, connect_stats.mean_ms, 6);
  out << ",\n    \"p50_ms\": ";
  WriteNumberOrNull(out, connect_stats.has_values, connect_stats.p50_ms, 6);
  out << ",\n    \"p95_ms\": ";
  WriteNumberOrNull(out, connect_stats.has_values, connect_stats.p95_ms, 6);
  out << ",\n    \"p99_ms\": ";
  WriteNumberOrNull(out, connect_stats.has_values, connect_stats.p99_ms, 6);
  out << ",\n    \"max_ms\": ";
  WriteNumberOrNull(out, connect_stats.has_values, connect_stats.max_ms, 6);
  out << ",\n    \"over_100ms\": " << connect_over_100ms << "\n  },\n";
  out << "  \"first_wave\": {\n";
  out << "    \"count\": " << first_attempted << ",\n";
  out << "    \"successes\": " << first_stats.count << ",\n";
  out << "    \"mean_ms\": ";
  WriteNumberOrNull(out, first_stats.has_values, first_stats.mean_ms, 6);
  out << ",\n    \"max_ms\": ";
  WriteNumberOrNull(out, first_stats.has_values, first_stats.max_ms, 6);
  out << ",\n    \"p99_ms\": ";
  WriteNumberOrNull(out, first_stats.has_values, first_stats.p99_ms, 6);
  out << "\n  },\n";
  out << "  \"steady\": {\n";
  out << "    \"count\": " << steady_attempted << ",\n";
  out << "    \"successes\": " << steady_stats.count << ",\n";
  out << "    \"mean_ms\": ";
  WriteNumberOrNull(out, steady_stats.has_values, steady_stats.mean_ms, 6);
  out << ",\n    \"p99_ms\": ";
  WriteNumberOrNull(out, steady_stats.has_values, steady_stats.p99_ms, 6);
  out << ",\n    \"max_ms\": ";
  WriteNumberOrNull(out, steady_stats.has_values, steady_stats.max_ms, 6);
  out << "\n  },\n";
  out << "  \"warmup_successes\": " << warmup_successes << ",\n";
  out << "  \"warmup_failures\": " << warmup_failures << ",\n";
  out << "  \"warmup_error_counts\": ";
  WriteErrorCountsJson(out, warmup_error_counts, "  ");
  out << ",\n";
  out << "  \"warmup_wall_seconds\": " << std::fixed << std::setprecision(9) << warmup_wall_seconds
      << ",\n";
  out << "  \"latency_definition\": \"full request sent -> EOF on one fresh connection per request\"\n";
  out << "}\n";
  return out.str();
}

bool WriteCsv(const std::string &path, const std::vector<Result> &results) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    return false;
  }
  output << "seq,ok,latency_ms,error\n";
  output << std::fixed << std::setprecision(6);
  for (const Result &result : results) {
    if (result.ok) {
      output << result.seq << ",1," << result.latency_ms << ",\n";
    } else {
      output << result.seq << ",0,," << ErrorName(result.error) << "\n";
    }
  }
  output.flush();
  return output.good();
}

}  // namespace

int main(int argc, char **argv) {
  Config config;
  std::string error;
  const ParseResult parse_result = ParseArgs(argc, argv, &config, &error);
  if (parse_result == ParseResult::kHelp) {
    PrintUsage(std::cout, argv[0]);
    return 0;
  }
  if (parse_result == ParseResult::kError) {
    std::cerr << "http-load-gen: " << error << "\n";
    PrintUsage(std::cerr, argv[0]);
    return 2;
  }

  ResolvedAddress address;
  if (!ResolveIPv4(config.host, config.port, &address, &error)) {
    std::cerr << "http-load-gen: " << error << "\n";
    return 2;
  }
  const std::string request = "GET /healthz HTTP/1.1\r\nHost: " + config.host +
                              "\r\nConnection: close\r\n\r\n";
  const RequestRunner runner(address, request, std::chrono::milliseconds(config.timeout_ms));

  ErrorCounts warmup_error_counts;
  uint64_t warmup_successes = 0;
  uint64_t warmup_failures = 0;
  double warmup_wall_seconds = 0.0;
  if (config.warmup > 0) {
    const Clock::time_point warmup_start = Clock::now();
    for (uint64_t i = 0; i < config.warmup; ++i) {
      const Result result = runner.Perform(0);
      if (result.ok) {
        ++warmup_successes;
      } else {
        ++warmup_failures;
        warmup_error_counts.Add(result.error);
      }
    }
    warmup_wall_seconds =
        std::chrono::duration<double>(Clock::now() - warmup_start).count();
    if (warmup_successes == 0) {
      std::cerr << "http-load-gen: all " << config.warmup
                << " warmup requests failed (see --timeout-ms and server readiness)\n";
      return 3;
    }
    if (warmup_failures > 0) {
      std::cerr << "http-load-gen: warning: " << warmup_failures << " of " << config.warmup
                << " warmup requests failed\n";
    }
  }

  PhaseOutcome outcome;
  if (!RunMeasuredPhase(config, runner, &outcome, &error)) {
    std::cerr << "http-load-gen: " << error << "\n";
    return 2;
  }

  ErrorCounts error_counts;
  std::vector<double> all_latencies;
  std::vector<double> first_latencies;
  std::vector<double> steady_latencies;
  std::vector<double> connect_latencies;
  all_latencies.reserve(static_cast<std::size_t>(config.requests));
  connect_latencies.reserve(static_cast<std::size_t>(config.requests));
  const uint64_t first_attempted = std::min(config.concurrency, config.requests);
  first_latencies.reserve(static_cast<std::size_t>(first_attempted));
  steady_latencies.reserve(static_cast<std::size_t>(config.requests - first_attempted));
  uint64_t successes = 0;
  uint64_t failures = 0;
  for (uint64_t seq = 0; seq < config.requests; ++seq) {
    const Result &result = outcome.results[static_cast<std::size_t>(seq)];
    if (result.ok) {
      ++successes;
      all_latencies.push_back(result.latency_ms);
      connect_latencies.push_back(result.connect_ms);
      if (seq < config.concurrency) {
        first_latencies.push_back(result.latency_ms);
      } else {
        steady_latencies.push_back(result.latency_ms);
      }
    } else {
      ++failures;
      error_counts.Add(result.error);
    }
  }

  const Stats all_stats = Summarize(all_latencies);
  const Stats first_stats = Summarize(first_latencies);
  const Stats steady_stats = Summarize(steady_latencies);
  const Stats connect_stats = Summarize(connect_latencies);
  uint64_t connect_over_100ms = 0;
  for (const double value : connect_latencies) {
    if (value > 100.0) {
      ++connect_over_100ms;
    }
  }
  if (successes + failures != config.requests || error_counts.Total() != failures ||
      first_stats.count + steady_stats.count != successes) {
    std::cerr << "http-load-gen: internal error: inconsistent outcome counts\n";
    return 2;
  }

  const std::string json =
      BuildJson(config, outcome.wall_seconds, successes, failures, error_counts, all_stats, first_stats,
                first_attempted, steady_stats, config.requests - first_attempted, connect_stats,
                connect_over_100ms, warmup_successes, warmup_failures, warmup_error_counts,
                warmup_wall_seconds);

  if (!config.csv_path.empty() && !WriteCsv(config.csv_path, outcome.results)) {
    std::cerr << "http-load-gen: failed to write CSV: " << config.csv_path << "\n";
    return 2;
  }
  if (!config.json_path.empty()) {
    std::ofstream output(config.json_path, std::ios::binary | std::ios::trunc);
    if (!output) {
      std::cerr << "http-load-gen: failed to open JSON output: " << config.json_path << "\n";
      return 2;
    }
    output << json;
    output.flush();
    if (!output.good()) {
      std::cerr << "http-load-gen: failed to write JSON output: " << config.json_path << "\n";
      return 2;
    }
  } else {
    std::cout << json;
  }
  return 0;
}
