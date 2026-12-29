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

/** HttpServer 使用的 I/O 后端。 */
enum class HttpIoBackend : std::uint8_t {
  kAuto,      ///< Linux：epoll；Windows/非 Linux：原阻塞后端。
  kBlocking,  ///< 原阻塞循环，一次只 accept 一个连接（A/B 基线）。
  kEpoll,     ///< Linux 非阻塞 epoll 后端；其它平台 Start() 干净失败。
};

/**
 * 可选参数，构造服务器时拷贝并夹取到安全范围。
 *
 * 各项上限/超时与 handler 卸载仅由 Linux epoll 后端强制执行；
 * 阻塞后端有意忽略它们，以作为原阻塞代码的忠实 A/B 基线
 * （其 handler 始终内联执行）。取值会夹取到安全范围：
 * 超时夹到 [1 ms, 24 h]，max_connections 夹到 >= 1。max_pending_output_bytes 可为 0
 * （此时每个应用层应答都被替换为固定的 503）。
 *
 * handler_threads：0 保持原有行为，handler 在事件循环线程上内联执行。取值 > 0
 * 时，Start() 启动 epoll 循环的同时启动固定 worker 线程池（worker 数夹取到
 * [1, 64]），并使用 max_pending_handler_tasks 作为有界待执行队列（夹取到
 * >= 1；handler_threads == 0 时忽略）。事件循环独占 socket、缓冲区、路由与
 * 截止时间的所有权；worker 只运行复制的 handler、序列化应答并投递回来。
 * 单份 write_timeout 预算从提交时刻开始计时，同时覆盖等待 handler 与写应答。
 * 队列满时立即返回 503 "server busy\n"；handler 抛出异常时返回 503 "handler error\n"；
 * max_pending_output_bytes 替换仍为 503 "response too large\n"。
 */
struct HttpServerOptions {
  HttpIoBackend backend{HttpIoBackend::kAuto};
  std::chrono::milliseconds header_timeout{5000};
  std::chrono::milliseconds write_timeout{5000};
  std::size_t max_connections{128};
  std::size_t max_pending_output_bytes{256 * 1024};
  std::size_t handler_threads{0};             // 0 = legacy 内联：handler 在事件循环线程执行
  std::size_t max_pending_handler_tasks{64};  // handler_threads > 0 时的有界待执行 handler 队列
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
  /** 同上，但显式指定选项（后端、超时与资源上限）。 */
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
