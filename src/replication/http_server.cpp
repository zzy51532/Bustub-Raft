//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server.cpp
//
// Identification: src/replication/http_server.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/http_server.h"

#include "replication/thread_pool.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using Socket = SOCKET;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using Socket = int;
constexpr Socket kInvalidSocket = -1;
#endif

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#endif

namespace bustub::replication {

namespace {

// Request-header buffer cap (including the terminating CRLFCRLF). A request whose
// "\r\n\r\n" is not fully contained in the first 8192 bytes is rejected with a short 503.
constexpr std::size_t kMaxRequestHeaderBytes = 8192;
constexpr std::size_t kMaxHandlerThreads = 64;
constexpr auto kMinTimeout = std::chrono::milliseconds(1);
constexpr auto kMaxTimeout = std::chrono::milliseconds(24LL * 60 * 60 * 1000);

auto SanitizeOptions(HttpServerOptions options) -> HttpServerOptions {
  switch (options.backend) {
    case HttpIoBackend::kAuto:
    case HttpIoBackend::kBlocking:
    case HttpIoBackend::kEpoll:
      break;
    default:
      options.backend = HttpIoBackend::kAuto;
      break;
  }
  options.header_timeout = std::clamp(options.header_timeout, kMinTimeout, kMaxTimeout);
  options.write_timeout = std::clamp(options.write_timeout, kMinTimeout, kMaxTimeout);
  if (options.max_connections == 0) {
    options.max_connections = 1;
  }
  // max_pending_output_bytes is intentionally not clamped: 0 is valid and makes every
  // application response fall back to the fixed small 503 "response too large\n".
  if (options.handler_threads > 0) {
    options.handler_threads = std::min(options.handler_threads, kMaxHandlerThreads);
    options.max_pending_handler_tasks = std::max<std::size_t>(1, options.max_pending_handler_tasks);
  }
  return options;
}

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

}  // namespace

/**
 * All mutable state of one HttpServer. Kept out of the public header so that
 * <sys/epoll.h> and the Windows socket headers never leak to includers.
 */
struct HttpServerImpl {
  explicit HttpServerImpl(HttpServerOptions requested) : options(SanitizeOptions(requested)) {}

  HttpServerOptions options;
  std::string bind_address{"127.0.0.1"};
  std::mutex latch;
  std::unordered_map<std::string, HttpServer::Handler> routes;

  std::atomic<bool> stop{false};
  std::thread thread;
  HttpIoBackend active_backend{HttpIoBackend::kBlocking};
  Socket listener{kInvalidSocket};
#if defined(__linux__)
  int epoll_fd{-1};
  int wake_fd{-1};
#endif
};

namespace {

// ---------------------------------------------------------------------------
// Shared response serialization (identical to the original blocking byte format).
// ---------------------------------------------------------------------------

auto SerializeResponse(const HttpResponse &response) -> std::string {
  const std::string status_text = response.status == 200 ? "200 OK" : "503 Service Unavailable";
  const std::string header =
      "HTTP/1.1 " + status_text +
      "\r\nContent-Type: text/plain; version=0.0.4\r\nContent-Length: " + std::to_string(response.body.size()) +
      "\r\nConnection: close\r\n\r\n";
  return header + response.body;
}

// Same path semantics as the original HandleOne(): only a request starting with "GET "
// has a path; anything else (POST/HEAD/garbage) maps to "/".
auto RequestPath(const std::string &request) -> std::string {
  std::string path = "/";
  if (request.rfind("GET ", 0) == 0) {
    const auto space = request.find(' ', 4);
    if (space != std::string::npos) {
      path = request.substr(4, space - 4);
    }
  }
  return path;
}

// ---------------------------------------------------------------------------
// Original blocking backend (kBlocking / Windows / non-Linux kAuto).
// Behavior, including Start() error strings and response bytes, is unchanged.
// ---------------------------------------------------------------------------

void CloseSocket(Socket socket) {
#if defined(_WIN32)
  closesocket(socket);
#else
  ::close(socket);
#endif
}

void EnsureWinsock() {
#if defined(_WIN32)
  static bool initialized = []() {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  (void)initialized;
#endif
}

auto WaitReadable(Socket socket, int timeout_ms) -> bool {
#if defined(_WIN32)
  fd_set read_fds;
  FD_ZERO(&read_fds);
  FD_SET(socket, &read_fds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  return select(0, &read_fds, nullptr, nullptr, &tv) > 0;
#else
  pollfd pfd{socket, POLLIN, 0};
  return ::poll(&pfd, 1, timeout_ms) > 0;
#endif
}

auto RecvSome(Socket socket, char *buffer, std::size_t length) -> int {
#if defined(_WIN32)
  return recv(socket, buffer, static_cast<int>(length), 0);
#else
  return static_cast<int>(::recv(socket, buffer, length, 0));
#endif
}

auto SendAll(Socket socket, const std::string &data) -> bool {
  std::size_t sent = 0;
  while (sent < data.size()) {
#if defined(_WIN32)
    const int n = send(socket, data.data() + sent, static_cast<int>(data.size() - sent), 0);
#else
    const ssize_t n = ::send(socket, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
#endif
    if (n <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

auto HandleOneBlocking(HttpServerImpl &impl, Socket connection) -> bool {
  std::string request;
  char buffer[1024];
  while (request.size() < kMaxRequestHeaderBytes) {
    const int n = RecvSome(connection, buffer, sizeof(buffer));
    if (n <= 0) {
      break;
    }
    request.append(buffer, static_cast<std::size_t>(n));
    if (request.find("\r\n\r\n") != std::string::npos) {
      break;
    }
  }

  const std::string path = RequestPath(request);

  HttpResponse response;
  {
    // The baseline deliberately keeps the original blocking behavior of invoking the handler
    // while holding latch; the epoll backend copies the handler and releases it first.
    std::scoped_lock lock(impl.latch);
    const auto it = impl.routes.find(path);
    if (it == impl.routes.end()) {
      response.status = 404;
      response.body = "not found\n";
    } else {
      response = it->second();
    }
  }
  return SendAll(connection, SerializeResponse(response));
}

void RunBlockingLoop(HttpServerImpl &impl, Socket listener) {
  while (!impl.stop.load()) {
    if (!WaitReadable(listener, 100)) {
      continue;
    }
    const Socket connection = ::accept(listener, nullptr, nullptr);
    if (connection == kInvalidSocket) {
      continue;
    }
    HandleOneBlocking(impl, connection);
    CloseSocket(connection);
  }
}

auto StartBlocking(HttpServerImpl &impl, int port, std::string *error) -> bool {
  EnsureWinsock();
  const Socket listener = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listener == kInvalidSocket) {
    SetError(error, "cannot create metrics socket");
    return false;
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  if (impl.bind_address.empty() || impl.bind_address == "0.0.0.0") {
    address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (inet_pton(AF_INET, impl.bind_address.c_str(), &address.sin_addr) != 1) {
    CloseSocket(listener);
    SetError(error, "invalid metrics bind address: " + impl.bind_address);
    return false;
  }
  if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || listen(listener, 8) != 0) {
    CloseSocket(listener);
    SetError(error, "cannot bind metrics port " + std::to_string(port));
    return false;
  }
  impl.listener = listener;
  impl.active_backend = HttpIoBackend::kBlocking;
  impl.stop.store(false, std::memory_order_release);
  impl.thread = std::thread([&impl, listener]() { RunBlockingLoop(impl, listener); });
  return true;
}

#if defined(__linux__)
// ---------------------------------------------------------------------------
// Linux epoll backend.
//
// One event-loop thread owns epoll_fd, wake_fd, the listener and every Connection.
// Level-triggered epoll is used everywhere (no EPOLLET):
//   * connection starts in kReadingHeader with EPOLLIN only;
//   * once "\r\n\r\n" is buffered the resolved handler runs inline if no handler
//     thread pool is configured, or is submitted to handler_pool otherwise
//     (routes latch is released before invocation); the complete response is queued;
//   * the interest switches to EPOLLOUT only while kWritingResponse has bytes left;
//   * after the final byte is sent (or on timeout/error/EOF) the connection is erased,
//     closing its fd. Events that raced with the close carry the old unique token and
//     find no entry in the map, so an fd reused by a newer connection is never affected.
// Deadlines are steady_clock time points; epoll_wait's timeout is the ceiling of the
// nearest remaining deadline, and every wake-up expires overdue connections, so no
// sleep-polling or timerfd is needed with at most max_connections entries.
// ---------------------------------------------------------------------------

constexpr std::uint64_t kListenerToken = 0;
constexpr std::uint64_t kWakeToken = 1;
constexpr std::uint64_t kFirstConnectionToken = 2;
constexpr int kMaxEpollEvents = 128;

enum class ConnectionState : std::uint8_t {
  kReadingHeader,
  kWaitingHandler,  // handler offload: worker owns the copied handler; loop owns this connection
  kWritingResponse,
};

struct Connection {
  Connection() = default;
  ~Connection() {
    if (fd >= 0) {
      ::close(fd);
    }
  }
  Connection(const Connection &) = delete;
  auto operator=(const Connection &) -> Connection & = delete;
  Connection(Connection &&) = delete;
  auto operator=(Connection &&) -> Connection & = delete;

  int fd{-1};
  std::uint64_t token{0};
  ConnectionState state{ConnectionState::kReadingHeader};
  std::string request;  // header bytes read so far, never exceeds kMaxRequestHeaderBytes
  std::string output;   // serialized response being written (bounded by max_pending_output_bytes + fallback)
  std::size_t write_offset{0};
  std::uint32_t registered_events{0};
  std::chrono::steady_clock::time_point deadline{};
};

// Worker-to-loop hand-off: {token, complete wire}; the loop is the only reader/toucher of Connections.
struct HandlerCompletion {
  std::uint64_t token{0};
  std::string wire;
};

class HandlerMailbox {
 public:
  void Post(std::uint64_t token, std::string wire) {
    std::scoped_lock lock(mutex_);
    items_.push_back(HandlerCompletion{token, std::move(wire)});
  }

  auto TakeAll() -> std::vector<HandlerCompletion> {
    std::vector<HandlerCompletion> items;
    std::scoped_lock lock(mutex_);
    items.swap(items_);
    return items;
  }

 private:
  std::mutex mutex_;
  std::vector<HandlerCompletion> items_;
};

struct EpollContext {
  HttpServerImpl *impl{nullptr};
  int epoll_fd{-1};
  int wake_fd{-1};
  ThreadPool *handler_pool{nullptr};        // non-null only when handler offload is enabled
  std::shared_ptr<HandlerMailbox> mailbox;  // shared with in-flight worker tasks
  std::uint64_t next_token{kFirstConnectionToken};
  std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
};

auto UpdateInterest(EpollContext &ctx, Connection &connection, std::uint32_t events) -> bool {
  if (connection.registered_events == events) {
    return true;
  }
  epoll_event event{};
  event.events = events;
  event.data.u64 = connection.token;
  int rc = 0;
  do {
    rc = ::epoll_ctl(ctx.epoll_fd, EPOLL_CTL_MOD, connection.fd, &event);
  } while (rc != 0 && errno == EINTR);
  if (rc != 0) {
    return false;
  }
  connection.registered_events = events;
  return true;
}

void CloseConnection(EpollContext &ctx, std::uint64_t token) {
  // Erasing the owning unique_ptr closes the fd; Linux removes a closed fd from the
  // epoll interest list automatically. Any event already copied into the current
  // epoll_wait batch still carries this token and will miss in the map afterwards.
  ctx.connections.erase(token);
}

// Sends as much of connection.output as possible without blocking; closes once every byte is sent.
void FlushOutput(EpollContext &ctx, std::uint64_t token) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  while (connection.write_offset < connection.output.size()) {
    const ssize_t written = ::send(connection.fd, connection.output.data() + connection.write_offset,
                                   connection.output.size() - connection.write_offset, MSG_NOSIGNAL);
    if (written > 0) {
      connection.write_offset += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!UpdateInterest(ctx, connection, EPOLLOUT)) {
        CloseConnection(ctx, token);
      }
      return;
    }
    // EPIPE/ECONNRESET (peer already gone) or any other send error: drop the connection.
    CloseConnection(ctx, token);
    return;
  }
  CloseConnection(ctx, token);
}

// Queues one complete response, switches to EPOLLOUT and tries an immediate non-blocking flush.
// Inline responses start a fresh write deadline; offloaded ones keep the submission deadline.
void QueueAndFlush(EpollContext &ctx, std::uint64_t token, std::string wire, bool reset_deadline = true) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  std::string{}.swap(connection.request);
  connection.output = std::move(wire);
  connection.write_offset = 0;
  connection.state = ConnectionState::kWritingResponse;
  if (reset_deadline) {
    connection.deadline = std::chrono::steady_clock::now() + ctx.impl->options.write_timeout;
  }
  if (!UpdateInterest(ctx, connection, EPOLLOUT)) {
    CloseConnection(ctx, token);
    return;
  }
  FlushOutput(ctx, token);
}

void WakeEventFd(int wake_fd) {
  const std::uint64_t one = 1;
  ssize_t rc = 0;
  do {
    rc = ::write(wake_fd, &one, sizeof(one));
  } while (rc < 0 && errno == EINTR);
}

// Runs on a pool worker without touching Connection/epoll/route/deadline state; wire is final.
void RunOffloadedHandler(HttpServer::Handler handler, std::size_t max_output_bytes, std::uint64_t token,
                         std::shared_ptr<HandlerMailbox> mailbox, int wake_fd) {
  HttpResponse response{503, "handler error\n"};
  try {
    response = handler();
  } catch (...) {
    // Keep the pre-set fixed 503; the worker stays healthy for later tasks.
  }
  std::string wire = SerializeResponse(response);
  if (wire.size() > max_output_bytes) {
    wire = SerializeResponse(HttpResponse{503, "response too large\n"});
  }
  mailbox->Post(token, std::move(wire));
  WakeEventFd(wake_fd);
}

void DeliverCompletion(EpollContext &ctx, HandlerCompletion completion) {
  const auto it = ctx.connections.find(completion.token);
  if (it == ctx.connections.end() || it->second->state != ConnectionState::kWaitingHandler) {
    return;  // connection expired/closed meanwhile: late completion is intentionally ignored
  }
  QueueAndFlush(ctx, completion.token, std::move(completion.wire), false);
}

void DrainCompletions(EpollContext &ctx) {
  if (ctx.mailbox == nullptr) {
    return;
  }
  for (HandlerCompletion &completion : ctx.mailbox->TakeAll()) {
    DeliverCompletion(ctx, std::move(completion));
  }
}

// Event-loop thread: enqueue a matched route's handler; a full queue gets an immediate short 503.
void SubmitToHandlerPool(EpollContext &ctx, std::uint64_t token, HttpServer::Handler handler) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  const auto accepted =
      ctx.handler_pool->TrySubmit(RunOffloadedHandler, std::move(handler), ctx.impl->options.max_pending_output_bytes,
                                  token, ctx.mailbox, ctx.wake_fd);
  if (!accepted) {
    QueueAndFlush(ctx, token, SerializeResponse(HttpResponse{503, "server busy\n"}));
    return;
  }
  Connection &connection = *it->second;
  std::string{}.swap(connection.request);
  connection.state = ConnectionState::kWaitingHandler;
  connection.deadline = std::chrono::steady_clock::now() + ctx.impl->options.write_timeout;
  if (!UpdateInterest(ctx, connection, 0)) {
    CloseConnection(ctx, token);  // late completion for this token misses in the map
  }
}

void HandleRequest(EpollContext &ctx, std::uint64_t token) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  const Connection &connection = *it->second;
  HttpServerImpl &impl = *ctx.impl;

  const std::string path = RequestPath(connection.request);

  HttpServer::Handler handler;
  bool found = false;
  {
    std::lock_guard<std::mutex> lock(impl.latch);
    const auto route = impl.routes.find(path);
    if (route != impl.routes.end()) {
      handler = route->second;
      found = true;
    }
  }
  if (found && ctx.handler_pool != nullptr) {
    SubmitToHandlerPool(ctx, token, std::move(handler));
    return;
  }

  HttpResponse response;
  if (!found) {
    // Preserve the historical format exactly: the 404 marker is only in the body;
    // the status line follows the "status == 200 ? 200 OK : 503 Service Unavailable" rule.
    response.status = 404;
    response.body = "not found\n";
  } else {
    // Runs inline on the event-loop thread with impl.latch released, so Route() and
    // concurrent readers are not blocked while the handler executes.
    response = handler();
  }

  std::string wire = SerializeResponse(response);
  if (wire.size() > impl.options.max_pending_output_bytes) {
    // Only one response is ever queued per connection and nothing has been sent yet.
    // Replace the oversized response with a fixed small 503; that fallback is explicitly
    // exempt from the configured limit so the client still receives an explicit answer.
    wire = SerializeResponse(HttpResponse{503, "response too large\n"});
  }
  QueueAndFlush(ctx, token, std::move(wire));
}

void HandleReadable(EpollContext &ctx, std::uint64_t token) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  char buffer[4096];
  for (;;) {
    if (connection.request.size() >= kMaxRequestHeaderBytes) {
      // Buffer is full and still has no "\r\n\r\n": the header is oversized.
      QueueAndFlush(ctx, token, SerializeResponse(HttpResponse{503, "request header too large\n"}));
      return;
    }
    const std::size_t room = kMaxRequestHeaderBytes - connection.request.size();
    const std::size_t want = std::min<std::size_t>(sizeof(buffer), room);
    const ssize_t received = ::recv(connection.fd, buffer, want, 0);
    if (received > 0) {
      connection.request.append(buffer, static_cast<std::size_t>(received));
      if (connection.request.find("\r\n\r\n") != std::string::npos) {
        // Only a complete header block is routed; bytes after "\r\n\r\n" are ignored
        // (no keep-alive, no pipelining: the connection closes after this response).
        HandleRequest(ctx, token);
        return;
      }
      continue;
    }
    if (received == 0) {
      // EOF before a complete header (connect-and-close or half request): drop silently.
      CloseConnection(ctx, token);
      return;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return;
    }
    CloseConnection(ctx, token);
    return;
  }
}

// Best-effort rejection for a connection accepted while max_connections is already
// reached: send one short 503, drain whatever request bytes already arrived (so close()
// can send FIN instead of RST when possible), then close. The connection is never added
// to the connection map, so it does not count against (or exceed) max_connections and
// cannot block the accept loop because the socket is non-blocking.
void RejectExcessConnection(int fd) {
  static const std::string kWire = SerializeResponse(HttpResponse{503, "too many connections\n"});
  std::size_t sent = 0;
  while (sent < kWire.size()) {
    const ssize_t n = ::send(fd, kWire.data() + sent, kWire.size() - sent, MSG_NOSIGNAL);
    if (n > 0) {
      sent += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  char drain[1024];
  std::size_t drained = 0;
  while (drained < kMaxRequestHeaderBytes) {
    const ssize_t n = ::recv(fd, drain, sizeof(drain), MSG_DONTWAIT);
    if (n > 0) {
      drained += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  ::close(fd);
}

void AcceptConnections(EpollContext &ctx, int listener) {
  for (;;) {
    const int fd = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return;
      }
      if (errno == ECONNABORTED) {
        continue;
      }
      // EMFILE/ENFILE/ENOBUFS/...: leave the rest queued for a later wake-up instead of spinning.
      return;
    }

    HttpServerImpl &impl = *ctx.impl;
    if (ctx.connections.size() >= impl.options.max_connections) {
      RejectExcessConnection(fd);
      continue;
    }

    auto connection = std::make_unique<Connection>();
    connection->fd = fd;
    connection->token = ctx.next_token++;
    connection->state = ConnectionState::kReadingHeader;
    connection->registered_events = EPOLLIN;
    connection->deadline = std::chrono::steady_clock::now() + impl.options.header_timeout;

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = connection->token;
    if (::epoll_ctl(ctx.epoll_fd, EPOLL_CTL_ADD, fd, &event) != 0) {
      // connection's destructor closes fd.
      continue;
    }
    ctx.connections.emplace(connection->token, std::move(connection));
  }
}

void DrainWakeFd(int wake_fd) {
  std::uint64_t value = 0;
  for (;;) {
    const ssize_t n = ::read(wake_fd, &value, sizeof(value));
    if (n > 0) {
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return;  // EAGAIN once every Stop() wake-up has been consumed
  }
}

auto ComputeWaitTimeout(const EpollContext &ctx) -> int {
  if (ctx.connections.empty()) {
    return -1;  // woken by listener, eventfd from Stop(), or EINTR
  }
  const auto now = std::chrono::steady_clock::now();
  auto nearest = std::chrono::steady_clock::time_point::max();
  for (const auto &entry : ctx.connections) {
    nearest = std::min(nearest, entry.second->deadline);
  }
  if (nearest <= now) {
    return 0;
  }
  const auto remaining_ms = std::chrono::ceil<std::chrono::milliseconds>(nearest - now).count();
  const auto bounded = std::min<long long>(remaining_ms, std::numeric_limits<int>::max());
  return static_cast<int>(std::max<long long>(bounded, 0));
}

void ExpireConnections(EpollContext &ctx) {
  const auto now = std::chrono::steady_clock::now();
  for (auto it = ctx.connections.begin(); it != ctx.connections.end();) {
    if (it->second->deadline <= now) {
      it = ctx.connections.erase(it);  // Connection destructor closes fd
    } else {
      ++it;
    }
  }
}

enum class WaitResult : std::uint8_t {
  kReady,
  kInterrupted,
  kFailed,
};

// One epoll_wait call. EINTR is reported separately so the loop can re-check the stop
// flag without expiring connections first, matching the pre-refactor control flow.
auto WaitForEvents(int epoll_fd, epoll_event *events, int timeout_ms, int *ready_out) -> WaitResult {
  const int ready = ::epoll_wait(epoll_fd, events, kMaxEpollEvents, timeout_ms);
  if (ready < 0) {
    return errno == EINTR ? WaitResult::kInterrupted : WaitResult::kFailed;
  }
  *ready_out = ready;
  return WaitResult::kReady;
}

// Dispatches one ready event by its token: wake eventfd, listener, or connection.
// Listener, wake and connection tokens are disjoint; connection tokens are never reused,
// so an event for a connection closed earlier in this batch misses in the map and is ignored.
void HandleReadyEvent(EpollContext &ctx, int listener, int wake_fd, const epoll_event &event) {
  const std::uint64_t token = event.data.u64;
  const std::uint32_t event_mask = event.events;
  if (token == kWakeToken) {
    DrainWakeFd(wake_fd);
    DrainCompletions(ctx);
    return;
  }
  if (token == kListenerToken) {
    if ((event_mask & (EPOLLIN | EPOLLERR | EPOLLHUP)) != 0) {
      AcceptConnections(ctx, listener);
    }
    return;
  }
  const auto connection_it = ctx.connections.find(token);
  if (connection_it == ctx.connections.end()) {
    // Stale event for a connection already closed in this batch: ignore by token.
    return;
  }
  if (connection_it->second->state == ConnectionState::kWaitingHandler) {
    if ((event_mask & (EPOLLERR | EPOLLHUP)) != 0) {
      CloseConnection(ctx, token);  // peer gone while the handler runs; late completion is ignored
    }
    return;
  }
  if (connection_it->second->state == ConnectionState::kReadingHeader) {
    if ((event_mask & (EPOLLIN | EPOLLERR | EPOLLHUP)) != 0) {
      HandleReadable(ctx, token);
    }
    return;
  }
  if ((event_mask & (EPOLLOUT | EPOLLERR | EPOLLHUP)) != 0) {
    FlushOutput(ctx, token);
  }
}

// handler_pool lives on the loop thread and is destroyed after the loop closes connections, so Stop()'s
// join also joins every worker before wake_fd closes; workers keep only the shared mailbox and wake_fd.
void RunEpollLoop(HttpServerImpl &impl, int listener, int epoll_fd, int wake_fd,
                  std::shared_ptr<ThreadPool> handler_pool) {
  EpollContext ctx;
  ctx.impl = &impl;
  ctx.epoll_fd = epoll_fd;
  ctx.wake_fd = wake_fd;
  ctx.handler_pool = handler_pool.get();
  if (ctx.handler_pool != nullptr) {
    ctx.mailbox = std::make_shared<HandlerMailbox>();
  }

  epoll_event events[kMaxEpollEvents];
  while (!impl.stop.load(std::memory_order_acquire)) {
    // Drain before sleeping too; eventfd wake-ups are sticky so a later completion still wakes epoll.
    DrainCompletions(ctx);
    const int timeout_ms = ComputeWaitTimeout(ctx);
    int ready = 0;
    const WaitResult result = WaitForEvents(epoll_fd, events, timeout_ms, &ready);
    if (result == WaitResult::kInterrupted) {
      continue;
    }
    if (result == WaitResult::kFailed) {
      break;  // unrecoverable epoll_wait error: exit loop; Stop() joins and cleans up fds
    }
    for (int i = 0; i < ready; ++i) {
      HandleReadyEvent(ctx, listener, wake_fd, events[i]);
    }
    ExpireConnections(ctx);
  }
  // Close every in-flight connection before Stop() joins this thread. The listener,
  // epoll and eventfd descriptors are intentionally left open here and closed by
  // Stop() only after join(), so a concurrent Stop() can always write to wake_fd.
  ctx.connections.clear();
}

void CloseBackendResources(HttpServerImpl &impl);

auto StartEpoll(HttpServerImpl &impl, int port, std::string *error) -> bool {
  const int listener = static_cast<int>(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (listener < 0) {
    SetError(error, "cannot create metrics socket");
    return false;
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  if (impl.bind_address.empty() || impl.bind_address == "0.0.0.0") {
    address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (::inet_pton(AF_INET, impl.bind_address.c_str(), &address.sin_addr) != 1) {
    ::close(listener);
    SetError(error, "invalid metrics bind address: " + impl.bind_address);
    return false;
  }
  if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(listener, 8) != 0) {
    ::close(listener);
    SetError(error, "cannot bind metrics port " + std::to_string(port));
    return false;
  }

  const int epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
  if (epoll_fd < 0) {
    ::close(listener);
    SetError(error, "cannot create epoll instance");
    return false;
  }
  const int wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (wake_fd < 0) {
    ::close(epoll_fd);
    ::close(listener);
    SetError(error, "cannot create wakeup eventfd");
    return false;
  }

  epoll_event listener_event{};
  listener_event.events = EPOLLIN;
  listener_event.data.u64 = kListenerToken;
  if (::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, listener, &listener_event) != 0) {
    ::close(wake_fd);
    ::close(epoll_fd);
    ::close(listener);
    SetError(error, "cannot register metrics listener with epoll");
    return false;
  }
  epoll_event wake_event{};
  wake_event.events = EPOLLIN;
  wake_event.data.u64 = kWakeToken;
  if (::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, wake_fd, &wake_event) != 0) {
    ::close(wake_fd);
    ::close(epoll_fd);
    ::close(listener);
    SetError(error, "cannot register wakeup eventfd with epoll");
    return false;
  }

  impl.listener = listener;
  impl.epoll_fd = epoll_fd;
  impl.wake_fd = wake_fd;
  impl.active_backend = HttpIoBackend::kEpoll;
  impl.stop.store(false, std::memory_order_release);
  std::shared_ptr<ThreadPool> handler_pool;
  if (impl.options.handler_threads > 0) {
    try {
      handler_pool = std::make_shared<ThreadPool>(impl.options.handler_threads, impl.options.max_pending_handler_tasks);
    } catch (...) {
      CloseBackendResources(impl);
      SetError(error, "cannot start handler thread pool");
      return false;
    }
  }
  try {
    impl.thread = std::thread([&impl, listener, epoll_fd, wake_fd, handler_pool]() {
      RunEpollLoop(impl, listener, epoll_fd, wake_fd, handler_pool);
    });
  } catch (...) {
    CloseBackendResources(impl);
    SetError(error, "cannot start metrics thread");
    return false;
  }
  return true;
}
#endif  // defined(__linux__)

void CloseBackendResources(HttpServerImpl &impl) {
  if (impl.listener != kInvalidSocket) {
    CloseSocket(impl.listener);
    impl.listener = kInvalidSocket;
  }
#if defined(__linux__)
  if (impl.epoll_fd >= 0) {
    ::close(impl.epoll_fd);
    impl.epoll_fd = -1;
  }
  if (impl.wake_fd >= 0) {
    ::close(impl.wake_fd);
    impl.wake_fd = -1;
  }
#endif
}

}  // namespace

HttpServer::HttpServer(int port) : port_(port), impl_(std::make_unique<HttpServerImpl>(HttpServerOptions{})) {}

HttpServer::HttpServer(int port, HttpServerOptions options)
    : port_(port), impl_(std::make_unique<HttpServerImpl>(options)) {}

HttpServer::~HttpServer() { Stop(); }

void HttpServer::SetBindAddress(std::string bind_address) { impl_->bind_address = std::move(bind_address); }

void HttpServer::Route(const std::string &path, Handler handler) {
  std::scoped_lock lock(impl_->latch);
  impl_->routes[path] = std::move(handler);
}

auto HttpServer::Start(std::string *error) -> bool {
  if (impl_->thread.joinable()) {
    // A second Start() while running failed to bind in the old implementation too.
    SetError(error, "cannot bind metrics port " + std::to_string(port_));
    return false;
  }
  // Reap any descriptors left by a loop that exited on its own (fatal epoll error).
  CloseBackendResources(*impl_);

  HttpIoBackend backend = impl_->options.backend;
#if defined(__linux__)
  if (backend == HttpIoBackend::kAuto) {
    backend = HttpIoBackend::kEpoll;
  }
  if (backend == HttpIoBackend::kEpoll) {
    return StartEpoll(*impl_, port_, error);
  }
  return StartBlocking(*impl_, port_, error);
#else
  if (backend == HttpIoBackend::kEpoll) {
    SetError(error, "epoll backend is not supported on this platform");
    return false;
  }
  // kAuto and kBlocking both keep the original blocking backend off Linux.
  return StartBlocking(*impl_, port_, error);
#endif
}

void HttpServer::Stop() {
  HttpServerImpl &impl = *impl_;
  impl.stop.store(true, std::memory_order_release);
  if (!impl.thread.joinable()) {
    CloseBackendResources(impl);
    return;
  }
  if (impl.thread.get_id() == std::this_thread::get_id()) {
    // Calling Stop() from the event-loop thread is not supported (self-join would deadlock).
    // Record the request and return; a later external Stop()/destructor joins the thread.
    return;
  }
#if defined(__linux__)
  if (impl.active_backend == HttpIoBackend::kEpoll && impl.wake_fd >= 0) {
    // Wake epoll_wait immediately; Stop() must not wait for header/write/handler timeouts.
    WakeEventFd(impl.wake_fd);
  }
  if (impl.active_backend == HttpIoBackend::kEpoll && ThreadPool::OnWorkerThread()) {
    // A handler worker cannot join the event-loop thread/pool it belongs to: only request
    // shutdown and return; an external Stop()/destructor completes the joins and cleanup.
    return;
  }
#endif
  impl.thread.join();
  // The loop thread has exited, closed all connections and joined its handler pool; only
  // now is it safe to close the listener/epoll/eventfd descriptors.
  CloseBackendResources(impl);
}

}  // namespace bustub::replication
