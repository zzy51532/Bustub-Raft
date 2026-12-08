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

#include <cstring>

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

#include <cerrno>
using Socket = int;
constexpr Socket kInvalidSocket = -1;
#endif

namespace bustub::replication {

namespace {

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

}  // namespace

HttpServer::HttpServer(int port) : port_(port) {}

HttpServer::~HttpServer() { Stop(); }

void HttpServer::Route(const std::string &path, Handler handler) {
  std::scoped_lock lock(latch_);
  routes_[path] = std::move(handler);
}

auto HttpServer::Start(std::string *error) -> bool {
  EnsureWinsock();
  const Socket listener = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listener == kInvalidSocket) {
    if (error != nullptr) {
      *error = "cannot create metrics socket";
    }
    return false;
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port_));
  if (bind_address_.empty() || bind_address_ == "0.0.0.0") {
    address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (inet_pton(AF_INET, bind_address_.c_str(), &address.sin_addr) != 1) {
    CloseSocket(listener);
    if (error != nullptr) {
      *error = "invalid metrics bind address: " + bind_address_;
    }
    return false;
  }
  if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || listen(listener, 8) != 0) {
    CloseSocket(listener);
    if (error != nullptr) {
      *error = "cannot bind metrics port " + std::to_string(port_);
    }
    return false;
  }
  listen_socket_ = static_cast<std::uintptr_t>(listener);
  stop_ = false;
  thread_ = std::thread([this]() { Loop(); });
  return true;
}

void HttpServer::Stop() {
  stop_ = true;
  if (thread_.joinable()) {
    thread_.join();
  }
  if (listen_socket_ != 0) {
    CloseSocket(static_cast<Socket>(listen_socket_));
    listen_socket_ = 0;
  }
}

void HttpServer::Loop() {
  const Socket listener = static_cast<Socket>(listen_socket_);
  while (!stop_.load()) {
    if (!WaitReadable(listener, 100)) {
      continue;
    }
    const Socket connection = ::accept(listener, nullptr, nullptr);
    if (connection == kInvalidSocket) {
      continue;
    }
    HandleOne(static_cast<std::uintptr_t>(connection));
    CloseSocket(connection);
  }
}

auto HttpServer::HandleOne(std::uintptr_t connection_value) -> bool {
  const Socket connection = static_cast<Socket>(connection_value);
  std::string request;
  char buffer[1024];
  while (request.size() < 8192) {
    const int n = RecvSome(connection, buffer, sizeof(buffer));
    if (n <= 0) {
      break;
    }
    request.append(buffer, static_cast<std::size_t>(n));
    if (request.find("\r\n\r\n") != std::string::npos) {
      break;
    }
  }

  std::string path = "/";
  if (request.rfind("GET ", 0) == 0) {
    const auto space = request.find(' ', 4);
    if (space != std::string::npos) {
      path = request.substr(4, space - 4);
    }
  }

  HttpResponse response;
  {
    std::scoped_lock lock(latch_);
    const auto it = routes_.find(path);
    if (it == routes_.end()) {
      response.status = 404;
      response.body = "not found\n";
    } else {
      response = it->second();
    }
  }

  const std::string status_text = response.status == 200 ? "200 OK" : "503 Service Unavailable";
  const std::string header =
      "HTTP/1.1 " + status_text +
      "\r\nContent-Type: text/plain; version=0.0.4\r\nContent-Length: " + std::to_string(response.body.size()) +
      "\r\nConnection: close\r\n\r\n";
  return SendAll(connection, header + response.body);
}

}  // namespace bustub::replication
