//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_test_util.h
//
// Identification: test/replica/sql_ingress_test_util.h
//
// Phase 2B：sql_ingress_* 测试共用的独立 wire 编解码 / raw loopback socket / 门控小工具。
//
// 故意不复用生产 wire_codec 的编解码来做断言（避免"自己测自己"）：这里的字节写/读与
// wire_codec.cpp 的 v3 帧格式、C6 协议协商与 SqlRequest/SqlReply 布局各自独立实现，
// 测试真实 TcpTransport 与 raw socket 两端都能对上。
//
// 仅 POSIX/Linux（epoll 入口）；非 Linux 平台整个头为空，测试文件不编译用例。
//
//===----------------------------------------------------------------------===//

#pragma once

#if defined(__linux__)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>  // NOLINT
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "replication/client_messages.h"
#include "replication/sql_ingress_server.h"
#include "replication/tcp_transport.h"

namespace bustub::replication::sql_ingress_test {

// ── wire 常量（与 src/replication/wire_codec.cpp 的冻结值一致）────────────────
inline constexpr std::uint32_t kWireMagic = 0x314C5242U;
inline constexpr std::uint8_t kWireVersion = 3;
inline constexpr std::size_t kWireHeaderBytes = 12;
inline constexpr std::uint32_t kWireMaxBodyBytes = 8U * 1024U * 1024U;

inline constexpr std::uint8_t kMsgAppendEntries = 1;
inline constexpr std::uint8_t kMsgBusy = 5;
inline constexpr std::uint8_t kMsgAuth = 18;
inline constexpr std::uint8_t kMsgSqlQuery = 21;
inline constexpr std::uint8_t kMsgSqlQueryReply = 22;
inline constexpr std::uint8_t kMsgProtocolHello = 23;
inline constexpr std::uint8_t kMsgProtocolReply = 24;

// ── 小端写/读（独立于生产编解码）───────────────────────────────────────────

inline void PutU8(std::vector<char> *out, std::uint8_t value) { out->push_back(static_cast<char>(value)); }

inline void PutU32(std::vector<char> *out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    PutU8(out, static_cast<std::uint8_t>((value >> shift) & 0xFFU));
  }
}

inline void PutI32(std::vector<char> *out, std::int32_t value) { PutU32(out, static_cast<std::uint32_t>(value)); }

inline void PutU64(std::vector<char> *out, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    PutU8(out, static_cast<std::uint8_t>((value >> shift) & 0xFFU));
  }
}

inline void PutString(std::vector<char> *out, const std::string &value) {
  PutU32(out, static_cast<std::uint32_t>(value.size()));
  out->insert(out->end(), value.begin(), value.end());
}

inline auto ReadU32At(const char *data) -> std::uint32_t {
  std::uint32_t value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(*data++)) << shift;
  }
  return value;
}

/** 只按小端读 body；越界返回 false。 */
class BodyReader {
 public:
  explicit BodyReader(const std::vector<char> &body) : data_(body.data()), size_(body.size()) {}

  auto GetU8(std::uint8_t *value) -> bool {
    if (offset_ + 1 > size_) {
      return false;
    }
    *value = static_cast<std::uint8_t>(data_[offset_++]);
    return true;
  }

  auto GetU32(std::uint32_t *value) -> bool {
    char raw[4];
    if (!GetBytes(raw, sizeof(raw))) {
      return false;
    }
    *value = ReadU32At(raw);
    return true;
  }

  auto GetI32(std::int32_t *value) -> bool {
    std::uint32_t raw = 0;
    if (!GetU32(&raw)) {
      return false;
    }
    *value = static_cast<std::int32_t>(raw);
    return true;
  }

  auto GetU64(std::uint64_t *value) -> bool {
    std::uint64_t result = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      std::uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<std::uint64_t>(byte) << shift;
    }
    *value = result;
    return true;
  }

  auto GetBytes(char *out, std::size_t length) -> bool {
    if (offset_ + length > size_) {
      return false;
    }
    std::memcpy(out, data_ + offset_, length);
    offset_ += length;
    return true;
  }

  auto GetString(std::string *value, std::uint32_t max_length) -> bool {
    std::uint32_t length = 0;
    if (!GetU32(&length) || length > max_length) {
      return false;
    }
    value->assign(length, '\0');
    return length == 0 || GetBytes(value->data(), length);
  }

  auto AtEnd() const -> bool { return offset_ == size_; }

 private:
  const char *data_;
  std::size_t size_;
  std::size_t offset_{0};
};

// ── 请求/应答 body 编解码（与 C6/wire 布局独立对齐）──────────────────────────

inline auto EncodeHelloRequest(std::uint32_t min_version, std::uint32_t max_version) -> std::vector<char> {
  std::vector<char> body;
  PutU32(&body, min_version);
  PutU32(&body, max_version);
  return body;
}

inline auto EncodeAuthBody(const std::string &token) -> std::vector<char> {
  std::vector<char> body;
  PutString(&body, token);
  return body;
}

inline auto MakeSqlRequest(const std::string &sql, std::uint64_t request_id = 1, bool allow_follower_read = true)
    -> SqlRequest {
  SqlRequest request;
  request.request_id = request_id;
  request.allow_follower_read = allow_follower_read;
  request.sql = sql;
  return request;
}

/** 编码 SqlRequest body；v2（协商后）时体尾追加 u32 版本，v1 不追加。 */
inline auto EncodeSqlRequestBody(const SqlRequest &request, std::uint32_t declared_version, bool with_version_tail)
    -> std::vector<char> {
  std::vector<char> body;
  PutU64(&body, request.request_id);
  PutU8(&body, request.allow_follower_read ? 1 : 0);
  PutU8(&body, request.request_read_index ? 1 : 0);
  PutU8(&body, request.request_txn_status ? 1 : 0);
  PutU8(&body, static_cast<std::uint8_t>(request.read_policy));
  PutU64(&body, request.min_apply_index);
  PutString(&body, request.client_id);
  PutString(&body, request.txn_id);
  PutString(&body, request.sql);
  if (with_version_tail) {
    PutU32(&body, declared_version);
  }
  return body;
}

struct DecodedHelloReply {
  bool ok{false};
  std::uint32_t agreed_version{0};
  std::uint32_t server_min_version{0};
  std::uint32_t server_max_version{0};
  std::string error;
};

inline auto DecodeHelloReplyBody(const std::vector<char> &body, DecodedHelloReply *reply) -> bool {
  BodyReader reader{body};
  std::uint8_t ok = 0;
  std::uint32_t error_length = 0;
  if (!reader.GetU8(&ok) || !reader.GetU32(&reply->agreed_version) || !reader.GetU32(&reply->server_min_version) ||
      !reader.GetU32(&reply->server_max_version) || !reader.GetU32(&error_length) || error_length > 4096) {
    return false;
  }
  reply->ok = ok != 0;
  reply->error.assign(error_length, '\0');
  if (error_length != 0 && !reader.GetBytes(reply->error.data(), error_length)) {
    return false;
  }
  return reader.AtEnd();
}

/** 解码 SqlReply body；has_version_field 报告体尾是否有 protocol_version。 */
inline auto DecodeSqlReplyBody(const std::vector<char> &body, SqlReply *reply, bool *has_version_field) -> bool {
  BodyReader reader{body};
  std::uint8_t success = 0;
  std::uint8_t not_leader = 0;
  std::uint8_t not_ready = 0;
  std::uint8_t stale = 0;
  constexpr std::uint32_t kMaxDecodeString = 16U * 1024U * 1024U;
  if (!reader.GetI32(&reply->term) || !reader.GetI32(&reply->leader_id) || !reader.GetU8(&success) ||
      !reader.GetU8(&not_leader) || !reader.GetU8(&not_ready) || !reader.GetU8(&stale) ||
      !reader.GetI32(&reply->txn_status) || !reader.GetU64(&reply->read_index) ||
      !reader.GetU64(&reply->applied_index) || !reader.GetString(&reply->txn_id, 4096U) ||
      !reader.GetString(&reply->output, kMaxDecodeString) || !reader.GetString(&reply->error, kMaxDecodeString)) {
    return false;
  }
  reply->success = success != 0;
  reply->not_leader = not_leader != 0;
  reply->not_ready = not_ready != 0;
  reply->stale = stale != 0;
  *has_version_field = !reader.AtEnd();
  if (*has_version_field) {
    if (!reader.GetU32(&reply->protocol_version)) {
      return false;
    }
  } else {
    reply->protocol_version = kSqlRpcProtocolVersionV1;
  }
  return reader.AtEnd();
}

// ── 组帧 / raw socket 收发 ──────────────────────────────────────────────────

inline auto BuildWireFrame(std::uint8_t type, const std::vector<char> &body) -> std::string {
  std::vector<char> frame;
  PutU32(&frame, kWireMagic);
  PutU8(&frame, kWireVersion);
  PutU8(&frame, type);
  PutU8(&frame, 0);
  PutU8(&frame, 0);
  PutU32(&frame, static_cast<std::uint32_t>(body.size()));
  frame.insert(frame.end(), body.begin(), body.end());
  return std::string(frame.begin(), frame.end());
}

inline auto SendAll(int fd, const std::string &data) -> bool {
  std::size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t written = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(written);
  }
  return true;
}

inline auto SendFrameRaw(int fd, std::uint8_t type, const std::vector<char> &body) -> bool {
  return SendAll(fd, BuildWireFrame(type, body));
}

/** 只发 12 字节帧头（坏 magic/version/超长 body 等畸形帧用）。 */
inline auto SendRawHeader(int fd, std::uint32_t magic, std::uint8_t version, std::uint8_t type,
                          std::uint32_t body_length) -> bool {
  std::vector<char> header;
  PutU32(&header, magic);
  PutU8(&header, version);
  PutU8(&header, type);
  PutU8(&header, 0);
  PutU8(&header, 0);
  PutU32(&header, body_length);
  return SendAll(fd, std::string(header.begin(), header.end()));
}

inline auto RecvExact(int fd, char *data, std::size_t length) -> bool {
  std::size_t got = 0;
  while (got < length) {
    const ssize_t n = ::recv(fd, data + got, length - got, 0);
    if (n > 0) {
      got += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return false;
  }
  return true;
}

/** 读一帧（校验 magic/version/body 上限）；EOF/超时/坏帧返回 false。 */
inline auto RecvFrameRaw(int fd, std::uint8_t *type, std::vector<char> *body) -> bool {
  char header[kWireHeaderBytes];
  if (!RecvExact(fd, header, sizeof(header))) {
    return false;
  }
  if (ReadU32At(header) != kWireMagic || static_cast<std::uint8_t>(header[4]) != kWireVersion) {
    return false;
  }
  *type = static_cast<std::uint8_t>(header[5]);
  const std::uint32_t body_length = ReadU32At(header + 8);
  if (body_length > kWireMaxBodyBytes) {
    return false;
  }
  body->assign(body_length, 0);
  return body_length == 0 || RecvExact(fd, body->data(), body_length);
}

inline auto CloseFd(int fd) -> void {
  if (fd >= 0) {
    ::close(fd);
  }
}

inline auto PickFreePort() -> int {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = 0;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return -1;
  }
  socklen_t length = sizeof(address);
  if (::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0) {
    ::close(fd);
    return -1;
  }
  ::close(fd);
  return ntohs(address.sin_port);
}

/** 占用一个 loopback 端口（Start 失败/回滚测试的阻塞 listener）；返回 fd。 */
inline auto ListenLoopback(int port) -> int {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  int reuse = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<std::uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(fd, 8) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

/** 连接 loopback:port 并设置收发超时；失败返回 -1。 */
inline auto ConnectTo(int port, int timeout_ms = 2000) -> int {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<std::uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return -1;
  }
  timeval timeout{};
  timeout.tv_sec = timeout_ms / 1000;
  timeout.tv_usec = (timeout_ms % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  return fd;
}

template <typename Predicate>
inline auto WaitUntil(Predicate predicate, int timeout_ms = 3000) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

inline auto CountOpenFds() -> std::size_t {
  std::size_t count = 0;
  for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd")) {
    (void)entry;
    ++count;
  }
  return count;
}

inline auto CountThreads() -> std::size_t {
  std::size_t count = 0;
  for (const auto &entry : std::filesystem::directory_iterator("/proc/self/task")) {
    (void)entry;
    ++count;
  }
  return count;
}

/** 两态门闩：带超时的 WaitFor 避免断言失败时 teardown 永久等待。 */
class ManualGate {
 public:
  void WaitFor(std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, limit, [this] { return open_; });
  }

  void Open() {
    {
      std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_{false};
};

/** join 守卫：断言失败提前返回时也不会让 joinable std::thread 触发 std::terminate。 */
class ScopedThread {
 public:
  template <typename Function>
  explicit ScopedThread(Function &&function) : thread_(std::forward<Function>(function)) {}
  ~ScopedThread() { Join(); }
  ScopedThread(const ScopedThread &) = delete;
  auto operator=(const ScopedThread &) -> ScopedThread & = delete;
  ScopedThread(ScopedThread &&) = delete;
  auto operator=(ScopedThread &&) -> ScopedThread & = delete;

  void Join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::thread thread_;
};

inline auto EchoHandler(std::atomic<int> *calls) -> SqlIngressServer::SqlHandler {
  return [calls](const SqlRequest &request) {
    if (calls != nullptr) {
      calls->fetch_add(1);
    }
    SqlReply reply;
    reply.success = true;
    reply.term = 7;
    reply.leader_id = 0;
    reply.output = "echo:" + request.sql;
    return reply;
  };
}

}  // namespace bustub::replication::sql_ingress_test

#endif  // defined(__linux__)
