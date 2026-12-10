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

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <unordered_map>
#include <utility>

namespace bustub::replication {

struct HttpResponse {
  int status{200};
  std::string body;
};

/**
 * 极简 HTTP/1.1 服务器，只用于 /metrics、/healthz、/readyz。
 * 独立端口、短连接、不做 keep-alive——监控流量不该和 Raft RPC 抢端口。
 */
class HttpServer {
 public:
  using Handler = std::function<HttpResponse()>;

  /** 只记下端口，不建 socket；真正 bind/listen 在 Start() 里。 */
  explicit HttpServer(int port);
  /** 停止 accept 线程并 join、关闭监听 socket；可重复调用。 */
  ~HttpServer();

  /** 默认只绑 127.0.0.1；K8s/容器需要显式传 0.0.0.0。 */
  void SetBindAddress(std::string bind_address) { bind_address_ = std::move(bind_address); }

  HttpServer(const HttpServer &) = delete;
  auto operator=(const HttpServer &) -> HttpServer & = delete;

  /** 注册路由：同路径重复注册会覆盖旧处理函数。 */
  void Route(const std::string &path, Handler handler);
  /** 绑定端口并启动 accept 线程；失败返回 false 并写 error（地址非法/端口占用）。 */
  auto Start(std::string *error) -> bool;
  /** 停止 accept 线程并 join、关闭监听 socket；可重复调用。 */
  void Stop();
  auto Port() const -> int { return port_; }

 private:
  void Loop();
  auto HandleOne(std::uintptr_t connection) -> bool;

  int port_;
  std::string bind_address_{"127.0.0.1"};
  std::atomic<bool> stop_{false};
  std::thread thread_;
  std::mutex latch_;
  std::unordered_map<std::string, Handler> routes_;
  std::uintptr_t listen_socket_{0};
};

}  // namespace bustub::replication
