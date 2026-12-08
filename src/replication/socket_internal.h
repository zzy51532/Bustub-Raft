//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// socket_internal.h
//
// Identification: src/replication/socket_internal.h
//
// P1-S1（49b §3.3）：平台 socket 原语的内部声明层。
//
// 本文件只放跨 TU 共用的**声明 / 常量 / RAII**；实现按平台放在
// `socket_posix.cpp`（POSIX）与 `socket_win32.cpp`（Windows），
// 两份实现的函数体逐字来自拆分前的 tcp_transport.cpp，只把 `#ifdef` 双分支拆开。
//
// 平台头（winsock2 / POSIX socket）由本文件统一包含：调用方（tcp_transport.cpp）
// 仍可直接使用裸 `Socket` / `sockaddr_in` / `accept` 等平台类型与函数，
// 不必各自再写一遍 `#ifdef`。
//
// 内部层：不属于 61 条兼容 API（`src/include/replication/tcp_transport.h` 零改动）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
// NOLINTNEXTLINE
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace bustub::replication::tcp_internal {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
using Socket = int;
constexpr Socket kInvalidSocket = -1;
#endif

void CloseSocket(Socket s);

auto RecvAll(Socket s, char *buffer, size_t length) -> bool;

auto SendAll(Socket s, const char *buffer, size_t length) -> bool;

void EnsureWinsock();

/** 收发超时：对端连上了却不回时，避免线程永久阻塞。 */
constexpr int kSocketTimeoutMs = 3000;

/** 连接超时：对端掉电时不要让 connect 卡在 SYN 重试上（约 2 分钟）。 */
constexpr int kConnectTimeoutMs = 500;

void SetSocketTimeouts(Socket s, int recv_ms, int send_ms);

/** 投票 RPC 的超时：拉票要快，慢 follower 不能把选举拖过 election timeout。 */
constexpr int kVoteTimeoutMs = 200;

/** 复制 RPC 的超时：对端挂掉时不能把 leader 的一轮复制拖到 3s。 */
constexpr int kAppendTimeoutMs = 500;

/** 作用域结束时把 socket 的收发超时恢复成默认值（投票临时用短超时）。 */
struct SocketTimeoutScope {
  Socket socket;
  ~SocketTimeoutScope() { SetSocketTimeouts(socket, kSocketTimeoutMs, kSocketTimeoutMs); }
};

/** 小包延迟：复制请求通常很小，关掉 Nagle。 */
inline void SetNoDelay(Socket s) {
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
}

/** 建立连接并配置超时 / NODELAY；失败返回 kInvalidSocket。 */
auto ConnectSocket(const sockaddr_in &address, int timeout_ms) -> Socket;

/**
 * accept 轮询超时。
 *
 * ServeLoop 不能无限期阻塞在 accept() 里：那样 Stop() 只能靠"关掉监听 fd"把它炸醒，
 * 而另一个线程可能正拿着同一个 fd 号做 accept —— 这是典型的 use-after-close
 * （TSan 报的 SocketHandle::Reset 与 ServeLoop 的数据竞争就是这条）。
 * 改成带超时轮询后，Stop() 只需置 stop_ 再 join，fd 的关闭发生在 join 之后。
 */
constexpr int kAcceptPollMs = 20;

/** 关闭一个方向的读写：POSIX 叫 SHUT_RDWR，winsock 叫 SD_BOTH。 */
void ShutdownSocket(Socket s);

/** 在 timeout_ms 内等待 socket 可读；false = 超时或出错，调用方回去检查 stop_。 */
auto WaitReadable(Socket s, int timeout_ms) -> bool;

}  // namespace bustub::replication::tcp_internal
