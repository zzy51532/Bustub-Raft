//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_server.cpp
//
// Identification: src/replication/sql_ingress_server.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// Phase 2B：可选 SQL 客户端事件驱动入口 —— 公开 API、选项夹取与 Linux 生命周期。
//
// 本 TU 负责 SqlIngressServer 的构造/析构、Start/Stop、可观测计数与 Linux 资源生命周期
// （非阻塞 listener、epoll、eventfd、ThreadPool、reactor 线程的创建与回收）。epoll reactor
// 与 SQL 协议状态机在 sql_ingress_reactor.cpp；共享类型在 sql_ingress_internal.h。
//
// Start 失败不留线程/fd；Stop 幂等、可从外部线程调用，先唤醒并 join reactor（其退出时销毁
// ThreadPool：等待正在执行的 handler、join 全部 worker），再关闭 listener/epoll/eventfd。
// 组件支持 Stop 后再次 Start；ReplicaServer 本身仍遵守一次性生命周期（Stop 后不可重启）。
//
//===----------------------------------------------------------------------===//

#include "sql_ingress_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>

#if defined(__linux__)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace bustub::replication {

namespace {

// 选项夹取范围：HTTP 后端的同类约束（timeout ∈ [1ms, 24h]、worker ≤ 64、队列/连接 ≥ 1）。
constexpr std::size_t kMaxWorkerThreads = 64;
constexpr int kMinTimeoutMs = 1;
constexpr int kMaxTimeoutMs = 24 * 60 * 60 * 1000;
#if defined(__linux__)
constexpr int kListenBacklog = 128;
#endif

auto SanitizeOptions(SqlIngressOptions options) -> SqlIngressOptions {
  options.worker_threads = std::clamp<std::size_t>(options.worker_threads, 1, kMaxWorkerThreads);
  options.max_pending_tasks = std::max<std::size_t>(1, options.max_pending_tasks);
  options.max_connections = std::max<std::size_t>(1, options.max_connections);
  options.read_timeout_ms = std::clamp(options.read_timeout_ms, kMinTimeoutMs, kMaxTimeoutMs);
  options.write_timeout_ms = std::clamp(options.write_timeout_ms, kMinTimeoutMs, kMaxTimeoutMs);
  return options;
}

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

}  // namespace

SqlIngressServerImpl::SqlIngressServerImpl(int port_value, SqlIngressServer::SqlHandler handler_value,
                                           std::string token_value, SqlIngressOptions requested)
    : port(port_value),
      handler(std::move(handler_value)),
      auth_token(std::move(token_value)),
      options(SanitizeOptions(std::move(requested))),
      stats(std::make_shared<sql_ingress_internal::HandlerTaskStats>()) {}

#if defined(__linux__)
namespace {

auto Milliseconds(int ms) -> std::chrono::steady_clock::duration { return std::chrono::milliseconds(ms); }

}  // namespace

/** 唤醒 eventfd（每次 +1；reactor 读到 EAGAIN 排空）。worker 完成、Start/Stop 均用它。 */
void WakeSqlIngressEventFd(int wake_fd) {
  const std::uint64_t one = 1;
  ssize_t rc = 0;
  do {
    rc = ::write(wake_fd, &one, sizeof(one));
  } while (rc < 0 && errno == EINTR);
}

namespace {

void CloseBackendResources(SqlIngressServerImpl &impl) {
  if (impl.listener >= 0) {
    ::close(impl.listener);
    impl.listener = -1;
  }
  if (impl.epoll_fd >= 0) {
    ::close(impl.epoll_fd);
    impl.epoll_fd = -1;
  }
  if (impl.wake_fd >= 0) {
    ::close(impl.wake_fd);
    impl.wake_fd = -1;
  }
}

auto RegisterEpollFd(int epoll_fd, int fd, std::uint64_t token) -> bool {
  epoll_event event{};
  event.events = EPOLLIN;
  event.data.u64 = token;
  return ::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) == 0;
}

/** 创建非阻塞监听 socket：端口/地址校验、SO_REUSEADDR、bind、listen(128)。失败返回 -1 并写 error。 */
auto OpenListener(const SqlIngressServerImpl &impl, std::string *error) -> int {
  if (impl.port <= 0 || impl.port > 65535) {
    SetError(error, "invalid sql ingress port: " + std::to_string(impl.port));
    return -1;
  }
  const int listener = static_cast<int>(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (listener < 0) {
    SetError(error, "cannot create sql ingress socket");
    return -1;
  }
  int reuse = 1;
  ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<std::uint16_t>(impl.port));
  if (impl.options.bind_address.empty() || impl.options.bind_address == "0.0.0.0") {
    address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (::inet_pton(AF_INET, impl.options.bind_address.c_str(), &address.sin_addr) != 1) {
    ::close(listener);
    SetError(error, "invalid sql ingress bind address: " + impl.options.bind_address);
    return -1;
  }
  if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    ::close(listener);
    SetError(error, "cannot bind sql ingress port " + std::to_string(impl.port));
    return -1;
  }
  if (::listen(listener, kListenBacklog) != 0) {
    ::close(listener);
    SetError(error, "cannot listen on sql ingress port " + std::to_string(impl.port));
    return -1;
  }
  return listener;
}

/** Linux epoll 启动：listener + epoll + eventfd + 有界 ThreadPool + reactor 线程；任一步失败清理干净。 */
auto StartLinux(SqlIngressServerImpl &impl, std::string *error) -> bool {
  const int listener = OpenListener(impl, error);
  if (listener < 0) {
    return false;
  }
  const int epoll_fd = ::epoll_create1(EPOLL_CLOEXEC);
  if (epoll_fd < 0) {
    ::close(listener);
    SetError(error, "cannot create sql ingress epoll instance");
    return false;
  }
  const int wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (wake_fd < 0) {
    ::close(epoll_fd);
    ::close(listener);
    SetError(error, "cannot create sql ingress wakeup eventfd");
    return false;
  }
  if (!RegisterEpollFd(epoll_fd, listener, kSqlIngressListenerToken) ||
      !RegisterEpollFd(epoll_fd, wake_fd, kSqlIngressWakeToken)) {
    ::close(wake_fd);
    ::close(epoll_fd);
    ::close(listener);
    SetError(error, "cannot register sql ingress descriptors with epoll");
    return false;
  }
  std::shared_ptr<ThreadPool> pool;
  try {
    pool = std::make_shared<ThreadPool>(impl.options.worker_threads, impl.options.max_pending_tasks);
  } catch (...) {
    ::close(wake_fd);
    ::close(epoll_fd);
    ::close(listener);
    SetError(error, "cannot start sql ingress worker pool");
    return false;
  }
  impl.listener = listener;
  impl.epoll_fd = epoll_fd;
  impl.wake_fd = wake_fd;
  impl.stop.store(false, std::memory_order_release);
  impl.running.store(true, std::memory_order_release);
  try {
    impl.reactor_thread = std::thread([&impl, listener, epoll_fd, wake_fd, pool = std::move(pool)]() mutable {
      RunSqlIngressReactor(impl, listener, epoll_fd, wake_fd, std::move(pool));
    });
  } catch (...) {
    CloseBackendResources(impl);
    impl.running.store(false, std::memory_order_release);
    SetError(error, "cannot start sql ingress reactor thread");
    return false;
  }
  return true;
}

}  // namespace
#endif  // defined(__linux__)

SqlIngressServer::SqlIngressServer(int port, SqlHandler handler, std::string auth_token, SqlIngressOptions options)
    : port_(port),
      impl_(std::make_unique<SqlIngressServerImpl>(port, std::move(handler), std::move(auth_token), options)) {}

SqlIngressServer::~SqlIngressServer() { Stop(); }

auto SqlIngressServer::Start(std::string *error) -> bool {
  if (error != nullptr) {
    error->clear();
  }
  SqlIngressServerImpl &impl = *impl_;
  std::scoped_lock lock(impl.stop_latch);
#if defined(__linux__)
  if (impl.reactor_thread.joinable()) {
    SetError(error, "sql ingress already running on port " + std::to_string(impl.port));
    return false;
  }
  CloseBackendResources(impl);  // 回收异常退出循环可能遗留的 fd（正常 Stop 后均为 -1）
  return StartLinux(impl, error);
#else
  SetError(error, "sql ingress requires Linux epoll (unsupported platform)");
  return false;
#endif
}

void SqlIngressServer::Stop() {
  SqlIngressServerImpl &impl = *impl_;
#if defined(__linux__)
  if (impl.reactor_thread.joinable()) {
    if (impl.reactor_thread.get_id() == std::this_thread::get_id()) {
      // reactor 线程内自停不能 join 自己：只登记请求并唤醒，由之后的外部 Stop/析构完成 join。
      impl.stop.store(true, std::memory_order_release);
      WakeSqlIngressEventFd(impl.wake_fd);
      return;
    }
    if (ThreadPool::OnWorkerThread()) {
      // handler 所在 worker 不能 join 它所属的 reactor/ThreadPool：只登记请求并立即返回（同 HttpServer）。
      impl.stop.store(true, std::memory_order_release);
      WakeSqlIngressEventFd(impl.wake_fd);
      return;
    }
  }
#endif
  std::scoped_lock lock(impl.stop_latch);
  impl.stop.store(true, std::memory_order_release);
#if defined(__linux__)
  if (impl.reactor_thread.joinable()) {
    WakeSqlIngressEventFd(impl.wake_fd);
    impl.reactor_thread.join();
  }
  CloseBackendResources(impl);
  impl.stats->queued.store(0, std::memory_order_relaxed);
  impl.stats->running.store(0, std::memory_order_relaxed);
#endif
  impl.running.store(false, std::memory_order_release);
}

auto SqlIngressServer::Running() const -> bool { return impl_->running.load(std::memory_order_acquire); }

auto SqlIngressServer::ConnectionCount() const -> std::size_t {
  return impl_->active_connections.load(std::memory_order_relaxed);
}

auto SqlIngressServer::RejectedCount() const -> std::uint64_t {
  return impl_->rejected_total.load(std::memory_order_relaxed);
}

auto SqlIngressServer::BusyCount() const -> std::uint64_t { return impl_->busy_total.load(std::memory_order_relaxed); }

auto SqlIngressServer::RequestCount() const -> std::uint64_t {
  return impl_->frames_total.load(std::memory_order_relaxed);
}

auto SqlIngressServer::QueuedHandlerTasks() const -> std::size_t {
  return impl_->stats->queued.load(std::memory_order_relaxed);
}

auto SqlIngressServer::RunningHandlers() const -> std::size_t {
  return impl_->stats->running.load(std::memory_order_relaxed);
}

}  // namespace bustub::replication
