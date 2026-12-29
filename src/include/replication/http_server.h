//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// http_server.h
//
// Identification: src/include/replication/http_server.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace bustub::replication {

struct HttpServerImpl;

struct HttpResponse {
  int status{200};
  std::string body;
};

/** I/O backend used by HttpServer. */
enum class HttpIoBackend : std::uint8_t {
  kAuto,      ///< Linux: epoll; Windows/non-Linux: original blocking backend.
  kBlocking,  ///< Original accept-one-connection-at-a-time blocking loop (A/B baseline).
  kEpoll,     ///< Linux non-blocking epoll backend; Start() fails cleanly on other platforms.
};

/**
 * Optional knobs, copied and sanitized when the server is constructed.
 *
 * The limits/timeouts and handler offload are enforced by the Linux epoll backend only;
 * the blocking backend deliberately ignores them so it stays a faithful A/B baseline of
 * the original blocking code (its handlers always run inline). Values are clamped to safe ranges:
 * timeouts to [1 ms, 24 h], max_connections to >= 1. max_pending_output_bytes may be 0
 * (then every application response is replaced by the fixed 503).
 *
 * handler_threads: 0 keeps the legacy inline handler on the event-loop thread. Values > 0
 * start a fixed worker pool when Start() launches the epoll loop (worker count is clamped
 * to [1, 64]) and use max_pending_handler_tasks as the bounded pending queue (clamped to
 * >= 1; ignored when handler_threads == 0). The event loop retains exclusive ownership of
 * sockets, buffers, routes and deadlines; workers only run the copied handler, serialize
 * the response and post it back. One write_timeout budget, measured from submission,
 * covers both waiting for the handler and writing the response. A full queue yields an
 * immediate 503 "server busy\n"; a throwing handler yields 503 "handler error\n"; the
 * max_pending_output_bytes replacement stays 503 "response too large\n".
 */
struct HttpServerOptions {
  HttpIoBackend backend{HttpIoBackend::kAuto};
  std::chrono::milliseconds header_timeout{5000};
  std::chrono::milliseconds write_timeout{5000};
  std::size_t max_connections{128};
  std::size_t max_pending_output_bytes{256 * 1024};
  std::size_t handler_threads{0};             // 0 = legacy inline handler on the event-loop thread
  std::size_t max_pending_handler_tasks{64};  // bounded pending handler queue when handler_threads > 0
};

/**
 * 极简 HTTP/1.1 服务器，只用于 /metrics、/healthz、/readyz。
 * 独立端口、短连接、不做 keep-alive——监控流量不该和 Raft RPC 抢端口。
 *
 * Linux 默认（kAuto）使用单线程事件循环的 epoll 非阻塞后端；kBlocking 选择原阻塞后端。
 * 所有后端对外响应语义一致：只解析以 "GET " 开头的 path（否则为 "/"），
 * 路由未命中时 body 为 "not found\n"，状态行只区分 200 OK 与 503 Service Unavailable。
 *
 * Stop() 可从外部线程调用且可重复调用；不要在 handler/事件循环线程里同步调用 Stop()。
 * 启用 handler 线程池时，handler 在线程池 worker 上执行；从某个 handler 内调用 Stop()
 * 只登记停止请求并立即返回，由外部线程之后的 Stop()/析构完成 join。外部 Stop() 会等待
 * 正在执行的 handler 结束；线程池内尚未开始的排队任务会被丢弃（其 future 变为
 * broken_promise），因此等待时间不会被排队的 handler 拖长。
 */
class HttpServer {
 public:
  using Handler = std::function<HttpResponse()>;

  /** 只记下端口，不建 socket；真正 bind/listen 在 Start() 里。 */
  explicit HttpServer(int port);
  /** Same as above with explicit options (backend, timeouts and resource limits). */
  HttpServer(int port, HttpServerOptions options);
  /** 停止事件循环线程并 join、关闭监听 socket 与所有连接；可重复调用。 */
  ~HttpServer();

  /** 默认只绑 127.0.0.1；K8s/容器需要显式传 0.0.0.0。 */
  void SetBindAddress(std::string bind_address);

  HttpServer(const HttpServer &) = delete;
  auto operator=(const HttpServer &) -> HttpServer & = delete;

  /** 注册路由：同路径重复注册会覆盖旧处理函数。 */
  void Route(const std::string &path, Handler handler);
  /** 绑定端口并启动 I/O 线程；失败返回 false 并写 error（地址非法/端口占用/后端不支持）。 */
  auto Start(std::string *error) -> bool;
  /** 停止 I/O 线程并 join、关闭监听 socket 与所有连接；可重复调用。 */
  void Stop();
  auto Port() const -> int { return port_; }

 private:
  int port_;
  std::unique_ptr<HttpServerImpl> impl_;
};

}  // namespace bustub::replication
