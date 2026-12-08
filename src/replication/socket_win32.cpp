//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// socket_win32.cpp
//
// Identification: src/replication/socket_win32.cpp
//
// P1-S1（49b §3.3）：平台 socket 原语的 Windows（winsock2）实现。
//
// 函数体逐字来自拆分前 tcp_transport.cpp 的 Windows（`#ifdef _WIN32`）分支，
// 只去掉预处理指令；声明 / 常量 / RAII 在 socket_internal.h。
// POSIX 对端见 socket_posix.cpp。
//
//===----------------------------------------------------------------------===//

#include "socket_internal.h"

namespace bustub::replication::tcp_internal {

void CloseSocket(Socket s) { closesocket(s); }

auto RecvAll(Socket s, char *buffer, size_t length) -> bool {
  size_t received = 0;
  while (received < length) {
    const int n = recv(s, buffer + received, static_cast<int>(length - received), 0);
    if (n <= 0) {
      return false;
    }
    received += static_cast<size_t>(n);
  }
  return true;
}

auto SendAll(Socket s, const char *buffer, size_t length) -> bool {
  size_t sent = 0;
  while (sent < length) {
    const int n = send(s, buffer + sent, static_cast<int>(length - sent), 0);
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  return true;
}

void EnsureWinsock() {
  static bool initialized = []() {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  (void)initialized;
}

void SetSocketTimeouts(Socket s, int recv_ms, int send_ms) {
  DWORD recv_timeout = static_cast<DWORD>(recv_ms);
  DWORD send_timeout = static_cast<DWORD>(send_ms);
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recv_timeout), sizeof(recv_timeout));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&send_timeout), sizeof(send_timeout));
}

auto ConnectSocket(const sockaddr_in &address, int timeout_ms) -> Socket {
  Socket s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == kInvalidSocket) {
    return kInvalidSocket;
  }
  // Windows 也用非阻塞 connect：对端不可达时不要让调用方卡在 SYN 重试上。
  u_long nonblocking = 1;
  ioctlsocket(s, FIONBIO, &nonblocking);
  int rc = connect(s, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
  if (rc != 0) {
    if (WSAGetLastError() != WSAEWOULDBLOCK) {
      CloseSocket(s);
      return kInvalidSocket;
    }
    fd_set write_fds;
    FD_ZERO(&write_fds);
    FD_SET(s, &write_fds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (select(0, nullptr, &write_fds, nullptr, &tv) <= 0) {
      CloseSocket(s);
      return kInvalidSocket;
    }
    int err = 0;
    int len = sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&err), &len) != 0 || err != 0) {
      CloseSocket(s);
      return kInvalidSocket;
    }
  }
  nonblocking = 0;
  ioctlsocket(s, FIONBIO, &nonblocking);
  SetSocketTimeouts(s, kSocketTimeoutMs, kSocketTimeoutMs);
  SetNoDelay(s);
  return s;
}

void ShutdownSocket(Socket s) { shutdown(s, SD_BOTH); }

auto WaitReadable(Socket s, int timeout_ms) -> bool {
  fd_set read_fds;
  FD_ZERO(&read_fds);
  FD_SET(s, &read_fds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  return select(0, &read_fds, nullptr, nullptr, &tv) > 0;
}

}  // namespace bustub::replication::tcp_internal
