//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// socket_posix.cpp
//
// Identification: src/replication/socket_posix.cpp
//
// P1-S1（49b §3.3）：平台 socket 原语的 POSIX 实现。
//
// 函数体逐字来自拆分前 tcp_transport.cpp 的 POSIX（`#else`）分支，只去掉预处理指令；
// 声明 / 常量 / RAII 在 socket_internal.h。Windows 对端见 socket_win32.cpp。
//
//===----------------------------------------------------------------------===//

#include "socket_internal.h"

namespace bustub::replication::tcp_internal {

void CloseSocket(Socket s) { close(s); }

auto RecvAll(Socket s, char *buffer, size_t length) -> bool {
  size_t received = 0;
  while (received < length) {
    const ssize_t n = recv(s, buffer + received, length - received, 0);
    if (n < 0 && errno == EINTR) {
      continue;  // 被信号打断，重试
    }
    if (n <= 0) {
      return false;  // 对端关闭，或超时（EAGAIN）
    }
    received += static_cast<size_t>(n);
  }
  return true;
}

auto SendAll(Socket s, const char *buffer, size_t length) -> bool {
  size_t sent = 0;
  while (sent < length) {
    // MSG_NOSIGNAL：对端已关闭时返回 EPIPE，而不是给进程发 SIGPIPE（默认动作是终止进程）
    const ssize_t n = send(s, buffer + sent, length - sent, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

void EnsureWinsock() {}

void SetSocketTimeouts(Socket s, int recv_ms, int send_ms) {
  timeval recv_timeout{};
  recv_timeout.tv_sec = recv_ms / 1000;
  recv_timeout.tv_usec = (recv_ms % 1000) * 1000;
  timeval send_timeout{};
  send_timeout.tv_sec = send_ms / 1000;
  send_timeout.tv_usec = (send_ms % 1000) * 1000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
}

auto ConnectSocket(const sockaddr_in &address, int timeout_ms) -> Socket {
  Socket s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == kInvalidSocket) {
    return kInvalidSocket;
  }
  const int flags = fcntl(s, F_GETFL, 0);
  fcntl(s, F_SETFL, flags | O_NONBLOCK);
  const int rc = connect(s, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
  if (rc != 0) {
    if (errno != EINPROGRESS) {
      CloseSocket(s);
      return kInvalidSocket;
    }
    pollfd pfd{s, POLLOUT, 0};
    if (poll(&pfd, 1, timeout_ms) <= 0) {
      CloseSocket(s);
      return kInvalidSocket;
    }
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
      CloseSocket(s);
      return kInvalidSocket;
    }
  }
  fcntl(s, F_SETFL, flags);
  SetSocketTimeouts(s, kSocketTimeoutMs, kSocketTimeoutMs);
  SetNoDelay(s);
  return s;
}

void ShutdownSocket(Socket s) { shutdown(s, SHUT_RDWR); }

auto WaitReadable(Socket s, int timeout_ms) -> bool {
  pollfd pfd{s, POLLIN, 0};
  return poll(&pfd, 1, timeout_ms) > 0;
}

}  // namespace bustub::replication::tcp_internal
