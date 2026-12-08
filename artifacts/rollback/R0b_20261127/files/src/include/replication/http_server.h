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

  explicit HttpServer(int port);
  ~HttpServer();

  /** 默认只绑 127.0.0.1；K8s/容器需要显式传 0.0.0.0。 */
  void SetBindAddress(std::string bind_address) { bind_address_ = std::move(bind_address); }

  HttpServer(const HttpServer &) = delete;
  auto operator=(const HttpServer &) -> HttpServer & = delete;

  void Route(const std::string &path, Handler handler);
  auto Start(std::string *error) -> bool;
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
