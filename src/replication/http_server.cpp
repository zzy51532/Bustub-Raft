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

// 请求头缓冲区上限（含结尾的 CRLFCRLF）。"\r\n\r\n" 未完全落在前 8192 字节内的
// 请求会以一个简短的 503 拒绝。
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
  // max_pending_output_bytes 有意不做夹取：0 是合法值，会让每个
  // 应用层应答回退为固定的短 503 "response too large\n"。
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
 * 单个 HttpServer 的全部可变状态。放在公共头之外，
 * 避免 <sys/epoll.h> 与 Windows socket 头泄漏给包含方。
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
// 共享的应答序列化（与原阻塞后端的字节格式完全一致）。
// ---------------------------------------------------------------------------

auto SerializeResponse(const HttpResponse &response) -> std::string {
  const std::string status_text = response.status == 200 ? "200 OK" : "503 Service Unavailable";
  const std::string header =
      "HTTP/1.1 " + status_text +
      "\r\nContent-Type: text/plain; version=0.0.4\r\nContent-Length: " + std::to_string(response.body.size()) +
      "\r\nConnection: close\r\n\r\n";
  return header + response.body;
}

// 与原 HandleOne() 相同的 path 语义：只有以 "GET " 开头的请求
// 才有 path；其它（POST/HEAD/垃圾数据）都映射为 "/"。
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
// 原阻塞后端（kBlocking / Windows / 非 Linux 的 kAuto）。
// 行为保持不变，包括 Start() 的错误字符串与应答字节。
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
    // 基线有意保留原阻塞行为：持 latch 时调用 handler；
    // epoll 后端则先复制 handler 并释放 latch。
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
// Linux epoll 后端。
//
// 单个事件循环线程独占 epoll_fd、wake_fd、listener 与所有 Connection。
// 全程使用水平触发 epoll（不用 EPOLLET）：
//   * 连接从 kReadingHeader 开始，只关注 EPOLLIN；
//   * 缓冲到 "\r\n\r\n" 后，未配置 handler 线程池时解析出的 handler 内联执行，
//     否则提交到 handler_pool（调用前已释放 routes latch）；完整应答入队；
//   * 仅当 kWritingResponse 仍有剩余字节时，关注事件才切换为 EPOLLOUT；
//   * 最后一个字节发出后（或超时/出错/EOF）擦除连接并关闭其 fd。与关闭竞态的
//     事件携带旧唯一 token，在映射表中找不到条目，因此被新连接复用的 fd 不受影响。
// 截止时间使用 steady_clock 时间点；epoll_wait 的超时取最近剩余截止时间的向上取整，
// 每次唤醒都会让已过期的连接到期，因此在至多 max_connections 个条目时
// 无需 sleep 轮询或 timerfd。
// ---------------------------------------------------------------------------

constexpr std::uint64_t kListenerToken = 0;
constexpr std::uint64_t kWakeToken = 1;
constexpr std::uint64_t kFirstConnectionToken = 2;
constexpr int kMaxEpollEvents = 128;

enum class ConnectionState : std::uint8_t {
  kReadingHeader,
  kWaitingHandler,  // handler 卸载：worker 持有复制的 handler；事件循环持有本连接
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
  std::string request;  // 至今已读的请求头字节数，不会超过 kMaxRequestHeaderBytes
  std::string output;   // 正在写出的序列化应答（受 max_pending_output_bytes + 回退限制）
  std::size_t write_offset{0};
  std::uint32_t registered_events{0};
  std::chrono::steady_clock::time_point deadline{};
};

// worker 到事件循环的交接：{token, 完整 wire}；事件循环是 Connections 的唯一读者/操作者。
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
  ThreadPool *handler_pool{nullptr};        // 仅在启用 handler 卸载时非空
  std::shared_ptr<HandlerMailbox> mailbox;  // 与在途 worker 任务共享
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
  // 擦除所属的 unique_ptr 会关闭 fd；Linux 会自动把已关闭的 fd 从
  // epoll 关注列表移除。已拷贝进当前 epoll_wait 批次的任何事件
  // 仍携带该 token，之后在映射表中查不到对应条目。
  ctx.connections.erase(token);
}

// 不阻塞地尽量发送 connection.output；全部字节发完后关闭连接。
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
    // EPIPE/ECONNRESET（对端已断开）或任何其它 send 错误：丢弃连接。
    CloseConnection(ctx, token);
    return;
  }
  CloseConnection(ctx, token);
}

// 入队一个完整应答，切换到 EPOLLOUT 并立即尝试一次非阻塞 flush。
// 内联应答设置新的写截止时间；卸载应答沿用提交时的截止时间。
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

// 在线程池 worker 上运行，不触碰 Connection/epoll/route/deadline 状态；wire 已最终确定。
void RunOffloadedHandler(HttpServer::Handler handler, std::size_t max_output_bytes, std::uint64_t token,
                         std::shared_ptr<HandlerMailbox> mailbox, int wake_fd) {
  HttpResponse response{503, "handler error\n"};
  try {
    response = handler();
  } catch (...) {
    // 保留预先设置的固定 503；worker 保持健康以处理后续任务。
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
    return;  // 期间连接已过期/关闭：有意忽略迟到的完成结果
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

// 事件循环线程：将已匹配路由的 handler 入队；队列满时立即返回简短的 503。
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
    CloseConnection(ctx, token);  // 该 token 的迟到完成结果在映射表中落空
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
    // 精确保留历史格式：404 标记只出现在 body 中；
    // 状态行遵循 "status == 200 ? 200 OK : 503 Service Unavailable" 规则。
    response.status = 404;
    response.body = "not found\n";
  } else {
    // 在事件循环线程上内联运行，此时 impl.latch 已释放，因此 handler
    // 执行期间 Route() 与并发读者不会被阻塞。
    response = handler();
  }

  std::string wire = SerializeResponse(response);
  if (wire.size() > impl.options.max_pending_output_bytes) {
    // 每个连接至多入队一个应答，且此时尚未发送任何字节。
    // 用固定的短 503 替换超限应答；该回退明确豁免于配置的上限，
    // 以保证客户端仍能收到明确答复。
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
      // 缓冲区已满且仍没有 "\r\n\r\n"：请求头超长。
      QueueAndFlush(ctx, token, SerializeResponse(HttpResponse{503, "request header too large\n"}));
      return;
    }
    const std::size_t room = kMaxRequestHeaderBytes - connection.request.size();
    const std::size_t want = std::min<std::size_t>(sizeof(buffer), room);
    const ssize_t received = ::recv(connection.fd, buffer, want, 0);
    if (received > 0) {
      connection.request.append(buffer, static_cast<std::size_t>(received));
      if (connection.request.find("\r\n\r\n") != std::string::npos) {
        // 只有完整的请求头块会被路由；"\r\n\r\n" 之后的字节被忽略
        // （无 keep-alive、无 pipelining：本应答发出后即关闭连接）。
        HandleRequest(ctx, token);
        return;
      }
      continue;
    }
    if (received == 0) {
      // 完整请求头之前遇到 EOF（连上即关或半截请求）：静默丢弃。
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

// 对 max_connections 已满时 accept 到的连接做尽力拒绝：发送一个简短的 503，
// 排空已到达的所有请求字节（以便 close() 尽可能发送 FIN 而非 RST），然后关闭。
// 该连接从不加入连接映射表，因此既不计入（也不会超出）max_connections，
// 又因为 socket 是非阻塞的，不会阻塞 accept 循环。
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
      // EMFILE/ENFILE/ENOBUFS/...：把其余连接留给之后的唤醒，而不是空转。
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
      // connection 的析构函数关闭 fd。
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
    return;  // 所有 Stop() 唤醒都被消费完后返回 EAGAIN
  }
}

auto ComputeWaitTimeout(const EpollContext &ctx) -> int {
  if (ctx.connections.empty()) {
    return -1;  // 被 listener、Stop() 的 eventfd 或 EINTR 唤醒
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
      it = ctx.connections.erase(it);  // Connection 析构函数关闭 fd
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

// 一次 epoll_wait 调用。EINTR 单独上报，使循环可以先重查 stop 标志
// 而不用先让连接过期，与重构前的控制流一致。
auto WaitForEvents(int epoll_fd, epoll_event *events, int timeout_ms, int *ready_out) -> WaitResult {
  const int ready = ::epoll_wait(epoll_fd, events, kMaxEpollEvents, timeout_ms);
  if (ready < 0) {
    return errno == EINTR ? WaitResult::kInterrupted : WaitResult::kFailed;
  }
  *ready_out = ready;
  return WaitResult::kReady;
}

// 按 token 分发一个就绪事件：eventfd 唤醒、listener 或某个连接。
// listener、wake 与连接 token 互不重叠；连接 token 从不复用，
// 因此本批次中更早关闭的连接的事件在映射表中落空并被忽略。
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
    // 本批次中已关闭连接的旧事件：按 token 忽略。
    return;
  }
  if (connection_it->second->state == ConnectionState::kWaitingHandler) {
    if ((event_mask & (EPOLLERR | EPOLLHUP)) != 0) {
      CloseConnection(ctx, token);  // handler 运行期间对端已断开；迟到完成结果被忽略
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

// handler_pool 归属事件循环线程，并在循环关闭连接之后销毁，因此 Stop() 的 join
// 也会在 wake_fd 关闭前 join 所有 worker；worker 只持有共享 mailbox 与 wake_fd。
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
    // 睡眠前同样先排空；eventfd 唤醒是粘性的，因此之后的完成仍能唤醒 epoll。
    DrainCompletions(ctx);
    const int timeout_ms = ComputeWaitTimeout(ctx);
    int ready = 0;
    const WaitResult result = WaitForEvents(epoll_fd, events, timeout_ms, &ready);
    if (result == WaitResult::kInterrupted) {
      continue;
    }
    if (result == WaitResult::kFailed) {
      break;  // 不可恢复的 epoll_wait 错误：退出循环；由 Stop() join 并清理 fd
    }
    for (int i = 0; i < ready; ++i) {
      HandleReadyEvent(ctx, listener, wake_fd, events[i]);
    }
    ExpireConnections(ctx);
  }
  // 在 Stop() join 本线程之前关闭所有在途连接。listener、epoll 与 eventfd
  // 描述符有意在这里保持打开，只由 Stop() 在 join() 之后关闭，
  // 这样并发的 Stop() 始终可以写 wake_fd。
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
    // 旧实现在运行期间再次 Start() 同样会因 bind 失败。
    SetError(error, "cannot bind metrics port " + std::to_string(port_));
    return false;
  }
  // 回收自行退出的循环（致命 epoll 错误）可能遗留的描述符。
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
  // 非 Linux 平台上 kAuto 与 kBlocking 都保留原阻塞后端。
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
    // 不支持在事件循环线程内调用 Stop()（自 join 会死锁）。
    // 只登记停止请求并返回，由之后的外部 Stop()/析构函数完成 join。
    return;
  }
#if defined(__linux__)
  if (impl.active_backend == HttpIoBackend::kEpoll && impl.wake_fd >= 0) {
    // 立即唤醒 epoll_wait；Stop() 不能等待请求头/写/handler 超时。
    WakeEventFd(impl.wake_fd);
  }
  if (impl.active_backend == HttpIoBackend::kEpoll && ThreadPool::OnWorkerThread()) {
    // handler worker 不能 join 它所属的事件循环线程/线程池：只登记停止请求并返回，
    // 由外部 Stop()/析构函数完成 join 与清理。
    return;
  }
#endif
  impl.thread.join();
  // 事件循环线程已退出、关闭全部连接并 join 其 handler 线程池；
  // 此时才可以安全关闭 listener/epoll/eventfd 描述符。
  CloseBackendResources(impl);
}

}  // namespace bustub::replication
