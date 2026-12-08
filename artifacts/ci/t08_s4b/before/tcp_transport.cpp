//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// tcp_transport.cpp
//
// Identification: src/replication/tcp_transport.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <algorithm>
#include <cassert>
#include <chrono>   // NOLINT
#include <cstring>  // memcpy
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>  // NOLINT

#include "replication/crc32.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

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

namespace bustub::replication {

namespace {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kInvalidSocket = INVALID_SOCKET;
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
#else
using Socket = int;
constexpr Socket kInvalidSocket = -1;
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
#endif

//===----------------------------------------------------------------------===//
// Socket helpers
//===----------------------------------------------------------------------===//

/** 收发超时：对端连上了却不回时，避免线程永久阻塞。 */
constexpr int kSocketTimeoutMs = 3000;

/** 连接超时：对端掉电时不要让 connect 卡在 SYN 重试上（约 2 分钟）。 */
constexpr int kConnectTimeoutMs = 500;

void SetSocketTimeouts(Socket s, int recv_ms, int send_ms) {
#if defined(_WIN32)
  DWORD recv_timeout = static_cast<DWORD>(recv_ms);
  DWORD send_timeout = static_cast<DWORD>(send_ms);
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&recv_timeout), sizeof(recv_timeout));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&send_timeout), sizeof(send_timeout));
#else
  timeval recv_timeout{};
  recv_timeout.tv_sec = recv_ms / 1000;
  recv_timeout.tv_usec = (recv_ms % 1000) * 1000;
  timeval send_timeout{};
  send_timeout.tv_sec = send_ms / 1000;
  send_timeout.tv_usec = (send_ms % 1000) * 1000;
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &recv_timeout, sizeof(recv_timeout));
  setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
#endif
}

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
void SetNoDelay(Socket s) {
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
}

/** 建立连接并配置超时 / NODELAY；失败返回 kInvalidSocket。 */
auto ConnectSocket(const sockaddr_in &address, int timeout_ms) -> Socket {
  Socket s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == kInvalidSocket) {
    return kInvalidSocket;
  }
#if defined(_WIN32)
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
#else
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
#endif
  SetSocketTimeouts(s, kSocketTimeoutMs, kSocketTimeoutMs);
  SetNoDelay(s);
  return s;
}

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
void ShutdownSocket(Socket s) {
#if defined(_WIN32)
  shutdown(s, SD_BOTH);
#else
  shutdown(s, SHUT_RDWR);
#endif
}

/** 在 timeout_ms 内等待 socket 可读；false = 超时或出错，调用方回去检查 stop_。 */
auto WaitReadable(Socket s, int timeout_ms) -> bool {
#if defined(_WIN32)
  fd_set read_fds;
  FD_ZERO(&read_fds);
  FD_SET(s, &read_fds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  return select(0, &read_fds, nullptr, nullptr, &tv) > 0;
#else
  pollfd pfd{s, POLLIN, 0};
  return poll(&pfd, 1, timeout_ms) > 0;
#endif
}

//===----------------------------------------------------------------------===//
// Wire format v2：显式小端编码，结构体不再直接上网络
//===----------------------------------------------------------------------===//
//
// frame := magic(4) | version(1) | type(1) | reserved(2) | body_len(4) | body
//   所有整数都是小端；body 的格式由 type 决定。
//
// 为什么不再 memcpy 结构体：
//   1) 结构体有 padding，会把栈上的残留字节发出去（Valgrind 报过 840 次未初始化）；
//   2) 端序、对齐、编译器 ABI 任何一个变了，两端就对不上；
//   3) 没有长度上限，一个损坏的包头就能让对端按 INT_MAX 分配内存（OOM）。
// 版本号的作用是让"协议不兼容"快速失败，而不是解析出一堆垃圾再崩在别处。

constexpr uint32_t kMagic = 0x314C5242;  // 内存里是小端：'B' 'R' 'L' '1'
constexpr uint8_t kProtocolVersion = 3;

constexpr size_t kFrameHeaderBytes = 12;
constexpr uint32_t kMaxBodyBytes = 8U * 1024U * 1024U;     // 单帧上限 8 MiB
constexpr uint32_t kMaxEntriesPerRequest = 4096;           // 单次 AppendEntries 的条目上限
constexpr uint32_t kMaxPayloadBytes = 1U * 1024U * 1024U;  // 单条 payload 上限 1 MiB
/** 分块快照的单块上限：一块一次 RPC，64 KiB 在"往返次数"和"单帧大小"之间折中。 */
constexpr uint32_t kMaxSnapshotChunkBytes = 64U * 1024U;

/**
 * AppendEntries 分批用到的两个量：
 *   - 每条 entry 的编码开销 = term(4) + lsn(8) + len(4)；
 *   - 帧里除 entries 之外的固定字段约 24B，再留 256KiB 余量（避免压在 8MiB 边界上）。
 */
constexpr std::size_t kAppendEntryOverheadBytes = 16;
constexpr std::size_t kAppendFrameReserveBytes = 256U * 1024U;

enum class MsgType : uint8_t {
  kAppendEntries = 1,
  kStatusRequest = 2,
  kAppendReply = 3,
  kStatusReply = 4,
  kBusy = 5,
  kRequestVote = 6,
  kRequestVoteReply = 7,
  kInstallSnapshot = 8,
  kInstallSnapshotReply = 9,
  kPropose = 10,
  kProposeReply = 11,
  kInstallSnapshotChunk = 12,
  kInstallSnapshotChunkReply = 13,
  kQuery = 14,
  kQueryReply = 15,
  kSetPeerFaults = 16,
  kSetPeerFaultsReply = 17,
  kAuth = 18,
  kTakeSnapshot = 19,
  kTakeSnapshotReply = 20,
  kSqlQuery = 21,
  kSqlQueryReply = 22,
};

/** 只负责按小端写字节，不关心结构体布局。 */
class ByteWriter {
 public:
  void PutU8(uint8_t value) { buffer_.push_back(static_cast<char>(value)); }
  void PutU16(uint16_t value) {
    PutU8(static_cast<uint8_t>(value & 0xFFU));
    PutU8(static_cast<uint8_t>((value >> 8U) & 0xFFU));
  }
  void PutU32(uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      PutU8(static_cast<uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void PutI32(int32_t value) { PutU32(static_cast<uint32_t>(value)); }
  void PutU64(uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      PutU8(static_cast<uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void PutI64(int64_t value) { PutU64(static_cast<uint64_t>(value)); }
  void PutBytes(const char *data, size_t length) { buffer_.insert(buffer_.end(), data, data + length); }

  auto Data() const -> const std::vector<char> & { return buffer_; }
  auto Size() const -> size_t { return buffer_.size(); }

 private:
  std::vector<char> buffer_;
};

/** 只负责按小端读字节；越界时返回 false，绝不越界访问。 */
class ByteReader {
 public:
  ByteReader(const char *data, size_t size) : data_(data), size_(size) {}

  auto GetU8(uint8_t *value) -> bool {
    if (offset_ + 1 > size_) {
      return false;
    }
    *value = static_cast<uint8_t>(data_[offset_]);
    offset_ += 1;
    return true;
  }

  auto GetU16(uint16_t *value) -> bool {
    uint8_t low = 0;
    uint8_t high = 0;
    if (!GetU8(&low) || !GetU8(&high)) {
      return false;
    }
    *value = static_cast<uint16_t>(low | (static_cast<uint16_t>(high) << 8U));
    return true;
  }

  auto GetU32(uint32_t *value) -> bool {
    uint32_t result = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<uint32_t>(byte) << shift;
    }
    *value = result;
    return true;
  }

  auto GetI32(int32_t *value) -> bool {
    uint32_t raw = 0;
    if (!GetU32(&raw)) {
      return false;
    }
    *value = static_cast<int32_t>(raw);
    return true;
  }

  auto GetU64(uint64_t *value) -> bool {
    uint64_t result = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<uint64_t>(byte) << shift;
    }
    *value = result;
    return true;
  }

  auto GetI64(int64_t *value) -> bool {
    uint64_t raw = 0;
    if (!GetU64(&raw)) {
      return false;
    }
    *value = static_cast<int64_t>(raw);
    return true;
  }

  auto GetBytes(char *out, size_t length) -> bool {
    if (offset_ + length > size_) {
      return false;
    }
    std::memcpy(out, data_ + offset_, length);
    offset_ += length;
    return true;
  }

  auto Remaining() const -> size_t { return size_ - offset_; }
  auto AtEnd() const -> bool { return offset_ == size_; }

 private:
  const char *data_;
  size_t size_;
  size_t offset_{0};
};

auto WriteFrame(Socket socket, MsgType type, const ByteWriter &body) -> bool {
  ByteWriter frame;
  frame.PutU32(kMagic);
  frame.PutU8(kProtocolVersion);
  frame.PutU8(static_cast<uint8_t>(type));
  frame.PutU16(0);
  frame.PutU32(static_cast<uint32_t>(body.Size()));
  frame.PutBytes(body.Data().data(), body.Size());
  return SendAll(socket, frame.Data().data(), frame.Size());
}

/**
 * 读一帧。返回 false 表示连接断开、magic/版本不匹配、或帧长度超限。
 * 无论是哪种，调用方都只应该关掉这条连接，而不是尝试"猜"剩下的字节。
 */
auto ReadFrame(Socket socket, MsgType *type, std::vector<char> *body) -> bool {
  char header[kFrameHeaderBytes];
  if (!RecvAll(socket, header, sizeof(header))) {
    return false;
  }
  ByteReader reader{header, sizeof(header)};
  uint32_t magic = 0;
  uint8_t version = 0;
  uint8_t raw_type = 0;
  uint16_t reserved = 0;
  uint32_t body_length = 0;
  if (!reader.GetU32(&magic) || !reader.GetU8(&version) || !reader.GetU8(&raw_type) || !reader.GetU16(&reserved) ||
      !reader.GetU32(&body_length)) {
    return false;
  }
  if (magic != kMagic || version != kProtocolVersion) {
    return false;  // 协议不兼容：立刻失败，别解析
  }
  if (body_length > kMaxBodyBytes) {
    return false;  // 长度上限：防止对端让我们分配几个 GB
  }
  body->assign(body_length, 0);
  if (body_length != 0 && !RecvAll(socket, body->data(), body_length)) {
    return false;
  }
  *type = static_cast<MsgType>(raw_type);
  return true;
}

auto EncodeAppendRequest(const AppendEntriesRequest &request, ByteWriter *body) -> bool {
  if (request.entries.size() > kMaxEntriesPerRequest) {
    return false;
  }
  body->PutI32(request.term);
  body->PutI32(request.leader_id);
  body->PutI32(request.prev_log_index);
  body->PutI32(request.prev_log_term);
  body->PutI32(request.leader_commit);
  body->PutU32(static_cast<uint32_t>(request.entries.size()));
  for (const auto &entry : request.entries) {
    if (entry.payload.size() > kMaxPayloadBytes) {
      return false;
    }
    body->PutI32(entry.term);
    body->PutI64(entry.lsn);
    body->PutU32(static_cast<uint32_t>(entry.payload.size()));
    body->PutBytes(entry.payload.data(), entry.payload.size());
  }
  return body->Size() <= kMaxBodyBytes;
}

auto DecodeAppendRequest(const std::vector<char> &body, AppendEntriesRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t num_entries = 0;
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->leader_id) ||
      !reader.GetI32(&request->prev_log_index) || !reader.GetI32(&request->prev_log_term) ||
      !reader.GetI32(&request->leader_commit) || !reader.GetU32(&num_entries)) {
    return false;
  }
  if (num_entries > kMaxEntriesPerRequest) {
    return false;  // 声明了 40 亿条：拒绝，而不是 resize 到 OOM
  }
  request->entries.resize(num_entries);
  for (auto &entry : request->entries) {
    uint32_t payload_length = 0;
    int64_t lsn_raw = 0;  // 线上是 int64，本地 lsn_t 是 int32：显式收窄，别让隐式转换吞掉高位
    if (!reader.GetI32(&entry.term) || !reader.GetI64(&lsn_raw) || !reader.GetU32(&payload_length)) {
      return false;
    }
    entry.lsn = static_cast<lsn_t>(lsn_raw);
    if (payload_length > kMaxPayloadBytes) {
      return false;
    }
    entry.payload.resize(payload_length);
    if (payload_length != 0 && !reader.GetBytes(entry.payload.data(), payload_length)) {
      return false;
    }
  }
  return reader.AtEnd();  // 多出来的尾巴说明帧和声明不一致
}

/**
 * 填一帧 AppendEntries 的 entries：条目数 ≤ kMaxEntriesPerRequest，编码后 body ≤ 8MiB。
 *
 * 为什么必须分批：一帧装不下时 EncodeAppendRequest 会返回 false，传输层把它当"网络失败"，
 * ReplicateOnce 不推进 next_index —— 落后超过 4096 条（或 payload 撑爆 8MiB）的 follower
 * 会永久追不上。分批后每轮发一窗，follower 逐窗追上。
 */
/** 常量时间比较，避免 token 认证被逐字节计时侧信道。 */
auto ConstantTimeEquals(std::string_view lhs, std::string_view rhs) -> bool {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(lhs[i]) ^ static_cast<unsigned char>(rhs[i])));
  }
  return diff == 0;
}

auto FillAppendEntries(const LogStore &log, int from_index, AppendEntriesRequest *request) -> void {
  request->entries.clear();
  const int last = log.LastIndex();
  if (from_index > last) {
    return;  // 心跳：没有要带的日志
  }
  const std::size_t frame_budget = kMaxBodyBytes > kAppendFrameReserveBytes
                                       ? static_cast<std::size_t>(kMaxBodyBytes) - kAppendFrameReserveBytes
                                       : static_cast<std::size_t>(kMaxBodyBytes);
  const auto pending = static_cast<std::size_t>(last - from_index + 1);
  request->entries.reserve(std::min<std::size_t>(pending, kMaxEntriesPerRequest));

  std::size_t used = 0;
  for (int index = from_index; index <= last; ++index) {
    const auto &entry = log.EntryAt(index);
    const auto cost = kAppendEntryOverheadBytes + entry.payload.size();
    if (!request->entries.empty() && (request->entries.size() >= kMaxEntriesPerRequest || used + cost > frame_budget)) {
      break;
    }
    request->entries.push_back(entry);
    used += cost;
  }
}

auto EncodeAppendReply(const AppendEntriesReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutI32(reply.x_term);
  body->PutI32(reply.x_index);
  body->PutI32(reply.x_len);
  body->PutI32(reply.match_index);
}

auto DecodeAppendReply(const std::vector<char> &body, AppendEntriesReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success) || !reader.GetI32(&reply->x_term) ||
      !reader.GetI32(&reply->x_index) || !reader.GetI32(&reply->x_len) || !reader.GetI32(&reply->match_index)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeSnapshotRequest(const SnapshotRequest &request, ByteWriter *body) -> bool {
  if (request.entries.size() > kMaxEntriesPerRequest) {
    return false;
  }
  body->PutI32(request.last_index);
  body->PutI32(request.last_term);
  body->PutU32(static_cast<uint32_t>(request.entries.size()));
  for (const auto &entry : request.entries) {
    if (entry.payload.size() > kMaxPayloadBytes) {
      return false;
    }
    body->PutI32(entry.term);
    body->PutI64(entry.lsn);
    body->PutU32(static_cast<uint32_t>(entry.payload.size()));
    body->PutBytes(entry.payload.data(), entry.payload.size());
  }
  return body->Size() <= kMaxBodyBytes;
}

auto DecodeSnapshotRequest(const std::vector<char> &body, SnapshotRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t count = 0;
  if (!reader.GetI32(&request->last_index) || !reader.GetI32(&request->last_term) || !reader.GetU32(&count)) {
    return false;
  }
  if (count > kMaxEntriesPerRequest) {
    return false;
  }
  request->entries.resize(count);
  for (auto &entry : request->entries) {
    uint32_t payload_length = 0;
    int64_t lsn_raw = 0;
    if (!reader.GetI32(&entry.term) || !reader.GetI64(&lsn_raw) || !reader.GetU32(&payload_length)) {
      return false;
    }
    if (payload_length > kMaxPayloadBytes) {
      return false;
    }
    entry.lsn = static_cast<lsn_t>(lsn_raw);
    entry.payload.resize(payload_length);
    if (payload_length != 0 && !reader.GetBytes(entry.payload.data(), payload_length)) {
      return false;
    }
  }
  return reader.AtEnd();
}

auto EncodeSnapshotReply(const SnapshotReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
}

auto DecodeSnapshotReply(const std::vector<char> &body, SnapshotReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeSnapshotChunk(const SnapshotChunkRequest &request, ByteWriter *body) -> bool {
  if (request.data.size() > kMaxSnapshotChunkBytes) {
    return false;
  }
  body->PutI32(request.term);
  body->PutI32(request.leader_id);
  body->PutI32(request.last_index);
  body->PutI32(request.last_term);
  body->PutU64(request.total_bytes);
  body->PutU64(request.offset);
  body->PutU32(request.chunk_crc);
  body->PutU32(static_cast<uint32_t>(request.data.size()));
  if (!request.data.empty()) {
    body->PutBytes(request.data.data(), request.data.size());
  }
  return body->Size() <= kMaxBodyBytes;
}

auto DecodeSnapshotChunk(const std::vector<char> &body, SnapshotChunkRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t chunk_crc = 0;
  uint32_t length = 0;
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->leader_id) || !reader.GetI32(&request->last_index) ||
      !reader.GetI32(&request->last_term) || !reader.GetU64(&request->total_bytes) ||
      !reader.GetU64(&request->offset) || !reader.GetU32(&chunk_crc) || !reader.GetU32(&length)) {
    return false;
  }
  if (length > kMaxSnapshotChunkBytes) {
    return false;
  }
  request->chunk_crc = chunk_crc;
  request->data.resize(length);
  if (length != 0 && !reader.GetBytes(request->data.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeSnapshotChunkReply(const SnapshotChunkReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.installed ? 1 : 0);
  body->PutU64(reply.next_offset);
}

auto DecodeSnapshotChunkReply(const std::vector<char> &body, SnapshotChunkReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  uint8_t installed = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success) || !reader.GetU8(&installed) ||
      !reader.GetU64(&reply->next_offset)) {
    return false;
  }
  reply->success = success != 0;
  reply->installed = installed != 0;
  return reader.AtEnd();
}

auto EncodeQuery(const QueryRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.term);
  body->PutU32(static_cast<uint32_t>(request.key.size()));
  if (!request.key.empty()) {
    body->PutBytes(request.key.data(), request.key.size());
  }
}

auto DecodeQuery(const std::vector<char> &body, QueryRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t length = 0;
  if (!reader.GetI32(&request->term) || !reader.GetU32(&length) || length > kMaxPayloadBytes) {
    return false;
  }
  request->key.resize(length);
  if (length != 0 && !reader.GetBytes(request->key.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeQueryReply(const QueryReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutI32(reply.leader_id);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.found ? 1 : 0);
  body->PutI32(reply.read_index);
  body->PutU32(static_cast<uint32_t>(reply.value.size()));
  if (!reply.value.empty()) {
    body->PutBytes(reply.value.data(), reply.value.size());
  }
}

auto DecodeQueryReply(const std::vector<char> &body, QueryReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  uint8_t found = 0;
  uint32_t length = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetI32(&reply->leader_id) || !reader.GetU8(&success) ||
      !reader.GetU8(&found) || !reader.GetI32(&reply->read_index) || !reader.GetU32(&length) ||
      length > kMaxPayloadBytes) {
    return false;
  }
  reply->success = success != 0;
  reply->found = found != 0;
  reply->value.resize(length);
  if (length != 0 && !reader.GetBytes(reply->value.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodePeerFaults(const PeerFaultsRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.peer);
  body->PutU8(request.partition ? 1 : 0);
  body->PutI32(request.drop_every_nth);
  body->PutI32(request.delay_ms);
}

auto DecodePeerFaults(const std::vector<char> &body, PeerFaultsRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t partition = 0;
  if (!reader.GetI32(&request->peer) || !reader.GetU8(&partition) || !reader.GetI32(&request->drop_every_nth) ||
      !reader.GetI32(&request->delay_ms)) {
    return false;
  }
  request->partition = partition != 0;
  return reader.AtEnd();
}

auto EncodePeerFaultsReply(const PeerFaultsReply &reply, ByteWriter *body) -> void {
  body->PutU8(reply.success ? 1 : 0);
  body->PutU64(reply.dropped);
}

auto DecodePeerFaultsReply(const std::vector<char> &body, PeerFaultsReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetU8(&success) || !reader.GetU64(&reply->dropped)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeAuth(const std::string &token, ByteWriter *body) -> void {
  body->PutU32(static_cast<uint32_t>(token.size()));
  body->PutBytes(token.data(), token.size());
}

auto DecodeAuth(const std::vector<char> &body, std::string *token) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t size = 0;
  if (!reader.GetU32(&size) || size > 4096) {
    return false;
  }
  std::string value(size, '\0');
  if (size > 0 && !reader.GetBytes(value.data(), size)) {
    return false;
  }
  *token = std::move(value);
  return reader.AtEnd();
}

auto EncodeTakeSnapshotReply(const TakeSnapshotReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutI32(reply.index);
  body->PutU64(reply.bytes);
  body->PutU8(reply.success ? 1 : 0);
}

auto DecodeTakeSnapshotReply(const std::vector<char> &body, TakeSnapshotReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  int32_t term = 0;
  int32_t index = 0;
  uint8_t success = 0;
  if (!reader.GetI32(&term) || !reader.GetI32(&index) || !reader.GetU64(&reply->bytes) || !reader.GetU8(&success)) {
    return false;
  }
  reply->term = term;
  reply->index = index;
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeSqlRequest(const SqlRequest &request, ByteWriter *body) -> void {
  body->PutU64(request.request_id);
  body->PutU8(request.allow_follower_read ? 1 : 0);
  body->PutU8(request.request_read_index ? 1 : 0);
  body->PutU8(request.request_txn_status ? 1 : 0);
  body->PutU8(static_cast<std::uint8_t>(request.read_policy));
  body->PutU64(request.min_apply_index);
  body->PutU32(static_cast<uint32_t>(request.client_id.size()));
  if (!request.client_id.empty()) {
    body->PutBytes(request.client_id.data(), request.client_id.size());
  }
  body->PutU32(static_cast<uint32_t>(request.txn_id.size()));
  if (!request.txn_id.empty()) {
    body->PutBytes(request.txn_id.data(), request.txn_id.size());
  }
  body->PutU32(static_cast<uint32_t>(request.sql.size()));
  if (!request.sql.empty()) {
    body->PutBytes(request.sql.data(), request.sql.size());
  }
}

auto DecodeSqlRequest(const std::vector<char> &body, SqlRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t allow_follower = 0;
  uint8_t request_read_index = 0;
  uint8_t request_txn_status = 0;
  uint8_t read_policy = 0;
  uint32_t length = 0;
  uint32_t txn_length = 0;
  uint32_t client_length = 0;
  if (!reader.GetU64(&request->request_id) || !reader.GetU8(&allow_follower) || !reader.GetU8(&request_read_index) ||
      !reader.GetU8(&request_txn_status) || !reader.GetU8(&read_policy) ||
      !reader.GetU64(&request->min_apply_index) || !reader.GetU32(&client_length) || client_length > 4096) {
    return false;
  }
  request->allow_follower_read = allow_follower != 0;
  request->request_read_index = request_read_index != 0;
  request->request_txn_status = request_txn_status != 0;
  if (read_policy > static_cast<std::uint8_t>(SqlReadPolicy::kFollowerReadIndex)) {
    return false;
  }
  request->read_policy = static_cast<SqlReadPolicy>(read_policy);
  request->client_id.resize(client_length);
  if (client_length != 0 && !reader.GetBytes(request->client_id.data(), client_length)) {
    return false;
  }
  if (!reader.GetU32(&txn_length) || txn_length > 4096) {
    return false;
  }
  request->txn_id.resize(txn_length);
  if (txn_length != 0 && !reader.GetBytes(request->txn_id.data(), txn_length)) {
    return false;
  }
  if (!reader.GetU32(&length) || length > kMaxPayloadBytes) {
    return false;
  }
  request->sql.resize(length);
  if (length != 0 && !reader.GetBytes(request->sql.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeSqlReply(const SqlReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutI32(reply.leader_id);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.not_leader ? 1 : 0);
  body->PutU8(reply.not_ready ? 1 : 0);
  body->PutU8(reply.stale ? 1 : 0);
  body->PutI32(reply.txn_status);
  body->PutU64(reply.read_index);
  body->PutU64(reply.applied_index);
  body->PutU32(static_cast<uint32_t>(reply.txn_id.size()));
  if (!reply.txn_id.empty()) {
    body->PutBytes(reply.txn_id.data(), reply.txn_id.size());
  }
  body->PutU32(static_cast<uint32_t>(reply.output.size()));
  if (!reply.output.empty()) {
    body->PutBytes(reply.output.data(), reply.output.size());
  }
  body->PutU32(static_cast<uint32_t>(reply.error.size()));
  if (!reply.error.empty()) {
    body->PutBytes(reply.error.data(), reply.error.size());
  }
}

auto DecodeSqlReply(const std::vector<char> &body, SqlReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  uint8_t not_leader = 0;
  uint8_t not_ready = 0;
  uint8_t stale = 0;
  int32_t txn_status = 0;
  uint32_t output_length = 0;
  uint32_t error_length = 0;
  uint32_t txn_length = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetI32(&reply->leader_id) || !reader.GetU8(&success) ||
      !reader.GetU8(&not_leader) || !reader.GetU8(&not_ready) || !reader.GetU8(&stale) ||
      !reader.GetI32(&txn_status) || !reader.GetU64(&reply->read_index) || !reader.GetU64(&reply->applied_index) ||
      !reader.GetU32(&txn_length) || txn_length > 4096) {
    return false;
  }
  reply->success = success != 0;
  reply->not_leader = not_leader != 0;
  reply->not_ready = not_ready != 0;
  reply->stale = stale != 0;
  reply->txn_status = txn_status;
  reply->txn_id.resize(txn_length);
  if (txn_length != 0 && !reader.GetBytes(reply->txn_id.data(), txn_length)) {
    return false;
  }
  if (!reader.GetU32(&output_length) || output_length > kMaxPayloadBytes) {
    return false;
  }
  reply->output.resize(output_length);
  if (output_length != 0 && !reader.GetBytes(reply->output.data(), output_length)) {
    return false;
  }
  if (!reader.GetU32(&error_length) || error_length > kMaxPayloadBytes) {
    return false;
  }
  reply->error.resize(error_length);
  if (error_length != 0 && !reader.GetBytes(reply->error.data(), error_length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodePropose(const ProposeRequest &request, ByteWriter *body) -> void {
  body->PutI64(static_cast<int64_t>(request.lsn));
  body->PutU32(static_cast<uint32_t>(request.payload.size()));
  body->PutBytes(request.payload.data(), request.payload.size());
}

auto DecodePropose(const std::vector<char> &body, ProposeRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  int64_t lsn_raw = 0;
  uint32_t length = 0;
  if (!reader.GetI64(&lsn_raw) || !reader.GetU32(&length)) {
    return false;
  }
  if (length > kMaxPayloadBytes) {
    return false;
  }
  request->lsn = static_cast<lsn_t>(lsn_raw);
  request->payload.resize(length);
  if (length != 0 && !reader.GetBytes(request->payload.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeProposeReply(const ProposeReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutI32(reply.index);
  body->PutI32(reply.leader_id);
}

auto DecodeProposeReply(const std::vector<char> &body, ProposeReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success) || !reader.GetI32(&reply->index) ||
      !reader.GetI32(&reply->leader_id)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeReplicaStats(const ReplicaStats &stats, ByteWriter *body) -> void {
  body->PutI32(stats.log_size);
  body->PutI32(stats.commit_index);
  body->PutI32(stats.term);
  body->PutU32(stats.connections);
  body->PutU64(stats.requests);
  body->PutU64(stats.rejected);
  body->PutU64(stats.uptime_ms);
  body->PutI32(stats.leader_id);
  body->PutI32(stats.role);
}

auto DecodeReplicaStats(const std::vector<char> &body, ReplicaStats *stats) -> bool {
  ByteReader reader{body.data(), body.size()};
  if (!reader.GetI32(&stats->log_size) || !reader.GetI32(&stats->commit_index) || !reader.GetI32(&stats->term) ||
      !reader.GetU32(&stats->connections) || !reader.GetU64(&stats->requests) || !reader.GetU64(&stats->rejected) ||
      !reader.GetU64(&stats->uptime_ms)) {
    return false;
  }
  // 尾部字段容忍缺失：滚动升级期间新旧版本会混跑，状态查询不能因此失败。
  stats->leader_id = -1;
  stats->role = -1;
  if (reader.Remaining() >= 8) {
    if (!reader.GetI32(&stats->leader_id) || !reader.GetI32(&stats->role)) {
      return false;
    }
  }
  return true;
}

auto EncodeRequestVote(const RequestVoteRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.term);
  body->PutI32(request.candidate_id);
  body->PutI32(request.last_log_index);
  body->PutI32(request.last_log_term);
  body->PutU8(request.pre_vote ? 1 : 0);
}

auto DecodeRequestVote(const std::vector<char> &body, RequestVoteRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t pre_vote = 0;
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->candidate_id) ||
      !reader.GetI32(&request->last_log_index) || !reader.GetI32(&request->last_log_term) || !reader.GetU8(&pre_vote)) {
    return false;
  }
  request->pre_vote = pre_vote != 0;
  return reader.AtEnd();
}

auto EncodeRequestVoteReply(const RequestVoteReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.granted ? 1 : 0);
}

auto DecodeRequestVoteReply(const std::vector<char> &body, RequestVoteReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t granted = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&granted)) {
    return false;
  }
  reply->granted = granted != 0;
  return reader.AtEnd();
}

/**
 * B6/T05：线程归属标记。
 *
 * 在 ServeLoop / ServeConnection（worker）/ RaftLoop 入口置为所属 ReplicaServer。
 * Stop/StopRaft/Shutdown/StartRaft 先检查它：若调用线程就是本 server 的后台线程，
 * 记录 kError 后拒绝执行——否则 join 自己 = 永久挂起，违反 C15-6 第 3 条。
 * 用 thread_local 而不是比较 std::thread::id，是为了避免与 Start()/Stop() 并发时
 * 读 std::thread 对象的 data race（那些路径本身也在 lifecycle_latch_ 外读取）。
 */
thread_local const ReplicaServer *tls_server_thread = nullptr;

}  // namespace

//===----------------------------------------------------------------------===//
// SocketHandle
//===----------------------------------------------------------------------===//

SocketHandle::~SocketHandle() { Reset(); }

SocketHandle::SocketHandle(SocketHandle &&other) noexcept : value_(other.Release()) {}

auto SocketHandle::operator=(SocketHandle &&other) noexcept -> SocketHandle & {
  if (this != &other) {
    Reset(other.Release());
  }
  return *this;
}

auto SocketHandle::Release() -> std::uintptr_t {
  const auto value = value_;
  value_ = 0;
  return value;
}

void SocketHandle::Reset(std::uintptr_t value) {
  if (value_ != 0) {
    CloseSocket(static_cast<Socket>(value_));
  }
  value_ = value;
}

//===----------------------------------------------------------------------===//
// ReplicaServer
//===----------------------------------------------------------------------===//

ReplicaServer::ReplicaServer(int id, int port) : id_(id), port_(port) {
  SnapshotContext context;
  context.last_applied = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.last_applied_;
  };
  context.term_at = [this](int index) {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.log_.BaseIndex() == index ? 0 : raft_core_.log_.TermAt(index);
  };
  context.base_index = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.log_.BaseIndex();
  };
  context.compact_raft_log = [this](int index) {
    std::scoped_lock lock(raft_core_.latch_);
    raft_core_.log_.CompactTo(index);
    return true;
  };
  context.compact_wal = [this](int index) { return CompactWal(index); };
  context.current_term = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.raft_state_.CurrentTerm();
  };
  context.node_id = [this] { return id_; };
  context.peer_count = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return static_cast<int>(raft_core_.cluster_ports_.size());
  };
  context.on_higher_term = [this](int term) -> bool {
    std::scoped_lock lock(raft_core_.latch_);
    if (term <= raft_core_.raft_state_.CurrentTerm()) {
      // 并发的另一条路径已经把 term 抬到 >= reply.term：无需重复降级，视为已处理。
      return true;
    }
    // P0-1 / B4（C4）：快照块回复里的更高 term 同样必须"抬 term = 降级"，并把 hard state
    // 的落盘结果返回给调用方；false 表示降级没落盘，发送方必须计 persist_errors 并让本轮失败。
    return StepDownLocked(term, -1);
  };
  context.on_snapshot_sent = [this](int peer, int index) {
    std::scoped_lock lock(raft_core_.latch_);
    if (peer >= 0 && peer < static_cast<int>(raft_core_.match_index_.size())) {
      raft_core_.match_index_[peer] = std::max(raft_core_.match_index_[peer], index);
      raft_core_.next_index_[peer] = std::max(raft_core_.next_index_[peer], index + 1);
      raft_core_.last_ack_[peer] = std::chrono::steady_clock::now();
    }
  };
  context.adopt_leader = [this](int term, int leader_id) {
    std::scoped_lock lock(raft_core_.latch_);
    if (term < raft_core_.raft_state_.CurrentTerm()) {
      return false;
    }
    if (term > raft_core_.raft_state_.CurrentTerm()) {
      // P0-1：更高任期统一降级（含清票、失效 lease、清 raft_core_.current_term_committed_、落盘）。
      return StepDownLocked(term, leader_id);
    }
    // 同任期认 leader：不能清票——本任期可能已经投过别人，清票会破坏 §5.2 一任期一票。
    // 但 leader 易失状态（raft_core_.current_term_committed_ / lease）必须清（R-INV-04）：
    // 否则被同 term 快照 adopt 收编后仍对外报告"本任期已提交"。
    BecomeFollowerLocked(leader_id);
    // R-SNAP-02：SnapshotService 只在 stage 起点或 term 变化时调用本回调，因此这里的
    // hard-state fsync 从"每块一次"降到"每个安装 stage ≤1 次（term 变化时再 +1）"。
    return PersistHardStateLocked();
  };
  context.last_log_index = [this] {
    std::scoped_lock lock(raft_core_.latch_);
    return raft_core_.log_.LastIndex();
  };
  context.install_base = [this](int index, int term) -> bool {
    // R-SNAP-03：这是安装路径里唯一可能失败的落盘步骤（LogStore::ResetToBase 是纯内存操作，
    // 不会失败）。先 Reset WAL（可能阻塞，必须在 raft_core_.latch_ 之外），成功之后才推进内存 base；
    // 失败时 raft_core_.log_/commit/persisted/last_applied/wal_base 全部保持原值（等价于回滚内存 base），
    // 由 SnapshotService 报 reply.success=false 并让上层重试。
    if (wal_writer_ != nullptr && !wal_writer_->ResetAtBase(index, {}, nullptr)) {
      raft_core_.persist_errors_++;
      Logger::Event(LogLevel::kError, "install_fail",
                    {{"stage", "wal_reset"}, {"index", std::to_string(index)}});
      return false;
    }
    std::scoped_lock lock(raft_core_.latch_);
    // 安装快照：base 必须推进到快照下标（能走到这里说明快照比本地日志新，见 InstallChunk 的前置检查）。
    raft_core_.log_.ResetToBase(index, term);
    // R-SNAP-01：提交点/应用点只允许前进。调用方（ReplicaServer::InstallSnapshotChunk）已持
    // raft_core_.apply_latch_，正常不会有更旧的 ACK 在途；这里仍按"只在 index > 当前值时设置"收口，
    // 杜绝任何路径把 raft_core_.commit_index_/raft_core_.last_applied_ 写回退（回退会让 ApplyCommitted 重复 apply）。
    raft_core_.commit_index_ = std::max(raft_core_.commit_index_, index);
    raft_core_.persisted_index_ = std::max(raft_core_.persisted_index_, index);
    raft_core_.last_applied_ = std::max(raft_core_.last_applied_, index);
    raft_core_.wal_base_index_ = std::max(raft_core_.wal_base_index_.load(), index);
    return true;
  };
  snapshot_service_ = std::make_unique<SnapshotService>();
  snapshot_service_->SetContext(std::move(context));
  SnapshotMetrics snapshot_metrics;
  snapshot_metrics.snapshots_total = &snapshots_total_;
  snapshot_metrics.snapshot_chunks_total = &snapshot_chunks_total_;
  snapshot_metrics.snapshot_bytes_sent_total = &snapshot_bytes_sent_total_;
  snapshot_metrics.snapshot_send_latency = &snapshot_send_latency_;
  snapshot_metrics.install_snapshots_total = &install_snapshots_total_;
  snapshot_metrics.install_snapshot_latency = &install_snapshot_latency_;
  snapshot_metrics.persist_errors = &raft_core_.persist_errors_;
  snapshot_service_->SetMetrics(snapshot_metrics);
}

ReplicaServer::~ReplicaServer() {
  // 析构必须把线程都收掉：只 Stop() 不 StopRaft() 会留下 joinable 的 raft 线程，
  // 到 std::thread 析构时直接 std::terminate（测试里 kill/restart 节点时踩过）。
  Shutdown();
}

auto ReplicaServer::Start() -> bool {
  // B6/T05：Start 只允许成功一次。状态迁移全部在 lifecycle_latch_ 下做：
  //   - 重复 Start / Step 之后 Start 返回 false + 告警，不碰 socket、更不会把
  //     std::thread 赋给 joinable 线程（std::terminate）；
  //   - Start 失败（端口占用等）从 kStarting 回到 kStopped，允许换配置后重试。
  std::scoped_lock lifecycle_lock(lifecycle_latch_);
  if (lifecycle_ == Lifecycle::kRunning || lifecycle_ == Lifecycle::kStarting) {
    Logger::Event(LogLevel::kWarn, "lifecycle_reject", {{"op", "start"}, {"reason", "already_started"}});
    return false;
  }
  if (lifecycle_ == Lifecycle::kStopping || lifecycle_ == Lifecycle::kTerminated || stopped_ ||
      stopping_.load()) {
    Logger::Event(LogLevel::kWarn, "lifecycle_reject", {{"op", "start"}, {"reason", "start_after_stop"}});
    return false;
  }
  lifecycle_ = Lifecycle::kStarting;
  auto fail_start = [this]() {
    lifecycle_ = Lifecycle::kStopped;  // 可恢复失败：调用方可以换端口/配置后重试
    return false;
  };

  EnsureWinsock();
  Socket listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener == kInvalidSocket) {
    return fail_start();
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port_));
  // 默认只绑回环（安全）；跨机部署用 SetBindAddress("0.0.0.0") 或节点内网地址。
  if (bind_address_ == "0.0.0.0" || bind_address_.empty()) {
    address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (inet_pton(AF_INET, bind_address_.c_str(), &address.sin_addr) != 1) {
    CloseSocket(listener);
    return fail_start();
  }
  if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    CloseSocket(listener);
    return fail_start();
  }
  if (listen(listener, 8) != 0) {
    CloseSocket(listener);
    return fail_start();
  }
  listen_socket_.Reset(static_cast<std::uintptr_t>(listener));
  started_at_ = std::chrono::steady_clock::now();
  thread_ = std::thread([this]() { ServeLoop(); });
  lifecycle_ = Lifecycle::kRunning;
  return true;
}

void ReplicaServer::Stop() {
  if (tls_server_thread == this) {
    // 禁止在 worker/accept/raft 线程里停自己：join 自己 = 永久挂起（C15-6 第 3 条）。
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "stop"}, {"reason", "from_own_thread"}});
    return;
  }
  // B6/T05：停机标志先置位（不需要持锁）：Propose/Query/Apply 入口快速失败，
  // 避免 Stop() join worker 时它们还在等 10s/2s 超时。
  stopping_.store(true);
  // 幂等：析构、测试、信号处理都可能从不同线程调 Stop()；第二次进来必须什么都不做，
  // 否则会 join 已经 join 过的线程、close 已经 close 的 fd。
  std::scoped_lock lifecycle_lock(lifecycle_latch_);
  if (stopped_ || lifecycle_ == Lifecycle::kStopping || lifecycle_ == Lifecycle::kTerminated) {
    return;
  }
  lifecycle_ = Lifecycle::kStopping;
  stopped_ = true;  // 先置位：并发/重入的 Stop 立刻返回，不再碰线程字段
  stop_ = true;
  // 顺序：先让 accept 线程退出，再关监听 fd。
  // 旧写法在 accept 线程还活着时就 listen_socket_.Reset()，等于把 fd 号提前还给内核，
  // 而 ServeLoop 可能正拿着这个号继续 accept —— TSan 报的就是这条竞争。
  if (thread_.joinable()) {
    thread_.join();  // ServeLoop 最多 kAcceptPollMs 后看到 stop_ 并退出
  }
  listen_socket_.Reset();  // 此时监听 fd 的唯一读者（ServeLoop）已经退出

  {
    // 先 shutdown 唤醒阻塞在 recv 里的 worker（半死连接下直接 join 会卡满收发超时）；
    // 这里不 close：每条连接的所有权归它的 worker，谁摘除谁关闭，避免 double close。
    std::scoped_lock lock(connections_latch_);
    for (auto &connection : connections_) {
      const auto sock = static_cast<Socket>(connection.Get());
      if (sock != kInvalidSocket) {
        ShutdownSocket(sock);
      }
    }
  }
  for (auto &worker : workers_) {
    if (worker.thread.joinable()) {
      worker.thread.join();  // worker 退出前会把自己从 connections_ 摘掉并 close
    }
  }
  workers_.clear();

  {
    // 兜底：没跑到清理逻辑的连接（例如线程没起来）在这里统一释放。
    std::scoped_lock lock(connections_latch_);
    for (auto &connection : connections_) {
      connection.Reset();
    }
    connections_.clear();
  }
  lifecycle_ = Lifecycle::kTerminated;  // Stop 后不可重启（C15-6）
}

void ReplicaServer::WarnSetterAfterStart(const char *setter) {
  // S4-B0-1/C3（A-25）：C15-8 要求配置在 Start() 前冻结；运行期 setter 只做兼容 + 告警，
  // 绝不在这里 assert / 返回失败 / 丢弃配置（既有测试依赖 Start 后 SetTransport 仍生效）。
  // 注意锁序：只短暂持 lifecycle_latch_ 读状态，随后立刻释放，再进入 setter 自己的 raft_core_.latch_；
  // 不能反过来（setter 持 raft_core_.latch_ 再取 lifecycle_latch_），否则与 Stop() 持 lifecycle_latch_
  // 等待 worker 释放 raft_core_.latch_ 的路径形成锁序反转。
  bool running = false;
  {
    std::scoped_lock lifecycle_lock(lifecycle_latch_);
    running = lifecycle_ == Lifecycle::kRunning;
  }
  if (running) {
    Logger::Event(LogLevel::kWarn, "setter_after_start", {{"op", setter}, {"reason", "config_frozen_after_start"}});
  }
}

auto ReplicaServer::ConnectionCount() -> size_t {
  std::scoped_lock lock(connections_latch_);
  return connections_.size();
}

auto ReplicaServer::RecoverFromWal(std::string *error) -> bool {
  if (wal_storage_ == nullptr) {
    return true;
  }
  std::vector<WalEntry> snapshot_entries;
  int base_index = 0;
  int base_term = 0;
  bool state_restored = false;

  // 优先用 v2（状态机快照）；没有就退回 v1（单文件，内容是日志前缀）。
  if (snapshot_store_ != nullptr && (state_machine_host_ != nullptr && state_machine_host_->HasStateMachine()) && snapshot_store_->LatestIndex() > 0) {
    std::string state_path;
    std::uint64_t state_size = 0;
    if (snapshot_store_->LatestStatePath(&base_index, &base_term, &state_path, error)) {
      if (!state_machine_host_->RestoreFromFile(state_path)) {
        std::ifstream fallback(state_path, std::ios::binary | std::ios::ate);
        if (!fallback) {
          if (error != nullptr) {
            *error = "cannot open snapshot state file";
          }
          return false;
        }
        state_size = static_cast<std::uint64_t>(fallback.tellg());
        fallback.seekg(0);
        std::vector<char> state(static_cast<std::size_t>(state_size));
        if (state_size != 0 && !fallback.read(state.data(), static_cast<std::streamsize>(state_size))) {
          if (error != nullptr) {
            *error = "cannot read snapshot state file";
          }
          return false;
        }
        if (!state_machine_host_->Restore(state.data(), state.size())) {
          if (error != nullptr) {
            *error = "state machine rejected snapshot payload";
          }
          return false;
        }
      } else {
        std::error_code fs_error;
        state_size = static_cast<std::uint64_t>(std::filesystem::file_size(state_path, fs_error));
      }
    } else {
      std::vector<char> state;
      if (!snapshot_store_->Load(&base_index, &base_term, &state, error)) {
        return false;
      }
      if (!state_machine_host_->Restore(state.data(), state.size())) {
        if (error != nullptr) {
          *error = "state machine rejected snapshot payload";
        }
        return false;
      }
      state_size = state.size();
    }
    snapshot_service_->SetPosition(base_index, state_size);
    state_restored = true;
  } else if (snapshot_file_ != nullptr && snapshot_file_->Exists()) {
    if (!snapshot_file_->Read(&base_index, &base_term, &snapshot_entries, error)) {
      return false;
    }
    if (static_cast<int>(snapshot_entries.size()) != base_index) {
      if (error != nullptr) {
        *error = "snapshot entry count does not match last_index";
      }
      return false;
    }
    // v1 快照存的是日志前缀：挂状态机时用前缀重放一遍，把状态"补"出来。
    if ((state_machine_host_ != nullptr && state_machine_host_->HasStateMachine())) {
      state_machine_host_->Reset();
      for (const auto &entry : snapshot_entries) {
        state_machine_host_->Apply(entry);
      }
      state_restored = true;
      snapshot_service_->SetPosition(base_index, 0);
    }
  }
  std::vector<WalEntry> tail;
  // 分段 WAL 靠 base_index 跳过"已经进快照"的旧段；单文件实现忽略这一步。
  // 快照比日志的回收点还旧 = 中段日志已经没了，装出来的状态一定是错的。
  if (base_index < wal_storage_->BaseIndex()) {
    if (error != nullptr) {
      *error = "snapshot is older than the compacted wal (snapshot=" + std::to_string(base_index) +
               ", wal=" + std::to_string(wal_storage_->BaseIndex()) + ")";
    }
    return false;
  }
  wal_storage_->SetBaseIndex(base_index);
  if (!wal_storage_->Recover(&tail, error)) {
    return false;
  }
  {
    std::scoped_lock lock(raft_core_.latch_);
    // 恢复 = 快照前缀 + WAL 尾部；内存里仍然只保留尾部。
    raft_core_.log_.ResetToBase(base_index, base_term);
    raft_core_.log_.Append(tail);
    raft_core_.persisted_index_ = base_index + static_cast<int>(tail.size());
    // 快照覆盖的部分是已提交的；尾部提交点由 leader 后续的 AppendEntries 告知。
    raft_core_.commit_index_ = base_index;
    // 尾部还没提交，所以状态机只到 base_index 为止。
    raft_core_.last_applied_ = base_index;
  }
  (void)state_restored;
  raft_core_.wal_base_index_ = base_index;
  // 恢复完成后再启动组提交线程，避免 writer 与恢复并发访问同一个文件。
  if (wal_writer_ != nullptr && !wal_writer_->Start(error)) {
    return false;
  }
  return true;
}

auto ReplicaServer::LoadHardState(std::string *error) -> bool {
  if (hard_state_ == nullptr) {
    return true;
  }
  if (!hard_state_->Load(error)) {
    return false;
  }
  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.raft_state_.SetCurrentTerm(hard_state_->Term());
  raft_core_.raft_state_.SetVotedFor(hard_state_->VotedFor());
  return true;
}

void ReplicaServer::SetWalStorage(WalStorage *wal_storage) {
  WarnSetterAfterStart("SetWalStorage");
  wal_storage_ = wal_storage;
  wal_writer_.reset();
  if (wal_storage_ != nullptr) {
    wal_writer_ = std::make_unique<WalWriter>(wal_storage_);
  }
}

void ReplicaServer::SetWalFile(WalFile *wal_file) { SetWalStorage(wal_file); }

auto ReplicaServer::CompactWal(int upto_index) -> bool {
  if (wal_writer_ == nullptr) {
    return true;
  }
  std::string error;
  if (!wal_writer_->TruncateStorage(upto_index, &error)) {
    raft_core_.persist_errors_++;
    Logger::Event(LogLevel::kError, "wal_gc_fail", {{"index", std::to_string(upto_index)}, {"error", error}});
    return false;
  }
  if (upto_index > raft_core_.wal_base_index_.load()) {
    raft_core_.wal_base_index_ = upto_index;
  }
  raft_core_.wal_compactions_total_.Inc();
  Logger::Event(LogLevel::kInfo, "wal_gc",
                {{"base", std::to_string(upto_index)},
                 {"segments", std::to_string(wal_storage_ == nullptr ? 0 : wal_storage_->SegmentCount())}});
  return true;
}

auto ReplicaServer::WalFsyncCount() const -> std::uint64_t {
  return wal_writer_ == nullptr ? 0 : wal_writer_->FsyncCount();
}

void ReplicaServer::ApplyCommitted() {
  // R-INV-08：三个调用点都会并发进入本函数——raft 线程的 ReplicateOnce()、客户端
  // Propose() 线程、worker 线程的 Apply()/AppendEntries。只把 entries 拷贝放在
  // raft_core_.latch_ 里、ApplyBatch 放在锁外，会让两个调用者都读到同一个 raft_core_.last_applied_ = k，各自
  // Apply 同一批 (k, target] → 非幂等状态机重复生效。因此用独立的 raft_core_.apply_mutex_ 把
  // "读 target/raft_core_.last_applied_ → 取 entries → ApplyBatch → 写回 raft_core_.last_applied_" 包成一个临界区。
  //
  // 为什么不复用现有锁（详见 tcp_transport.h 字段注释）：
  //   - raft_core_.latch_：ApplyBatch 必须留在 raft_core_.latch_ 外（apply 慢不阻塞选举/心跳/复制）；
  //   - raft_core_.apply_latch_：只覆盖 follower 的 AppendEntries，leader 侧调用点不受保护，而且 Apply()
  //     已持有它，再取会自死锁。
  // 锁序：raft_core_.apply_latch_ → raft_core_.apply_mutex_ → raft_core_.latch_ → StateMachineHost::latch_（没有反方向路径）。
  // 持锁期间不调用任何 RPC / 快照：只有一次内存 ApplyBatch 和两次极短的 raft_core_.latch_ 区间。
  std::scoped_lock apply_serial(raft_core_.apply_mutex_);
  if ((state_machine_host_ == nullptr || !state_machine_host_->HasStateMachine())) {
    return;
  }
  // 与 TakeSnapshot 互斥：快照必须拍在"某个确定下标"的完整状态上（ApplyBatch 与 Serialize 的
  // 互斥由 StateMachineHost::latch_ 负责；raft_core_.apply_mutex_ 只负责 applier 之间串行）。
  std::vector<WalEntry> entries;
  int target = 0;
  {
    std::scoped_lock lock(raft_core_.latch_);
    target = raft_core_.commit_index_;
    if (target <= raft_core_.last_applied_) {
      return;
    }
    entries.reserve(static_cast<std::size_t>(target - raft_core_.last_applied_));
    for (int index = raft_core_.last_applied_ + 1; index <= target; ++index) {
      auto entry = raft_core_.log_.EntryAt(index);
      entry.index = index;
      entries.push_back(std::move(entry));
    }
  }
  // 状态机 Apply 放在 raft 锁外：apply 慢不阻塞选举/心跳/复制。
  state_machine_host_->ApplyBatch(entries);
  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.last_applied_ = std::max(raft_core_.last_applied_, target);
}

void ReplicaServer::SetSnapshotStore(SnapshotStore *snapshot_store) {
  WarnSetterAfterStart("SetSnapshotStore");
  std::scoped_lock lock(raft_core_.latch_);
  snapshot_store_ = snapshot_store;
  if (snapshot_service_ != nullptr) {
    snapshot_service_->SetStore(snapshot_store);
  }
}

void ReplicaServer::SetStateMachine(StateMachine *state_machine) {
  WarnSetterAfterStart("SetStateMachine");
  std::scoped_lock lock(raft_core_.latch_);
  state_machine_host_ = std::make_unique<StateMachineHost>(state_machine);
  if (snapshot_service_ != nullptr) {
    snapshot_service_->SetHost(state_machine_host_.get());
  }
}

auto ReplicaServer::TakeSnapshot() -> int { return snapshot_service_->TakeSnapshot(); }

auto ReplicaServer::HandleSql(const SqlRequest &request) -> SqlReply {
  SqlReply reply;
  {
    std::scoped_lock lock(raft_core_.latch_);
    reply.term = raft_core_.raft_state_.CurrentTerm();
    reply.leader_id = raft_core_.raft_state_.LeaderId();
    if (raft_core_.raft_state_.RoleValue() != Role::LEADER && !request.allow_follower_read) {
      reply.not_leader = true;
      return reply;
    }
  }
  if (!sql_handler_) {
    reply.not_leader = true;
    reply.error = "sql handler not configured";
    return reply;
  }
  return sql_handler_(request);
}

auto ReplicaServer::LastApplied() -> int {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.last_applied_;
}

auto ReplicaServer::CurrentTermCommitted() -> bool {
  std::scoped_lock lock(raft_core_.latch_);
  // R-INV-04：该标记只对"本任期的 leader"有意义。降级后即使清理路径有遗漏，
  // getter 也不能把 follower 上的过期 true 暴露给测试/调用方（它被当作读点契约）。
  return raft_core_.raft_state_.RoleValue() == Role::LEADER && raft_core_.current_term_committed_;
}

auto ReplicaServer::SnapshotIndex() -> int { return snapshot_service_->Index(); }

auto ReplicaServer::SnapshotBytes() -> std::uint64_t { return snapshot_service_->Bytes(); }

auto ReplicaServer::LoadSnapshotForSend(int *index, int *term, std::string *state_path,
                                        std::uint64_t *state_size) -> bool {
  return snapshot_service_->LoadForSend(index, term, state_path, state_size);
}

auto ReplicaServer::SendSnapshotToPeer(int peer) -> bool { return snapshot_service_->SendToPeer(peer); }

auto ReplicaServer::InstallSnapshotChunk(const SnapshotChunkRequest &request) -> SnapshotChunkReply {
  // R-SNAP-01：分块安装（v2）必须和 v1 InstallSnapshot 一样整条与 follower 的
  // AppendEntries/Apply 互斥。否则 InstallChunk 在最后一块里的 SaveFromFile/RestoreFromFile/
  // install_base 会和另一条连接上的 Apply() 交错：本地日志可能被快照覆盖掉刚 ACK 的条目，
  // 状态机被"恢复"与"增量 apply"穿插。
  //
  // 锁序（与 tcp_transport.h 的锁层级一致，无反向路径）：
  //   raft_core_.apply_latch_ → SnapshotService::snapshot_stage_latch_ → ReplicaServer::latch_
  //   （Apply() 仍是 raft_core_.apply_latch_ → raft_core_.apply_mutex_ → raft_core_.latch_；raft_core_.apply_latch_ 在最外层，
  //    因此本方法内不会出现 raft_core_.latch_ → raft_core_.apply_latch_ 的反向嵌套。）
  // 持锁期间只有快照块落盘/恢复状态机，不发起出站 RPC，不会与 RaftLoop 的发送路径形成环。
  std::scoped_lock apply_lock(raft_core_.apply_latch_);
  return snapshot_service_->InstallChunk(request);
}

auto ReplicaServer::InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply {
  std::scoped_lock apply_lock(raft_core_.apply_latch_);
  SnapshotReply reply;

  {
    std::scoped_lock lock(raft_core_.latch_);
    reply.term = raft_core_.raft_state_.CurrentTerm();
    if (request.last_index <= 0 || request.entries.size() != static_cast<std::size_t>(request.last_index)) {
      reply.success = false;  // 只接受"1..last_index 的完整前缀"
      return reply;
    }
    if (request.last_index <= raft_core_.log_.LastIndex()) {
      reply.success = true;  // 本地已经不比快照旧：幂等
      return reply;
    }
    // 关键：前缀不再保留在内存里，只记住 base 的 index/term。
    raft_core_.log_.ResetToBase(request.last_index, request.last_term);
    raft_core_.commit_index_ = request.last_index;
  }

  // 快照落盘：前缀写进 SnapshotFile；WAL 只保留快照之后的尾部（这里是空的）。
  if (snapshot_file_ != nullptr) {
    if (!snapshot_file_->Write(request.last_index, request.last_term, request.entries, nullptr)) {
      raft_core_.persist_errors_++;
      std::scoped_lock lock(raft_core_.latch_);
      reply.success = false;
      return reply;
    }
  }
  if (wal_writer_ != nullptr) {
    // base_index 必须先挪：Reset 会新建一个从 base+1 开始的段。
    if (!wal_writer_->ResetAtBase(request.last_index, {}, nullptr)) {
      raft_core_.persist_errors_++;
      std::scoped_lock lock(raft_core_.latch_);
      reply.success = false;
      return reply;
    }
  }

  {
    std::scoped_lock lock(raft_core_.latch_);
    raft_core_.persisted_index_ = request.last_index;
    raft_core_.wal_base_index_ = request.last_index;
    raft_core_.last_applied_ = request.last_index;
    snapshot_service_->SetPosition(request.last_index, 0);
    reply.success = true;
  }
  // 状态机用快照里的前缀重建（v1 协议里前缀就是日志条目，重放即"恢复状态"）。
  if (state_machine_host_ != nullptr && state_machine_host_->HasStateMachine()) {
    state_machine_host_->Reset();
    for (const auto &entry : request.entries) {
      state_machine_host_->Apply(entry);
    }
  }
  install_snapshots_total_.Inc();
  return reply;
}

void ReplicaServer::SetMetrics(MetricsRegistry *metrics) {
  metrics_ = metrics;
  if (metrics_ == nullptr) {
    return;
  }
  const std::string node_label = "node=\"" + std::to_string(id_) + "\"";
  metrics_->RegisterGauge("raft_term", node_label, [this] { return static_cast<double>(Term()); });
  metrics_->RegisterGauge("raft_role", node_label, [this] { return static_cast<double>(static_cast<int>(GetRole())); });
  metrics_->RegisterGauge("raft_leader_id", node_label, [this] { return static_cast<double>(LeaderId()); });
  metrics_->RegisterGauge("raft_log_last_index", node_label, [this] { return static_cast<double>(LogSize()); });
  metrics_->RegisterGauge("raft_commit_index", node_label, [this] { return static_cast<double>(CommitIndex()); });
  metrics_->RegisterGauge("raft_last_applied", node_label, [this] { return static_cast<double>(LastApplied()); });
  metrics_->RegisterGauge("raft_snapshot_index", node_label, [this] { return static_cast<double>(SnapshotIndex()); });
  metrics_->RegisterGauge("raft_snapshot_bytes", node_label, [this] { return static_cast<double>(SnapshotBytes()); });
  metrics_->RegisterCounter("raft_snapshots_total", node_label, &snapshots_total_);
  metrics_->RegisterCounter("raft_install_snapshots_total", node_label, &install_snapshots_total_);
  metrics_->RegisterCounter("raft_snapshot_chunks_total", node_label, &snapshot_chunks_total_);
  metrics_->RegisterCounter("raft_snapshot_bytes_sent_total", node_label, &snapshot_bytes_sent_total_);
  metrics_->RegisterHistogram("raft_install_snapshot_seconds", node_label, &install_snapshot_latency_);
  metrics_->RegisterCounter("raft_appends_total", node_label, &raft_core_.appends_total_);
  metrics_->RegisterCounter("raft_append_rejects_total", node_label, &raft_core_.append_rejects_total_);
  metrics_->RegisterCounter("raft_elections_total", node_label, &raft_core_.elections_total_);
  metrics_->RegisterCounter("raft_leader_changes_total", node_label, &raft_core_.leader_changes_total_);
  metrics_->RegisterHistogram("raft_propose_latency_seconds", node_label, &raft_core_.propose_latency_);
  metrics_->RegisterGauge("tcp_connections", node_label, [this] { return static_cast<double>(ConnectionCount()); });
  metrics_->RegisterGauge("wal_fsync_total", node_label, [this] { return static_cast<double>(WalFsyncCount()); });
  metrics_->RegisterGauge("raft_wal_base_index", node_label,
                          [this] { return static_cast<double>(raft_core_.wal_base_index_.load()); });
  metrics_->RegisterGauge("raft_persist_errors", node_label,
                          [this] { return static_cast<double>(raft_core_.persist_errors_.load()); });
  if (wal_storage_ != nullptr) {
    metrics_->RegisterGauge("wal_bytes", node_label, [this] { return static_cast<double>(wal_storage_->SizeBytes()); });
    metrics_->RegisterGauge("wal_segments", node_label,
                            [this] { return static_cast<double>(wal_storage_->SegmentCount()); });
    metrics_->RegisterGauge("wal_records", node_label,
                            [this] { return static_cast<double>(wal_storage_->RecordCount()); });
  }
  metrics_->RegisterCounter("raft_wal_compactions_total", node_label, &raft_core_.wal_compactions_total_);
  metrics_->RegisterCounter("raft_propose_failures_total", node_label, &raft_core_.propose_failures_total_);
  metrics_->RegisterGauge("raft_apply_lag", node_label,
                          [this] { return static_cast<double>(CommitIndex() - LastApplied()); });
  metrics_->RegisterHistogram("raft_wal_append_seconds", node_label, &raft_core_.wal_append_latency_);
  metrics_->RegisterHistogram("raft_snapshot_send_seconds", node_label, &snapshot_send_latency_);
  metrics_->RegisterCounter("raft_lease_renewals_total", node_label, &raft_core_.lease_renewals_total_);
  metrics_->RegisterCounter("raft_lease_reads_total", node_label, &raft_core_.lease_reads_total_);
  metrics_->RegisterCounter("raft_readindex_fallbacks_total", node_label, &raft_core_.readindex_fallbacks_total_);
  metrics_->RegisterGauge("raft_lease_valid", node_label, [this] { return LeaseValid() ? 1.0 : 0.0; });

  // 出站 RPC：按类型统计 calls/errors/latency（Prometheus label type）。
  if (auto *rpc_metrics = raft_core_.transport_ == nullptr ? nullptr : raft_core_.transport_->RpcMetrics(); rpc_metrics != nullptr) {
    for (int index = 0; index < static_cast<int>(kRpcKindCount); ++index) {
      const auto kind = static_cast<RpcKind>(index);
      const std::string rpc_labels = node_label + ",type=\"" + RpcKindName(kind) + "\"";
      if (auto *calls = rpc_metrics->RpcCallsCounter(kind); calls != nullptr) {
        metrics_->RegisterCounter("raft_rpc_requests_total", rpc_labels, calls);
      }
      if (auto *errors = rpc_metrics->RpcErrorsCounter(kind); errors != nullptr) {
        metrics_->RegisterCounter("raft_rpc_errors_total", rpc_labels, errors);
      }
      if (auto *latency = rpc_metrics->RpcLatency(kind); latency != nullptr) {
        metrics_->RegisterHistogram("raft_rpc_latency_seconds", rpc_labels, latency);
      }
    }
  }

  // B6/LK15-01：注册指标时禁止持有 raft_core_.latch_。
  // /metrics 的 Render() 持 registry 锁回调 gauge，gauge（PeerMatchIndex 等）内部再取 raft_core_.latch_，
  // 即 registry → raft_core_.latch_；本函数若持 raft_core_.latch_ 调 Register*（raft_core_.latch_ → registry）就是 ABBA 死锁。
  // 因此先在锁内把 peer 表复制成局部量，释放 raft_core_.latch_ 后再注册；gauge lambda 本身无需持锁注册。
  std::vector<int> cluster_ports;
  {
    std::scoped_lock lock(raft_core_.latch_);
    cluster_ports = raft_core_.cluster_ports_;
  }
  for (int peer = 0; peer < static_cast<int>(cluster_ports.size()); ++peer) {
    if (peer == id_) {
      continue;
    }
    const std::string labels = node_label + ",peer=\"" + std::to_string(peer) + "\"";
    metrics_->RegisterGauge("raft_peer_match_index", labels,
                            [this, peer] { return static_cast<double>(PeerMatchIndex(peer)); });
    metrics_->RegisterGauge("raft_peer_next_index", labels,
                            [this, peer] { return static_cast<double>(PeerNextIndex(peer)); });
    metrics_->RegisterGauge("raft_peer_last_ack_seconds", labels,
                            [this, peer] { return static_cast<double>(PeerLastAckSeconds(peer)); });
    metrics_->RegisterGauge("raft_follower_lag_entries", labels, [this, peer] {
      std::scoped_lock lock(raft_core_.latch_);
      if (peer < 0 || peer >= static_cast<int>(raft_core_.match_index_.size())) {
        return 0.0;
      }
      return static_cast<double>(raft_core_.log_.LastIndex() - raft_core_.match_index_[peer]);
    });
  }
}

auto ReplicaServer::PeerMatchIndex(int peer) -> int {
  std::scoped_lock lock(raft_core_.latch_);
  if (peer < 0 || peer >= static_cast<int>(raft_core_.match_index_.size())) {
    return 0;
  }
  return raft_core_.match_index_[peer];
}

auto ReplicaServer::PeerNextIndex(int peer) -> int {
  std::scoped_lock lock(raft_core_.latch_);
  if (peer < 0 || peer >= static_cast<int>(raft_core_.next_index_.size())) {
    return 0;
  }
  return raft_core_.next_index_[peer];
}

auto ReplicaServer::PeerLastAckSeconds(int peer) -> double {
  std::scoped_lock lock(raft_core_.latch_);
  if (peer < 0 || peer >= static_cast<int>(raft_core_.last_ack_.size())) {
    return -1;
  }
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - raft_core_.last_ack_[peer]).count();
}

void ReplicaServer::SetClusterPorts(std::vector<int> ports) {
  WarnSetterAfterStart("SetClusterPorts");
  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.cluster_ports_ = std::move(ports);
  const auto now = std::chrono::steady_clock::now();
  raft_core_.last_ack_.assign(raft_core_.cluster_ports_.size(), now);
  raft_core_.next_index_.assign(raft_core_.cluster_ports_.size(), raft_core_.log_.LastIndex() + 1);
  raft_core_.match_index_.assign(raft_core_.cluster_ports_.size(), 0);
  InvalidateLeaseLocked();
  raft_core_.election_deadline_ = now + std::chrono::milliseconds(raft_core_.election_timeout_ms_);
}

void ReplicaServer::SetTransport(RaftTransport *transport) {
  WarnSetterAfterStart("SetTransport");
  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.transport_ = transport;
  if (snapshot_service_ != nullptr) {
    snapshot_service_->SetTransport(transport);
  }
}

void ReplicaServer::SetAuthToken(std::string token) {
  WarnSetterAfterStart("SetAuthToken");
  std::scoped_lock lock(raft_core_.latch_);
  auth_token_ = std::move(token);
}

void ReplicaServer::SetLeaseReadEnabled(bool enabled) {
  WarnSetterAfterStart("SetLeaseReadEnabled");
  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.lease_read_enabled_ = enabled;
  if (!enabled) {
    InvalidateLeaseLocked();
  }
}

void ReplicaServer::SetLeaseDurationMs(int ms) {
  WarnSetterAfterStart("SetLeaseDurationMs");
  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.lease_duration_ms_ = std::max(1, ms);
}

void ReplicaServer::SetMaxClockDriftMs(int ms) {
  WarnSetterAfterStart("SetMaxClockDriftMs");
  std::scoped_lock lock(raft_core_.latch_);
  raft_core_.max_clock_drift_ms_ = std::max(0, ms);
}

auto ReplicaServer::LeaseValid() -> bool {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.lease_read_enabled_ && raft_core_.raft_state_.RoleValue() == Role::LEADER && raft_core_.current_term_committed_ &&
         raft_core_.lease_term_ == raft_core_.raft_state_.CurrentTerm() && std::chrono::steady_clock::now() < raft_core_.lease_expiry_;
}

void ReplicaServer::StartRaft() {
  // B6/T05：与 Start/Stop/Shutdown 用同一把 lifecycle_latch_ 串行化。
  // 两个线程并发 StartRaft 时，旧实现都会通过 joinable() 检查 → 对 joinable std::thread
  // 赋值 = std::terminate；现在第二个调用在锁内看到线程已存在 → no-op。
  if (tls_server_thread == this) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "start_raft"}, {"reason", "from_own_thread"}});
    return;
  }
  std::scoped_lock lifecycle_lock(lifecycle_latch_);
  if (stopping_.load() || lifecycle_ == Lifecycle::kStopping || lifecycle_ == Lifecycle::kTerminated ||
      shutdown_done_.load()) {
    Logger::Event(LogLevel::kWarn, "lifecycle_reject", {{"op", "start_raft"}, {"reason", "after_stop"}});
    return;
  }
  if (raft_core_.raft_thread_.joinable()) {
    return;  // 幂等：已经在跑
  }
  raft_core_.raft_stop_ = false;
  raft_core_.raft_thread_ = std::thread([this]() { RaftLoop(); });
}

void ReplicaServer::StopRaft() {
  // 从 raft 线程里停自己会 join 自己：只置停止标志并记录，不 join（C15-6 第 3 条）。
  if (tls_server_thread == this) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "stop_raft"}, {"reason", "from_own_thread"}});
    raft_core_.raft_stop_ = true;
    return;
  }
  // 幂等 + 互斥：并发 StopRaft 旧实现会 double join（UB）；锁内先 joinable 判断再 join。
  std::scoped_lock lifecycle_lock(lifecycle_latch_);
  raft_core_.raft_stop_ = true;
  if (raft_core_.raft_thread_.joinable()) {
    raft_core_.raft_thread_.join();
  }
}

void ReplicaServer::Shutdown() {
  // 禁止在 server 自己的线程里 Shutdown：会 join 自己（accept/worker/raft）。
  if (tls_server_thread == this) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "shutdown"}, {"reason", "from_own_thread"}});
    return;
  }
  // 幂等 + 不可并发：shutdown_latch_ 串行化并发调用；第二个调用等第一个跑完后直接返回，
  // 不会 double join / 对已关闭 fd double close。shutdown_done_ 让析构里的第二次调用
  // 直接返回——此时 wal_log/hard_state/snapshot_store 可能已经先于 server 析构（R-TH-07）。
  std::scoped_lock shutdown_lock(shutdown_latch_);
  if (shutdown_done_.load()) {
    return;
  }
  // 先置 stopping_：停机中的 Propose/Query/ReplicateOnce/Apply 入口立即失败，
  // 不再发 RPC、不再写 WAL，也不会让 Stop() 的 join 等满 10s（C15-6/LK15-15）。
  stopping_.store(true);
  StopRaft();  // 先不再选举/发心跳，避免停机过程中还把日志写出去
  Stop();      // 再关监听与连接（join 所有 worker，之后的写都已完成）
  if (wal_writer_ != nullptr) {
    wal_writer_->Stop();  // 排空队列、join IO 线程：已 ACK 的记录一定已经落盘
  }
  shutdown_done_.store(true);
}

auto ReplicaServer::GetRole() -> Role {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.raft_state_.RoleValue();
}

auto ReplicaServer::LeaderId() -> int {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.raft_state_.LeaderId();
}

void ReplicaServer::ResetElectionDeadlineLocked() {
  // S3/B2：算法收敛到 RaftNode 纯函数（线程局部 RNG + 每节点 id*47ms 偏置 +
  // 非法配置夹紧），ReplicaServer 只负责写回 raft_core_.election_deadline_。
  raft_core_.election_deadline_ = RaftNode::ResetElectionDeadline(std::chrono::steady_clock::now(), id_, raft_core_.election_timeout_ms_);
}

auto ReplicaServer::MajorityIndexLocked() -> int {
  // S3/B2：算法收敛到 RaftNode 纯函数。n 取 raft_core_.match_index_ 的大小（SetClusterPorts 保证与
  // raft_core_.cluster_ports_ 同尺寸），自身进度用 raft_core_.log_.LastIndex() 覆盖；n == 0 时纯函数直接返回
  // self_last_index，等价于旧实现的单节点分支。
  return RaftNode::MajorityIndex(id_, raft_core_.log_.LastIndex(), raft_core_.match_index_);
}

void ReplicaServer::AdvanceCommitLocked() {
  // S3/B2：算法收敛到 RaftNode 纯函数（Raft §5.4.2）。两处刻意保留的语义：
  //   1) 纯函数把扫描起点夹到 LastIndex()，follower 回包 match 虚高时不再越界读日志；
  //   2) raft_core_.commit_index_ 只增不减（扫描只可能找到更大的下标），且只提交 current_term 的条目；
  //      raft_core_.current_term_committed_ 与 raft_core_.commit_index_ 一起由返回值覆盖，避免只更新其中一个。
  const int candidate = MajorityIndexLocked();
  const CommitAdvance progress = RaftNode::AdvanceCommitIndex(
      raft_core_.log_, raft_core_.raft_state_.CurrentTerm(), candidate, CommitAdvance{raft_core_.commit_index_, raft_core_.current_term_committed_});
  raft_core_.commit_index_ = progress.commit_index;
  raft_core_.current_term_committed_ = progress.current_term_committed;
}

void ReplicaServer::RaftLoop() {
  tls_server_thread = this;  // B6/T05：标记线程归属，禁止本线程回调 Stop/Shutdown（C15-6）
  while (!raft_core_.raft_stop_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (raft_core_.raft_stop_.load()) {
      break;
    }
    bool elect = false;
    bool replicate = false;
    {
      std::scoped_lock lock(raft_core_.latch_);
      const auto now = std::chrono::steady_clock::now();
      if (raft_core_.raft_state_.RoleValue() == Role::LEADER) {
        int acks = 1;
        for (int peer = 0; peer < static_cast<int>(raft_core_.cluster_ports_.size()); ++peer) {
          if (peer == id_) {
            continue;
          }
          if (now - raft_core_.last_ack_[peer] <= std::chrono::milliseconds(raft_core_.election_timeout_ms_)) {
            acks++;
          }
        }
        // 宽限期要覆盖"第一轮复制可能被死节点拖住"的时间，否则刚当选就被自己误杀。
        const bool within_grace = (now - raft_core_.leader_since_) < std::chrono::milliseconds(raft_core_.election_timeout_ms_ * 3);
        if (!within_grace && acks < static_cast<int>(raft_core_.cluster_ports_.size()) / 2 + 1) {
          // R-INV-04：同 term 退位也必须清 leader 契约（raft_core_.current_term_committed_ / lease 等）。
          BecomeFollowerLocked(-1);
          Logger::Event(
              LogLevel::kWarn, "step_down",
              {{"reason", "check_quorum"},
               {"term", std::to_string(raft_core_.raft_state_.CurrentTerm())},
               {"acks", std::to_string(acks)}});
        } else if (now - raft_core_.last_round_ >= std::chrono::milliseconds(raft_core_.heartbeat_ms_)) {
          replicate = true;
        }
      } else if (now >= raft_core_.election_deadline_) {
        elect = true;
      }
    }
    if (replicate) {
      ReplicateOnce();
    }
    if (elect) {
      StartElection();
    }
  }
}

auto ReplicaServer::StartElection() -> bool {
  if (raft_core_.cluster_ports_.empty() || raft_core_.transport_ == nullptr) {
    return false;
  }
  const auto election_started = std::chrono::steady_clock::now();

  // ---- 阶段 1：PreVote（不抬任期、不落盘、不记票）----
  // 先问"如果我真抬任期，有没有可能拿到多数派"：
  //   - 拿不到就不抬 term，不打断现有 leader（分区恢复的旧节点不会把集群打散）；
  //   - 对端只在内存里按日志新旧回答，不改自己的 term/votedFor。
  int prevote_term = 0;
  int last_index = 0;
  int last_term = 0;
  {
    std::scoped_lock lock(raft_core_.latch_);
    if (raft_core_.raft_state_.RoleValue() == Role::LEADER) {
      return false;  // 已经是 leader，不需要选举
    }
    prevote_term = raft_core_.raft_state_.CurrentTerm() + 1;  // 只是"想抬到"的任期，先不写
    last_index = raft_core_.log_.LastIndex();
    last_term = raft_core_.log_.LastTerm();
    ResetElectionDeadlineLocked();  // 预投票期间别被自己的超时重复触发
  }
  Logger::Event(LogLevel::kInfo, "election_start",
                {{"proposed_term", std::to_string(prevote_term)},
                 {"last_index", std::to_string(last_index)},
                 {"last_term", std::to_string(last_term)}});

  int prevotes = 1;
  for (int peer = 0; peer < static_cast<int>(raft_core_.cluster_ports_.size()); ++peer) {
    if (peer == id_) {
      continue;
    }
    RequestVoteRequest request;
    request.term = prevote_term;
    request.candidate_id = id_;
    request.last_log_index = last_index;
    request.last_log_term = last_term;
    request.pre_vote = true;
    RequestVoteReply reply;
    if (!raft_core_.transport_->RequestVote(peer, request, &reply)) {
      continue;  // 当丢包
    }
    if (reply.granted) {
      prevotes++;
      continue;
    }
    if (reply.term >= prevote_term) {
      // 对端任期不低于我们"想抬到"的任期：说明有人更合适，别打断；顺便把任期对齐。
      std::scoped_lock lock(raft_core_.latch_);
      if (reply.term > raft_core_.raft_state_.CurrentTerm()) {
        // P0-1：看到更高任期统一降级（含清 raft_core_.current_term_committed_ / 失效 lease）。
        (void)StepDownLocked(reply.term, -1);
      } else {
        // 同 term：对端已经是这个任期，说明我落后了；退位并清 leader 易失状态。
        BecomeFollowerLocked(-1);
      }
      Logger::Event(LogLevel::kInfo, "election_abort",
                    {{"reason", "peer_term_higher"}, {"reply_term", std::to_string(reply.term)}});
      return false;
    }
  }
  const int prevote_quorum = static_cast<int>(raft_core_.cluster_ports_.size()) / 2 + 1;
  if (prevotes < prevote_quorum) {
    std::scoped_lock lock(raft_core_.latch_);
    // R-INV-04：预投票失败也走统一降级；leader_id 保留"最后已知 leader"（不伪造新 leader）。
    BecomeFollowerLocked(raft_core_.raft_state_.LeaderId());
    Logger::Event(LogLevel::kInfo, "election_abort",
                  {{"reason", "prevote_no_quorum"},
                   {"grants", std::to_string(prevotes)},
                   {"quorum", std::to_string(prevote_quorum)}});
    return false;  // 预投票都没过：不抬 term、不写盘
  }

  // ---- 阶段 2：正式选举（抬任期、投自己、先落盘、再拉票）----
  raft_core_.elections_total_.Inc();  // 只统计真正进入正式选举的次数
  int term = 0;
  int ballot_last_index = 0;
  int ballot_last_term = 0;
  {
    std::scoped_lock lock(raft_core_.latch_);
    raft_core_.raft_state_.SetRole(Role::CANDIDATE);
    raft_core_.raft_state_.SetCurrentTerm(raft_core_.raft_state_.CurrentTerm() + 1);
    raft_core_.raft_state_.SetVotedFor(id_);
    // R-INV-04：term 变更（进入新任期）时，上一任期的"已提交"结论与 lease 都必须作废。
    raft_core_.current_term_committed_ = false;
    InvalidateLeaseLocked();
    term = raft_core_.raft_state_.CurrentTerm();
    ballot_last_index = raft_core_.log_.LastIndex();
    ballot_last_term = raft_core_.log_.LastTerm();
    if (!PersistHardStateLocked()) {
      // 本任期没落盘成功：退回 follower，且新 term 里没有已知 leader（leader_id = -1）。
      BecomeFollowerLocked(-1);
      return false;
    }
    ResetElectionDeadlineLocked();
  }

  int votes = 1;
  for (int peer = 0; peer < static_cast<int>(raft_core_.cluster_ports_.size()); ++peer) {
    if (peer == id_) {
      continue;
    }
    RequestVoteRequest request;
    request.term = term;
    request.candidate_id = id_;
    request.last_log_index = ballot_last_index;
    request.last_log_term = ballot_last_term;
    request.pre_vote = false;
    RequestVoteReply reply;
    if (!raft_core_.transport_->RequestVote(peer, request, &reply)) {
      continue;
    }
    if (reply.granted) {
      votes++;
    } else if (reply.term > term) {
      std::scoped_lock lock(raft_core_.latch_);
      if (reply.term > raft_core_.raft_state_.CurrentTerm()) {
        // P0-1：正式投票回复更高任期，统一降级（leader 提示与 raft_core_.current_term_committed_ 一起收口）。
        (void)StepDownLocked(reply.term, -1);
      }
      Logger::Event(LogLevel::kWarn, "step_down",
                    {{"reason", "vote_reply_higher_term"},
                     {"old_term", std::to_string(term)},
                     {"new_term", std::to_string(reply.term)}});
      return false;
    }
  }

  const int quorum = static_cast<int>(raft_core_.cluster_ports_.size()) / 2 + 1;
  if (votes < quorum) {
    std::scoped_lock lock(raft_core_.latch_);
    // R-INV-04：新任期里没当选，leader 未知，不能保留旧 term 的 leader 契约。
    BecomeFollowerLocked(-1);
    Logger::Event(LogLevel::kInfo, "election_abort",
                  {{"reason", "vote_no_quorum"}, {"votes", std::to_string(votes)}, {"quorum", std::to_string(quorum)}});
    return false;
  }

  WalEntry noop_entry;
  bool noop_pending = false;
  bool noop_persist_ok = true;
  {
    // P0-2：no-op 也是 leader 侧写日志，必须和 Propose 共用同一把 raft_core_.log_append_latch_。
    // 否则 no-op 与并发客户端写的"内存日志顺序 vs WAL 入队顺序"同样可以互换，
    // 恢复后同一下标的条目会错位（WAL 记录不带 Raft index）。
    std::scoped_lock log_append_lock(raft_core_.log_append_latch_);
    {
      std::scoped_lock lock(raft_core_.latch_);
      raft_core_.leader_changes_total_.Inc();
      raft_core_.raft_state_.SetRole(Role::LEADER);
      raft_core_.raft_state_.SetLeaderId(id_);
      raft_core_.current_term_committed_ = false;  // 新任期必须先提交 no-op 才能确认读点
      InvalidateLeaseLocked();
      raft_core_.leader_since_ = std::chrono::steady_clock::now();
      raft_core_.last_round_ = raft_core_.leader_since_;
      for (int peer = 0; peer < static_cast<int>(raft_core_.cluster_ports_.size()); ++peer) {
        raft_core_.next_index_[peer] = raft_core_.log_.LastIndex() + 1;
        raft_core_.match_index_[peer] = 0;
      }
      // Raft §8：leader 上任先提交一条当前任期的 no-op，之后 commit_index 才可安全用于读。
      const int last_index = raft_core_.log_.LastIndex();
      noop_entry.term = raft_core_.raft_state_.CurrentTerm();
      noop_entry.lsn = last_index <= raft_core_.log_.BaseIndex() ? 0 : raft_core_.log_.EntryAt(last_index).lsn + 1;
      noop_entry.payload.clear();
      raft_core_.log_.Append(noop_entry);
      noop_pending = true;
      raft_core_.last_ack_[id_] = raft_core_.leader_since_;
      for (int peer = 0; peer < static_cast<int>(raft_core_.cluster_ports_.size()); ++peer) {
        raft_core_.last_ack_[peer] = raft_core_.leader_since_;  // 先给所有 peer 一个宽限起点
      }
    }
    if (noop_pending && wal_writer_ != nullptr && !wal_writer_->Append(noop_entry, nullptr)) {
      noop_persist_ok = false;
    }
  }
  if (!noop_persist_ok) {
    raft_core_.persist_errors_++;
    std::scoped_lock lock(raft_core_.latch_);
    // R-INV-04：no-op 落盘失败 = 本任期不可能再提交，leader 契约必须整体作废。
    BecomeFollowerLocked(-1);
    Logger::Event(LogLevel::kError, "persist_fail",
                  {{"op", "leader_noop"}, {"index", std::to_string(raft_core_.log_.LastIndex())}});
    return false;
  }
  Logger::Event(LogLevel::kInfo, "election_win",
                {{"term", std::to_string(term)},
                 {"elapsed_ms", std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - election_started)
                                                   .count())}});
  ReplicateOnce();
  return true;
}

void ReplicaServer::ReplicateOnce() {
  // T05/C15-6：停机中不再组包、不再发 RPC、不再推进 commit/lease（LK15-15）。
  if (stopping_.load()) {
    return;
  }
  struct Outgoing {
    int peer{0};
    AppendEntriesRequest request;
  };
  std::vector<Outgoing> outgoing;
  std::vector<int> need_snapshot;
  int round_term = 0;
  int round_quorum = 1;
  int round_acks = 1;  // 自己
  {
    std::scoped_lock lock(raft_core_.latch_);
    if (raft_core_.raft_state_.RoleValue() != Role::LEADER || raft_core_.transport_ == nullptr) {
      return;
    }
    round_term = raft_core_.raft_state_.CurrentTerm();
    round_quorum = static_cast<int>(raft_core_.cluster_ports_.size()) / 2 + 1;
    raft_core_.last_round_ = std::chrono::steady_clock::now();
    for (int peer = 0; peer < static_cast<int>(raft_core_.cluster_ports_.size()); ++peer) {
      if (peer == id_) {
        continue;
      }
      // follower 需要的位置已经被压进快照：逐条 AppendEntries 已经补不上了，
      // 只能整份状态传过去（分块）。
      if (raft_core_.log_.BaseIndex() > 0 && raft_core_.next_index_[peer] <= raft_core_.log_.BaseIndex() && snapshot_store_ != nullptr) {
        need_snapshot.push_back(peer);
        continue;
      }
      const int next = std::max(1, std::min(raft_core_.next_index_[peer], raft_core_.log_.LastIndex() + 1));
      AppendEntriesRequest request;
      request.term = raft_core_.raft_state_.CurrentTerm();
      request.leader_id = id_;
      request.prev_log_index = next - 1;
      request.prev_log_term = raft_core_.log_.TermAt(next - 1);
      request.leader_commit = raft_core_.commit_index_;
      // 按条目数+帧字节预算分批：一帧装不下时不能整包发，否则编码失败会被当成网络失败，
      // next_index 永远不动，落后的 follower 就永久卡住（回归测试见 append_batch_test）。
      FillAppendEntries(raft_core_.log_, next, &request);
      outgoing.push_back(Outgoing{peer, std::move(request)});
    }
  }

  for (auto &item : outgoing) {
    AppendEntriesReply reply;
    if (!raft_core_.transport_->SendAppendEntries(item.peer, item.request, &reply)) {
      continue;
    }
    std::scoped_lock lock(raft_core_.latch_);
    if (reply.term > raft_core_.raft_state_.CurrentTerm()) {
      // P0-1：AE 回复里看到更高任期，统一降级（含失效 lease / 清 raft_core_.current_term_committed_）。
      (void)StepDownLocked(reply.term, -1);
      return;
    }
    if (reply.term <= round_term) {
      round_acks++;
    }
    raft_core_.last_ack_[item.peer] = std::chrono::steady_clock::now();
    if (reply.success) {
      raft_core_.match_index_[item.peer] = std::max(raft_core_.match_index_[item.peer], reply.match_index);
      raft_core_.next_index_[item.peer] = raft_core_.match_index_[item.peer] + 1;
    } else if (reply.x_len > 0 && reply.x_term == 0) {
      raft_core_.next_index_[item.peer] = std::max(1, reply.x_len);
    } else if (reply.x_term != 0) {
      int last_of_x_term = -1;
      for (int i = raft_core_.log_.LastIndex(); i > raft_core_.log_.BaseIndex(); --i) {
        if (raft_core_.log_.TermAt(i) == reply.x_term) {
          last_of_x_term = i;
          break;
        }
      }
      raft_core_.next_index_[item.peer] = std::max(1, last_of_x_term != -1 ? last_of_x_term + 1 : reply.x_index);
    } else {
      raft_core_.next_index_[item.peer] = std::max(1, raft_core_.next_index_[item.peer] - 1);
    }
  }

  for (int peer : need_snapshot) {
    const auto snapshot_started = std::chrono::steady_clock::now();
    SendSnapshotToPeer(peer);
    snapshot_send_latency_.Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - snapshot_started).count());
  }

  {
    std::scoped_lock lock(raft_core_.latch_);
    if (raft_core_.lease_read_enabled_ && raft_core_.raft_state_.RoleValue() == Role::LEADER && raft_core_.raft_state_.CurrentTerm() == round_term &&
        round_acks >= round_quorum) {
      raft_core_.lease_term_ = round_term;
      raft_core_.lease_expiry_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(raft_core_.lease_duration_ms_);
      raft_core_.lease_renewals_total_.Inc();
    }
    AdvanceCommitLocked();
  }
  // commit 推进后要把状态机推到新的 commit 点，否则 ReadIndex 等 last_applied 会超时。
  ApplyCommitted();
}

auto ReplicaServer::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply {
  const auto propose_start = std::chrono::steady_clock::now();
  ProposeReply reply;
  WalEntry entry;
  // T05/C15-6：停机中入口快速失败——不发 RPC、不写 WAL、不等满 10s 的提交 deadline。
  // 没有这一条时 Stop() 的 worker join 最坏要等 Propose 的 10s 轮询（LK15-15/R-TH-03）。
  if (stopping_.load()) {
    std::scoped_lock lock(raft_core_.latch_);
    reply.term = raft_core_.raft_state_.CurrentTerm();
    reply.leader_id = raft_core_.raft_state_.LeaderId();
    raft_core_.propose_failures_total_.Inc();
    raft_core_.propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
    return reply;
  }
  // P0-2：raft_core_.log_.Append 的"逻辑下标顺序"必须和 wal_writer_->Append 的"入队顺序"一致。
  // WAL 记录不带 Raft index（恢复时下标 = base + 文件物理顺序），两个并发 Propose
  // 若各自在 raft_core_.latch_ 里拿到 index 5/6、却在释放锁后按抢 WalWriter 队列的顺序入队，
  // 重启后 index 5/6 的 payload 会互换；同 term 的分叉不会被冲突检测发现。
  // 用独立的 raft_core_.log_append_latch_ 把这两个动作包成一个顺序临界区（不复用 raft_core_.apply_latch_）。
  {
    std::scoped_lock log_append_lock(raft_core_.log_append_latch_);
    {
      std::scoped_lock lock(raft_core_.latch_);
      reply.term = raft_core_.raft_state_.CurrentTerm();
      reply.leader_id = raft_core_.raft_state_.LeaderId();
      if (raft_core_.raft_state_.RoleValue() != Role::LEADER) {
        raft_core_.append_rejects_total_.Inc();
        raft_core_.propose_failures_total_.Inc();
        raft_core_.propose_latency_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
        return reply;
      }
      entry.term = raft_core_.raft_state_.CurrentTerm();
      entry.lsn = lsn;
      entry.payload = payload;
      raft_core_.log_.Append(entry);
      reply.index = raft_core_.log_.LastIndex();
    }

    const auto wal_started = std::chrono::steady_clock::now();
    const bool wal_ok = wal_writer_ == nullptr || wal_writer_->Append(entry, nullptr);
    if (wal_writer_ != nullptr) {
      raft_core_.wal_append_latency_.Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - wal_started).count());
    }
    if (!wal_ok) {
      raft_core_.propose_failures_total_.Inc();
      raft_core_.persist_errors_++;
      Logger::Event(LogLevel::kError, "persist_fail", {{"op", "propose"}, {"index", std::to_string(reply.index)}});
      reply.success = false;
      return reply;
    }
  }
  {
    std::scoped_lock lock(raft_core_.latch_);
    raft_core_.persisted_index_ = std::max(raft_core_.persisted_index_, reply.index);
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
  bool committed = false;
  // 停机时立即跳出等待循环：最后一个未提交的 Propose 不应把 Shutdown 拖住 10s。
  while (!stopping_.load() && std::chrono::steady_clock::now() < deadline) {
    {
      std::scoped_lock lock(raft_core_.latch_);
      if (raft_core_.raft_state_.RoleValue() != Role::LEADER) {
        reply.term = raft_core_.raft_state_.CurrentTerm();
        reply.leader_id = raft_core_.raft_state_.LeaderId();
        return reply;
      }
      if (raft_core_.commit_index_ >= reply.index) {
        reply.success = true;
        reply.term = raft_core_.raft_state_.CurrentTerm();
        raft_core_.appends_total_.Inc();
        raft_core_.propose_latency_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
        committed = true;
        break;
      }
    }
    if (stopping_.load()) {
      break;
    }
    ReplicateOnce();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (committed) {
    // 返回 success 之前把状态机推到该下标：调用方看到成功即可读到自己写的数据。
    ApplyCommitted();
    return reply;
  }
  // 10s 内没等到多数派提交：失败返回，让客户端带 leader 提示重试。
  raft_core_.propose_failures_total_.Inc();
  raft_core_.propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
  std::scoped_lock lock(raft_core_.latch_);
  reply.term = raft_core_.raft_state_.CurrentTerm();
  reply.leader_id = raft_core_.raft_state_.LeaderId();
  return reply;
}

auto ReplicaServer::Query(const QueryRequest &request) -> QueryReply {
  QueryReply reply;
  // T05/C15-6：停机中快速失败——不发 ReadIndex 心跳、不等 2s 的状态机追平。
  if (stopping_.load()) {
    std::scoped_lock lock(raft_core_.latch_);
    reply.term = raft_core_.raft_state_.CurrentTerm();
    reply.leader_id = raft_core_.raft_state_.LeaderId();
    return reply;
  }
  int term = 0;
  int read_index = 0;
  int last_index = 0;
  int last_term = 0;
  bool lease_fast = false;
  std::vector<int> peers;
  {
    std::scoped_lock lock(raft_core_.latch_);
    reply.term = raft_core_.raft_state_.CurrentTerm();
    reply.leader_id = raft_core_.raft_state_.LeaderId();
    if (request.term > raft_core_.raft_state_.CurrentTerm()) {
      // P0-1：客户端带来的更高任期同样走统一降级（role / lease / committed 一起收口）。
      (void)StepDownLocked(request.term, -1);
      reply.term = raft_core_.raft_state_.CurrentTerm();
    }
    if (raft_core_.raft_state_.RoleValue() != Role::LEADER || state_machine_host_ == nullptr ||
        !state_machine_host_->HasStateMachine()) {
      return reply;  // 只有 leader 能给出线性一致读
    }
    if (!raft_core_.current_term_committed_) {
      return reply;  // no-op 还没提交：commit_index 可能不含上一任期已提交的条目
    }
    term = raft_core_.raft_state_.CurrentTerm();
    read_index = raft_core_.commit_index_;
    last_index = raft_core_.log_.LastIndex();
    last_term = raft_core_.log_.LastTerm();
    peers = raft_core_.cluster_ports_;
    if (raft_core_.lease_read_enabled_ && raft_core_.lease_term_ == raft_core_.raft_state_.CurrentTerm() &&
        std::chrono::steady_clock::now() < raft_core_.lease_expiry_) {
      lease_fast = true;
      raft_core_.lease_reads_total_.Inc();
    }
  }

  // 严格 ReadIndex：在**读时刻**向多数派发一轮空 AppendEntries，确认自己仍是 term 的 leader。
  // lease 有效时走快路径（不发 RPC）；lease 失效/未开启时走回退路径。
  if (peers.size() > 1 && !lease_fast) {
    if (raft_core_.lease_read_enabled_) {
      raft_core_.readindex_fallbacks_total_.Inc();
    }
    if (raft_core_.transport_ == nullptr) {
      reply.term = term;
      return reply;
    }
    int acks = 1;  // 自己
    const int quorum = static_cast<int>(peers.size()) / 2 + 1;
    for (int peer = 0; peer < static_cast<int>(peers.size()); ++peer) {
      if (peer == id_ || peers[peer] <= 0) {
        continue;
      }
      AppendEntriesRequest heartbeat;
      heartbeat.term = term;
      heartbeat.leader_id = id_;
      heartbeat.prev_log_index = last_index;
      heartbeat.prev_log_term = last_term;
      heartbeat.leader_commit = read_index;
      AppendEntriesReply heartbeat_reply;
      if (!raft_core_.transport_->SendAppendEntries(peer, heartbeat, &heartbeat_reply)) {
        continue;
      }
      if (heartbeat_reply.term > term) {
        // 有更高任期：立即退位，读失败。
        std::scoped_lock lock(raft_core_.latch_);
        if (raft_core_.raft_state_.CurrentTerm() < heartbeat_reply.term) {
          // P0-1：统一降级（清票 + 失效 lease + 清 raft_core_.current_term_committed_ + 落盘）。
          (void)StepDownLocked(heartbeat_reply.term, -1);
        }
        reply.term = raft_core_.raft_state_.CurrentTerm();
        reply.leader_id = raft_core_.raft_state_.LeaderId();
        return reply;
      }
      acks++;
      std::scoped_lock lock(raft_core_.latch_);
      if (peer < static_cast<int>(raft_core_.last_ack_.size())) {
        raft_core_.last_ack_[peer] = std::chrono::steady_clock::now();
      }
    }
    if (acks < quorum) {
      reply.term = term;
      return reply;
    }
    // 心跳期间可能已经退位/换任期：重新确认，并取最新的 commit。
    std::scoped_lock lock(raft_core_.latch_);
    if (raft_core_.raft_state_.RoleValue() != Role::LEADER || raft_core_.raft_state_.CurrentTerm() != term) {
      reply.term = raft_core_.raft_state_.CurrentTerm();
      reply.leader_id = raft_core_.raft_state_.LeaderId();
      return reply;
    }
    read_index = raft_core_.commit_index_;
  } else if (lease_fast) {
    // lease 在读开始后可能刚好过期/被更高 term 打断：重新确认。
    std::scoped_lock lock(raft_core_.latch_);
    if (raft_core_.raft_state_.RoleValue() != Role::LEADER || raft_core_.raft_state_.CurrentTerm() != term || !raft_core_.current_term_committed_ ||
        raft_core_.lease_term_ != raft_core_.raft_state_.CurrentTerm() || std::chrono::steady_clock::now() >= raft_core_.lease_expiry_) {
      reply.term = raft_core_.raft_state_.CurrentTerm();
      reply.leader_id = raft_core_.raft_state_.LeaderId();
      return reply;
    }
    read_index = raft_core_.commit_index_;
  }

  // ReadIndex 的等待部分：状态机必须至少应用到读点，否则可能读到旧值。
  // 停机中直接退出等待（失败返回），不让 Shutdown 的 worker join 等满 2s。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (!stopping_.load() && std::chrono::steady_clock::now() < deadline) {
    if (LastApplied() >= read_index) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (stopping_.load() || LastApplied() < read_index) {
    return reply;  // 超时/停机：宁可失败也不返回可能过期的值
  }

  reply.found = state_machine_host_->Query(request.key, &reply.value);
  reply.success = true;
  return reply;
}

auto ReplicaServer::PersistHardStateLocked() -> bool {
  if (hard_state_ == nullptr) {
    return true;
  }
  // 同一临界区内一次取 (currentTerm, votedFor) 的只读快照：分两次读 getter 可能被
  // 并发推进打断，落盘出"新 term 配旧票"的撕裂组合（RaftState::SnapshotHardState 就是为此设计）。
  const auto snapshot = raft_core_.raft_state_.SnapshotHardState();
  if (!hard_state_->Save(snapshot.current_term, snapshot.voted_for, nullptr)) {
    raft_core_.persist_errors_++;
    Logger::Event(LogLevel::kError, "persist_fail",
                  {{"op", "hard_state"}, {"term", std::to_string(snapshot.current_term)}});
    return false;
  }
  return true;
}

/**
 * P0-1：所有"看到更高 term"路径的统一降级收口（调用方必须持有 raft_core_.latch_）。
 *
 * 此前每个调用点各写一份，Vote() 的分支只改 term/vote、不降级：
 * 被分区隔离的旧 leader 收到新 leader 的 RequestVote(更高 term) 后 term 变了、
 * 却仍是 LEADER / leaderId=自己 / raft_core_.current_term_committed_=true，
 * 恢复网络后还能以新 term 发 AppendEntries，让 follower 截断并覆盖新 leader
 * 已提交的条目（同任期 AE 无法区分真假 leader），直接违反 Election Safety。
 *
 * 本函数做齐 Raft Figure 2 的 term 变更语义：
 *   1) raft_core_.raft_state_.StepDown(term, leader_id) 一次收口 currentTerm / votedFor / role / leaderId：
 *      currentTerm = term、votedFor = -1（新任期还没投票）、role = FOLLOWER、leaderId = leader_id；
 *   2) BecomeFollowerLocked 统一清 leader 易失状态（raft_core_.current_term_committed_ / lease / 选举 deadline）；
 *   3) fsync hard state：返回 false 表示没落盘，调用方绝不能把 granted=true /
 *      成功回复发出去（重启后会在旧任期里再投一次票）。
 *
 * 调用契约：term 必须严格大于当前 term；同 term 降级必须走 BecomeFollowerLocked
 * （那条路径不改 term/votedFor，因此不需要也不会落盘 hard state）。
 */
auto ReplicaServer::BecomeFollowerLocked(int leader_id) -> void {
  raft_core_.raft_state_.SetRole(Role::FOLLOWER);
  raft_core_.raft_state_.SetLeaderId(leader_id);
  raft_core_.current_term_committed_ = false;  // 降级后本节点不再能代表"本任期已提交过日志"
  InvalidateLeaseLocked();
  ResetElectionDeadlineLocked();
}

auto ReplicaServer::StepDownLocked(int term, int leader_id) -> bool {
  assert(term > raft_core_.raft_state_.CurrentTerm());
  raft_core_.raft_state_.StepDown(term, leader_id);
  // StepDown 已写 role/leaderId；再走一遍统一清理是幂等的，保证两条降级路径语义一致。
  BecomeFollowerLocked(leader_id);
  return PersistHardStateLocked();
}

auto ReplicaServer::Vote(const RequestVoteRequest &request) -> RequestVoteReply {
  std::scoped_lock lock(raft_core_.latch_);
  RequestVoteReply reply;

  if (request.pre_vote) {
    // PreVote 只回答"如果你真来拉票我会不会投你"：不抬任期、不落盘、不记票。
    reply.term = raft_core_.raft_state_.CurrentTerm();
    if (request.term < raft_core_.raft_state_.CurrentTerm()) {
      return reply;
    }
    const int last_index = raft_core_.log_.LastIndex();
    const int last_term = raft_core_.log_.LastTerm();
    reply.granted = request.last_log_term > last_term ||
                    (request.last_log_term == last_term && request.last_log_index >= last_index);
    return reply;
  }

  if (request.term < raft_core_.raft_state_.CurrentTerm()) {
    reply.term = raft_core_.raft_state_.CurrentTerm();
    return reply;  // 过期候选人：拒绝
  }
  if (request.term > raft_core_.raft_state_.CurrentTerm()) {
    // P0-1：抬 term 必须同时降级成 follower。旧实现只改 term/vote，
    // 被隔离的旧 leader 会继续以 LEADER 身份用新 term 发 AppendEntries，覆盖已提交条目。
    // 落盘失败就不投票（granted 保持 false），绝不能先把 granted=true 发出去。
    if (!StepDownLocked(request.term, -1)) {
      reply.term = raft_core_.raft_state_.CurrentTerm();
      return reply;
    }
  }
  reply.term = raft_core_.raft_state_.CurrentTerm();

  // §5.4.1：候选人日志必须至少和我一样新，否则不投票。
  const int last_index = raft_core_.log_.LastIndex();
  const int last_term = raft_core_.log_.LastTerm();
  const bool up_to_date =
      request.last_log_term > last_term || (request.last_log_term == last_term && request.last_log_index >= last_index);
  if (!up_to_date) {
    return reply;
  }
  if (raft_core_.raft_state_.VotedFor() != -1 && raft_core_.raft_state_.VotedFor() != request.candidate_id) {
    return reply;  // 本任期已经投给别人
  }

  // 关键顺序：先 fsync 投票记录，再把 granted=true 发出去。
  const int previous_vote = raft_core_.raft_state_.VotedFor();
  raft_core_.raft_state_.SetVotedFor(request.candidate_id);
  if (!PersistHardStateLocked()) {
    raft_core_.raft_state_.SetVotedFor(previous_vote);  // 落盘失败就回滚，绝不能假装投过
    return reply;
  }
  reply.granted = true;
  ResetElectionDeadlineLocked();  // 投了票就重置选举计时，给候选人时间拉票
  return reply;
}

auto ReplicaServer::SetPeerFaults(const PeerFaultsRequest &request) -> PeerFaultsReply {
  PeerFaultsReply reply;
  if (raft_core_.transport_ == nullptr || !fault_injection_enabled_) {
    return reply;  // 默认关闭：远程故障注入必须显式 --allow-fault-rpc
  }
  NetworkFaults faults;
  faults.partition = request.partition;
  faults.drop_every_nth = request.drop_every_nth;
  faults.delay_ms = request.delay_ms;
  raft_core_.transport_->SetNetworkFaults(request.peer, faults);
  reply.success = true;
  reply.dropped = raft_core_.transport_->DroppedCount();
  return reply;
}

auto ReplicaServer::Stats() -> ReplicaStats {
  ReplicaStats stats;
  stats.log_size = LogSize();
  stats.commit_index = CommitIndex();
  stats.term = Term();
  stats.connections = static_cast<std::uint32_t>(ConnectionCount());
  stats.requests = requests_.load();
  stats.rejected = rejected_.load();
  stats.uptime_ms = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_at_).count());
  {
    std::scoped_lock lock(raft_core_.latch_);
    stats.leader_id = raft_core_.raft_state_.LeaderId();
    stats.role = static_cast<int>(raft_core_.raft_state_.RoleValue());
  }
  return stats;
}

void ReplicaServer::ReapWorkers() {
  for (auto it = workers_.begin(); it != workers_.end();) {
    if (it->done->load()) {
      if (it->thread.joinable()) {
        it->thread.join();
      }
      it = workers_.erase(it);
    } else {
      ++it;
    }
  }
}

auto ReplicaServer::LogSize() -> int {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.log_.LastIndex();
}

auto ReplicaServer::InMemoryLogSize() -> std::size_t {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.log_.Size();
}

auto ReplicaServer::CommitIndex() -> int {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.commit_index_;
}

auto ReplicaServer::Term() -> int {
  std::scoped_lock lock(raft_core_.latch_);
  return raft_core_.raft_state_.CurrentTerm();
}

/** Apply one AppendEntries request to the local log (paper Figure 2, follower side). */
auto ReplicaServer::Apply(const AppendEntriesRequest &request) -> AppendEntriesReply {
  // T05/C15-6：停机中快速失败——不再截断/追加日志、不再写 WAL，让 Stop() 的 worker join
  // 尽快返回。reply.success=false 是安全的：leader 会把这条当丢包，恢复后重发。
  if (stopping_.load()) {
    AppendEntriesReply reply;
    std::scoped_lock lock(raft_core_.latch_);
    reply.term = raft_core_.raft_state_.CurrentTerm();
    reply.success = false;
    return reply;
  }
  // 整条请求串行化：日志落盘要被排在同一顺序上（follower 只有一个 leader，不会成为瓶颈）。
  std::scoped_lock apply_lock(raft_core_.apply_latch_);

  AppendEntriesReply reply;
  std::vector<WalEntry> to_persist;
  int rewind_records = -1;

  {
    std::scoped_lock lock(raft_core_.latch_);
    if (request.term < raft_core_.raft_state_.CurrentTerm()) {
      reply.term = raft_core_.raft_state_.CurrentTerm();
      return reply;
    }
    if (request.term > raft_core_.raft_state_.CurrentTerm()) {
      // P0-1：更高任期统一降级（清票 / 失效 lease / 清 raft_core_.current_term_committed_ / 落盘）。
      // 落盘失败就不认这个 leader：后面的截断/追加也不能做，否则会用未持久化的 term 回 ACK。
      if (!StepDownLocked(request.term, request.leader_id)) {
        reply.term = raft_core_.raft_state_.CurrentTerm();
        return reply;
      }
    } else {
      // 同 term 的合法 leader AE：candidate（或同 term 双 leader）必须退位。
      // 不能清票——本任期可能已经投给别人，清票会破坏"一任期一票"；
      // 但 leader 易失状态（raft_core_.current_term_committed_ / lease）必须统一清掉（R-INV-04）。
      BecomeFollowerLocked(request.leader_id);
    }
    reply.term = raft_core_.raft_state_.CurrentTerm();

    const int last = raft_core_.log_.LastIndex();
    if (request.prev_log_index > last) {
      reply.x_len = last + 1;
      return reply;
    }
    if (request.prev_log_index >= raft_core_.log_.BaseIndex() && raft_core_.log_.TermAt(request.prev_log_index) != request.prev_log_term) {
      const int x_term = raft_core_.log_.TermAt(request.prev_log_index);
      int x_index = request.prev_log_index;
      while (x_index > raft_core_.log_.BaseIndex() && raft_core_.log_.TermAt(x_index - 1) == x_term) {
        x_index--;
      }
      reply.x_term = x_term;
      reply.x_index = x_index;
      return reply;
    }

    int truncated_at = -1;
    for (size_t i = 0; i < request.entries.size(); i++) {
      const int index = request.prev_log_index + 1 + static_cast<int>(i);
      if (index <= raft_core_.log_.BaseIndex()) {
        continue;  // 已经压进快照的前缀：跳过，不重复写
      }
      const auto &entry = request.entries[i];
      if (index <= raft_core_.log_.LastIndex()) {
        if (raft_core_.log_.TermAt(index) != entry.term) {
          raft_core_.log_.TruncateFrom(index);
          truncated_at = index;
          raft_core_.log_.Append(entry);
        }
      } else {
        raft_core_.log_.Append(entry);
      }
    }

    if (wal_writer_ != nullptr) {
      if (truncated_at > 0) {
        rewind_records = truncated_at - 1;
      }
      const int start_index =
          std::max({(truncated_at > 0) ? truncated_at : raft_core_.persisted_index_ + 1, raft_core_.log_.BaseIndex() + 1});
      for (int index = start_index; index <= raft_core_.log_.LastIndex(); ++index) {
        to_persist.push_back(raft_core_.log_.EntryAt(index));
      }
    }
  }

  // ---- 锁外落盘：一次组提交把这一批记录 fsync 掉 ----
  if (wal_writer_ != nullptr) {
    const auto wal_started = std::chrono::steady_clock::now();
    bool ok = true;
    if (rewind_records >= 0) {
      ok = wal_writer_->RewindTo(static_cast<std::size_t>(rewind_records), nullptr);
    }
    if (ok && !to_persist.empty()) {
      ok = wal_writer_->AppendBatch(to_persist, nullptr);
    }
    raft_core_.wal_append_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - wal_started).count());
    if (!ok) {
      raft_core_.persist_errors_++;
      Logger::Event(LogLevel::kError, "persist_fail", {{"op", "append_entries"}, {"match_index", std::to_string(raft_core_.log_.LastIndex())}});
      std::scoped_lock lock(raft_core_.latch_);
      reply.success = false;
      return reply;
    }
  }

  {
    std::scoped_lock lock(raft_core_.latch_);
    if (wal_writer_ != nullptr) {
      raft_core_.persisted_index_ = raft_core_.log_.LastIndex();
    }
    if (request.leader_commit > raft_core_.commit_index_) {
      raft_core_.commit_index_ = std::min(request.leader_commit, raft_core_.log_.LastIndex());
    }
    reply.success = true;
    reply.match_index = raft_core_.log_.LastIndex();
  }
  // ACK 之前把提交点推进到状态机：客户端看到 success 时，状态已经可见。
  ApplyCommitted();
  return reply;
}

void ReplicaServer::ServeLoop() {
  tls_server_thread = this;  // B6/T05：标记线程归属（accept 线程不得回调 Stop/Shutdown）
  while (!stop_) {
    sockaddr_in peer{};
    int peer_length = sizeof(peer);
    const auto listener = static_cast<Socket>(listen_socket_.Get());
    if (listener == kInvalidSocket || !WaitReadable(listener, kAcceptPollMs)) {
      continue;  // 没有新连接：回到 while 顶部检查 stop_
    }
    Socket connection = accept(listener, reinterpret_cast<sockaddr *>(&peer), reinterpret_cast<socklen_t *>(&peer_length));
    if (connection == kInvalidSocket) {
      if (stop_) {
        break;
      }
      continue;
    }
    // 服务端连接也设超时：客户端半死时，读线程不会永久挂住。
    SetSocketTimeouts(connection, kSocketTimeoutMs, kSocketTimeoutMs);
    SetNoDelay(connection);

    // 背压：连接数超过上限时明确回 busy 再关闭，而不是无限 accept 之后把线程数撑爆。
    if (ConnectionCount() >= max_connections_.load()) {
      ByteWriter busy;
      busy.PutU8(1);  // reason: too many connections
      WriteFrame(connection, MsgType::kBusy, busy);
      rejected_++;
      rejected_total_.Inc();
      CloseSocket(connection);
      continue;
    }
    {
      std::scoped_lock lock(connections_latch_);
      connections_.emplace_back(static_cast<std::uintptr_t>(connection));
    }
    // 每个连接一个线程：leader 的长连接与状态查询的短连接互不阻塞。
    // 先把已经退出的 worker 收掉，否则状态查询跑一天就会攒下几万个 joinable 线程。
    ReapWorkers();
    auto done = std::make_shared<std::atomic<bool>>(false);
    workers_.push_back(Worker{std::thread([this, connection, done]() {
                                ServeConnection(static_cast<std::uintptr_t>(connection));
                                done->store(true);
                              }),
                              done});
  }
}

void ReplicaServer::ServeConnection(std::uintptr_t connection_value) {
  tls_server_thread = this;  // B6/T05：worker 线程不得回调本 server 的 Stop/StopRaft/Shutdown
  const auto connection = static_cast<Socket>(connection_value);
  std::string required_token;
  {
    std::scoped_lock lock(raft_core_.latch_);
    required_token = auth_token_;
  }
  if (!required_token.empty()) {
    MsgType type{};
    std::vector<char> body;
    std::string token;
    if (!ReadFrame(connection, &type, &body) || type != MsgType::kAuth || !DecodeAuth(body, &token) ||
        !ConstantTimeEquals(token, required_token)) {
      CloseSocket(connection);
      return;
    }
  }
  while (!stop_) {
    MsgType type{};
    std::vector<char> body;
    if (!ReadFrame(connection, &type, &body)) {
      break;  // 连接断开，或帧非法（magic/版本/长度超限）
    }
    requests_++;
    requests_total_.Inc();
    if (type == MsgType::kStatusRequest) {
      const auto stats = Stats();
      ByteWriter reply;
      EncodeReplicaStats(stats, &reply);
      if (!WriteFrame(connection, MsgType::kStatusReply, reply)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kRequestVote) {
      RequestVoteRequest vote_request;
      if (!DecodeRequestVote(body, &vote_request)) {
        break;
      }
      const auto vote_reply = Vote(vote_request);
      ByteWriter reply_body;
      EncodeRequestVoteReply(vote_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kRequestVoteReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kInstallSnapshot) {
      SnapshotRequest snapshot;
      if (!DecodeSnapshotRequest(body, &snapshot)) {
        break;
      }
      const auto snapshot_reply = InstallSnapshot(snapshot);
      ByteWriter reply_body;
      EncodeSnapshotReply(snapshot_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kInstallSnapshotReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kInstallSnapshotChunk) {
      SnapshotChunkRequest chunk;
      if (!DecodeSnapshotChunk(body, &chunk)) {
        break;
      }
      const auto chunk_reply = InstallSnapshotChunk(chunk);
      ByteWriter reply_body;
      EncodeSnapshotChunkReply(chunk_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kInstallSnapshotChunkReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kPropose) {
      ProposeRequest propose;
      if (!DecodePropose(body, &propose)) {
        break;
      }
      const auto propose_reply = Propose(propose.payload, propose.lsn);
      ByteWriter reply_body;
      EncodeProposeReply(propose_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kProposeReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kQuery) {
      QueryRequest query;
      if (!DecodeQuery(body, &query)) {
        break;
      }
      const auto query_reply = Query(query);
      ByteWriter reply_body;
      EncodeQueryReply(query_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kQueryReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kSetPeerFaults) {
      PeerFaultsRequest faults;
      if (!DecodePeerFaults(body, &faults)) {
        break;
      }
      const auto faults_reply = SetPeerFaults(faults);
      ByteWriter reply_body;
      EncodePeerFaultsReply(faults_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kSetPeerFaultsReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kTakeSnapshot) {
      TakeSnapshotReply snapshot_reply;
      snapshot_reply.term = Term();
      snapshot_reply.index = TakeSnapshot();
      snapshot_reply.bytes = SnapshotBytes();
      snapshot_reply.success = snapshot_reply.index >= 0;
      ByteWriter reply_body;
      EncodeTakeSnapshotReply(snapshot_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kTakeSnapshotReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kSqlQuery) {
      SqlRequest request;
      if (!DecodeSqlRequest(body, &request)) {
        break;
      }
      const auto reply = HandleSql(request);
      ByteWriter reply_body;
      EncodeSqlReply(reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kSqlQueryReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type != MsgType::kAppendEntries) {
      break;  // 未知类型：不猜，直接关
    }
    AppendEntriesRequest request;
    if (!DecodeAppendRequest(body, &request)) {
      break;  // 畸形请求：关连接，绝不按声明去分配内存
    }

    const auto reply = Apply(request);
    ByteWriter reply_body;
    EncodeAppendReply(reply, &reply_body);
    if (!WriteFrame(connection, MsgType::kAppendReply, reply_body)) {
      break;
    }
  }
  // 连接结束：先把 fd 从 connections_ 里摘掉（Release 放弃所有权），再自己 close。
  // 少了这一步，SocketHandle 仍持有这个已经关掉的 fd 号：fd 号会被内核复用，
  // Stop() 再 close 一次就可能关掉别的线程刚建好的 socket（double close）。
  {
    std::scoped_lock lock(connections_latch_);
    for (auto it = connections_.begin(); it != connections_.end(); ++it) {
      if (it->Get() == connection_value) {
        it->Release();
        connections_.erase(it);
        break;
      }
    }
  }
  CloseSocket(connection);
}
//===----------------------------------------------------------------------===//
// TcpTransport
//===----------------------------------------------------------------------===//

TcpTransport::TcpTransport(std::vector<int> ports)
    : ports_(std::move(ports)),
      hosts_(ports_.size(), "127.0.0.1"),
      sockets_(ports_.size()),
      locks_(ports_.size()),
      faults_(ports_.size()),
      fault_counters_(ports_.size(), 0) {
  EnsureWinsock();
}

TcpTransport::~TcpTransport() = default;

TcpTransport::RpcScope::~RpcScope() {
  const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
  transport_->RecordRpc(kind_, !failed_, elapsed);
}

auto TcpTransport::RpcCalls(RpcKind kind) const -> std::uint64_t {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? rpc_stats_[index].calls.Value() : 0;
}

auto TcpTransport::RpcErrors(RpcKind kind) const -> std::uint64_t {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? rpc_stats_[index].errors.Value() : 0;
}

auto TcpTransport::RpcCallsCounter(RpcKind kind) -> const Counter * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].calls : nullptr;
}

auto TcpTransport::RpcErrorsCounter(RpcKind kind) -> const Counter * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].errors : nullptr;
}

auto TcpTransport::RpcLatency(RpcKind kind) -> Histogram * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].latency : nullptr;
}

void TcpTransport::RecordRpc(RpcKind kind, bool ok, double seconds) {
  const auto index = static_cast<std::size_t>(kind);
  if (index >= rpc_stats_.size()) {
    return;
  }
  auto &stat = rpc_stats_[index];
  stat.calls.Inc();
  if (!ok) {
    stat.errors.Inc();
  }
  stat.latency.Observe(seconds);
}

void TcpTransport::SetNetworkFaults(int peer, const NetworkFaults &faults) {
  std::scoped_lock lock(fault_latch_);
  if (peer < 0 || peer >= static_cast<int>(faults_.size())) {
    return;
  }
  faults_[static_cast<std::size_t>(peer)] = faults;
}

void TcpTransport::ClearNetworkFaults() {
  std::scoped_lock lock(fault_latch_);
  std::fill(faults_.begin(), faults_.end(), NetworkFaults{});
}

auto TcpTransport::ShouldDrop(int peer) -> bool {
  NetworkFaults faults;
  {
    std::scoped_lock lock(fault_latch_);
    if (peer < 0 || peer >= static_cast<int>(faults_.size())) {
      return false;
    }
    faults = faults_[static_cast<std::size_t>(peer)];
    if (faults.partition) {
      dropped_++;
      return true;
    }
    if (faults.drop_every_nth > 0) {
      auto &counter = fault_counters_[static_cast<std::size_t>(peer)];
      counter++;
      if (counter % static_cast<std::uint64_t>(faults.drop_every_nth) == 0) {
        dropped_++;
        return true;
      }
    }
  }
  if (faults.delay_ms > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(faults.delay_ms));
  }
  return false;
}

void TcpTransport::SetPeerAddress(int node, std::string host, int port) {
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    return;
  }
  hosts_[static_cast<std::size_t>(node)] = std::move(host);
  ports_[static_cast<std::size_t>(node)] = port;
}

auto TcpTransport::Connect(int follower) -> std::uintptr_t {
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    return 0;
  }
  if (sockets_[follower].Valid()) {
    return sockets_[follower].Get();
  }
  const auto port = static_cast<uint16_t>(ports_[follower]);
  const auto &host = hosts_[follower];
  Socket connection = kInvalidSocket;
  // 优先按 IPv4 字面量解析；失败再走 getaddrinfo（K8s 里 peer 是 DNS 名）。
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1) {
    connection = ConnectSocket(address, kConnectTimeoutMs);
  } else {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) == 0 && result != nullptr) {
      auto *resolved = reinterpret_cast<sockaddr_in *>(result->ai_addr);
      resolved->sin_port = htons(port);
      connection = ConnectSocket(*resolved, kConnectTimeoutMs);
      freeaddrinfo(result);
    }
  }
  if (connection == kInvalidSocket) {
    return 0;
  }
  sockets_[follower].Reset(static_cast<std::uintptr_t>(connection));
  if (!auth_token_.empty()) {
    ByteWriter auth_body;
    EncodeAuth(auth_token_, &auth_body);
    if (!WriteFrame(connection, MsgType::kAuth, auth_body)) {
      sockets_[follower].Reset();
      return 0;
    }
  }
  return sockets_[follower].Get();
}

void TcpTransport::Warmup() {
  for (int follower = 0; follower < static_cast<int>(ports_.size()); ++follower) {
    std::scoped_lock lock(locks_[follower]);
    Connect(follower);
  }
}

auto TcpTransport::Propose(int node, const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kPropose};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ProposeRequest request;
  request.payload = payload;
  request.lsn = lsn;
  ByteWriter body;
  EncodePropose(request, &body);
  if (!WriteFrame(connection, MsgType::kPropose, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kProposeReply ||
      !DecodeProposeReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::Query(int node, const QueryRequest &request, QueryReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kQuery};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  EncodeQuery(request, &body);
  if (!WriteFrame(connection, MsgType::kQuery, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kQueryReply ||
      !DecodeQueryReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::SetPeerFaults(int node, const PeerFaultsRequest &request, PeerFaultsReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kFaults};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  EncodePeerFaults(request, &body);
  if (!WriteFrame(connection, MsgType::kSetPeerFaults, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kSetPeerFaultsReply ||
      !DecodePeerFaultsReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::InstallSnapshot(int follower, const SnapshotRequest &request, SnapshotReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kInstallSnapshot};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  if (!EncodeSnapshotRequest(request, &body)) {
    rpc_scope.Fail();
    return false;
  }
  if (!WriteFrame(connection, MsgType::kInstallSnapshot, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kInstallSnapshotReply ||
      !DecodeSnapshotReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::InstallSnapshotChunk(int follower, const SnapshotChunkRequest &request, SnapshotChunkReply *reply)
    -> bool {
  RpcScope rpc_scope{this, RpcKind::kInstallChunk};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  if (!EncodeSnapshotChunk(request, &body)) {
    rpc_scope.Fail();
    return false;
  }
  if (!WriteFrame(connection, MsgType::kInstallSnapshotChunk, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kInstallSnapshotChunkReply ||
      !DecodeSnapshotChunkReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::RequestVote(int follower, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kVote};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  SocketTimeoutScope timeout_scope{connection};
  SetSocketTimeouts(connection, kVoteTimeoutMs, kVoteTimeoutMs);

  ByteWriter body;
  EncodeRequestVote(request, &body);
  if (!WriteFrame(connection, MsgType::kRequestVote, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kRequestVoteReply ||
      !DecodeRequestVoteReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::TakeSnapshot(int node, TakeSnapshotReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kTakeSnapshot};
  if (node < 0 || node >= static_cast<int>(ports_.size()) || reply == nullptr) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  ByteWriter body;
  if (!WriteFrame(connection, MsgType::kTakeSnapshot, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kTakeSnapshotReply ||
      !DecodeTakeSnapshotReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::SqlQuery(int node, const SqlRequest &request, SqlReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kSql};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  ByteWriter body;
  EncodeSqlRequest(request, &body);
  if (!WriteFrame(connection, MsgType::kSqlQuery, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kSqlQueryReply ||
      !DecodeSqlReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::QueryStats(int follower, ReplicaStats *stats) -> bool {
  RpcScope rpc_scope{this, RpcKind::kStats};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter request;
  if (!WriteFrame(connection, MsgType::kStatusRequest, request)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> body;
  if (!ReadFrame(connection, &type, &body) || type != MsgType::kStatusReply || !DecodeReplicaStats(body, stats)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::QueryStatus(int follower, int *log_size, int *commit_index) -> bool {
  ReplicaStats stats;
  if (!QueryStats(follower, &stats)) {
    return false;
  }
  if (log_size != nullptr) {
    *log_size = stats.log_size;
  }
  if (commit_index != nullptr) {
    *commit_index = stats.commit_index;
  }
  return true;
}

auto TcpTransport::Probe(int port, int timeout_ms) -> bool {
  EnsureWinsock();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Socket connection = ConnectSocket(address, 200);
    if (connection != kInvalidSocket) {
      CloseSocket(connection);
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

auto TcpTransport::SendAppendEntries(int follower, const AppendEntriesRequest &request, AppendEntriesReply *reply)
    -> bool {
  RpcScope rpc_scope{this, RpcKind::kAppend};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  ByteWriter body;
  if (!EncodeAppendRequest(request, &body)) {
    return false;  // 本地就拒绝，省得发一个对端必然拒绝的包
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  SocketTimeoutScope timeout_scope{connection};
  SetSocketTimeouts(connection, kAppendTimeoutMs, kAppendTimeoutMs);

  if (!WriteFrame(connection, MsgType::kAppendEntries, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kAppendReply) {
    sockets_[follower].Reset();  // 对端说 busy / 回了别的类型：这条连接不能复用
    rpc_scope.Fail();
    return false;
  }
  if (!DecodeAppendReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  sends_++;
  return true;
}

}  // namespace bustub::replication
