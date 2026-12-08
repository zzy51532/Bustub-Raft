//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_rpc_version_test.cpp
//
// Identification: test/replica/sql_rpc_version_test.cpp
//
// 方向一 C6：SQL RPC 协议版本协商（MsgType::kProtocolHello / kProtocolReply +
// SqlRequest/SqlReply 尾部 protocol_version）的 wire 级测试。
//
// 覆盖矩阵（需求 4）：
//   1) 新 client ↔ 新 server：hello 协商 v2，SQL 走 v2 编码（请求/应答尾部带版本），
//      且"server 返回 min(client_max, server_max)"（raw hello [1,9] → agreed=2）；
//   2) 新 client ↔ 老 server（模拟）：老 server 不认识 kProtocolHello、按旧行为关连接；
//      新 client 必须重建连接并回退 legacy v1，SQL 请求体不带尾字段，仍拿到旧格式应答；
//   3) 老 client ↔ 新 server：没有 hello 的连接按 legacy v1 处理，新 server 接受缺失
//      protocol_version 的请求（缺失=1），回 legacy 格式应答（旧解码"读完必须到 body 尾"）；
//   4) 未知版本：hello 区间无交集 → 明确错误；请求声明未知版本 / 未协商就声明 v2 →
//      明确错误（不是静默错位）；错误应答本身仍是可解码的合法帧；
//   5) 畸形帧：畸形 hello、畸形 SQL body 回明确错误；坏 magic / 超长 body 直接关连接，
//      服务器不按声明长度分配内存、不解析垃圾。
//
// 测试手法：真实 loopback TCP。server 侧用 ReplicaTestEnv（ReplicaBuilder 装配，只起网络
// 服务、不跑 Raft 循环，request.allow_follower_read=true 让 SQL 走到注入的 handler）；
// client 侧同时覆盖真实 TcpTransport::SqlQuery（协商/回退路径）与 raw socket（compat /
// 畸形帧 / 未知版本）。raw socket 让 Windows 不适用的用例整文件编译掉（POSIX-only，
// 与 test/recovery/prevote_test.cpp 同一约定；doc33 §5.3 登记平台差异）。
//
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/tcp_transport.h"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstring>
#include <memory>
#include <thread>  // NOLINT
#include <utility>

#include "../support/replica_test_env.h"

namespace bustub::replication {

namespace {

// ── wire 常量（与 src/replication/tcp_transport.cpp 的冻结值逐字一致）──────────
constexpr uint32_t kFrameMagic = 0x314C5242;  // 'B''R''L''1' 小端
constexpr uint8_t kFrameVersion = 3;          // 帧头版本：C6 不改
constexpr uint8_t kMsgSqlQuery = 21;
constexpr uint8_t kMsgSqlQueryReply = 22;
constexpr uint8_t kMsgProtocolHello = 23;   // C6 新增
constexpr uint8_t kMsgProtocolReply = 24;   // C6 新增
constexpr std::size_t kFrameHeaderBytes = 12;

// ── 小端字节写/读（测试侧独立实现，故意不复用生产代码，避免"自己测自己"）──────

void PutU8(std::vector<char> *out, uint8_t value) { out->push_back(static_cast<char>(value)); }

void PutU32(std::vector<char> *out, uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    PutU8(out, static_cast<uint8_t>((value >> shift) & 0xFFU));
  }
}

void PutI32(std::vector<char> *out, int32_t value) { PutU32(out, static_cast<uint32_t>(value)); }

void PutU64(std::vector<char> *out, uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    PutU8(out, static_cast<uint8_t>((value >> shift) & 0xFFU));
  }
}

void PutString(std::vector<char> *out, const std::string &value) {
  PutU32(out, static_cast<uint32_t>(value.size()));
  out->insert(out->end(), value.begin(), value.end());
}

auto ReadU32At(const char *in) -> uint32_t {
  uint32_t value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    value |= static_cast<uint32_t>(static_cast<uint8_t>(*in++)) << shift;
  }
  return value;
}

class BodyReader {
 public:
  explicit BodyReader(const std::vector<char> &body) : data_(body.data()), size_(body.size()) {}

  auto GetU8(uint8_t *value) -> bool {
    if (offset_ + 1 > size_) {
      return false;
    }
    *value = static_cast<uint8_t>(data_[offset_++]);
    return true;
  }

  auto GetU32(uint32_t *value) -> bool {
    char raw[4];
    if (!GetBytes(raw, sizeof(raw))) {
      return false;
    }
    *value = ReadU32At(raw);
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

  auto GetBytes(char *out, std::size_t length) -> bool {
    if (offset_ + length > size_) {
      return false;
    }
    std::memcpy(out, data_ + offset_, length);
    offset_ += length;
    return true;
  }

  auto GetString(std::string *value) -> bool {
    uint32_t length = 0;
    if (!GetU32(&length) || length > 4096) {
      return false;
    }
    value->assign(length, '\0');
    if (length != 0 && !GetBytes(value->data(), length)) {
      return false;
    }
    return true;
  }

  auto AtEnd() const -> bool { return offset_ == size_; }
  auto Remaining() const -> std::size_t { return size_ - offset_; }
  auto Consumed() const -> std::size_t { return offset_; }

 private:
  const char *data_;
  std::size_t size_;
  std::size_t offset_{0};
};

// ── socket 基础（POSIX-only）───────────────────────────────────────────────

void CloseSocket(int fd) {
  if (fd >= 0) {
    ::close(fd);
  }
}

auto SetSocketTimeoutMs(int fd, int recv_ms) -> bool {
  timeval timeout{};
  timeout.tv_sec = recv_ms / 1000;
  timeout.tv_usec = (recv_ms % 1000) * 1000;
  return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0;
}

auto SendAll(int fd, const char *data, std::size_t length) -> bool {
  std::size_t sent = 0;
  while (sent < length) {
    const ssize_t n = ::send(fd, data + sent, length - sent, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

auto RecvAll(int fd, char *data, std::size_t length) -> bool {
  std::size_t received = 0;
  while (received < length) {
    const ssize_t n = ::recv(fd, data + received, length - received, 0);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    received += static_cast<std::size_t>(n);
  }
  return true;
}

auto SendFrame(int fd, uint8_t type, const std::vector<char> &body) -> bool {
  std::vector<char> frame;
  frame.reserve(kFrameHeaderBytes + body.size());
  PutU32(&frame, kFrameMagic);
  PutU8(&frame, kFrameVersion);
  PutU8(&frame, type);
  PutU8(&frame, 0);
  PutU8(&frame, 0);
  PutU32(&frame, static_cast<uint32_t>(body.size()));
  frame.insert(frame.end(), body.begin(), body.end());
  return SendAll(fd, frame.data(), frame.size());
}

/** 只发帧头（用于坏 magic / 超长 body 等畸形帧）。 */
auto SendRawHeader(int fd, uint32_t magic, uint8_t version, uint8_t type, uint32_t body_length) -> bool {
  std::vector<char> header;
  PutU32(&header, magic);
  PutU8(&header, version);
  PutU8(&header, type);
  PutU8(&header, 0);
  PutU8(&header, 0);
  PutU32(&header, body_length);
  return SendAll(fd, header.data(), header.size());
}

auto RecvFrame(int fd, uint8_t *type, std::vector<char> *body) -> bool {
  char header[kFrameHeaderBytes];
  if (!RecvAll(fd, header, sizeof(header))) {
    return false;
  }
  if (ReadU32At(header) != kFrameMagic || static_cast<uint8_t>(header[4]) != kFrameVersion) {
    return false;
  }
  *type = static_cast<uint8_t>(header[5]);
  const auto body_length = static_cast<std::size_t>(ReadU32At(header + 8));
  if (body_length > 8U * 1024U * 1024U) {
    return false;
  }
  body->assign(body_length, 0);
  if (body_length != 0 && !RecvAll(fd, body->data(), body_length)) {
    return false;
  }
  return true;
}

auto ListenLoopback(int port) -> int {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  int reuse = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
      ::listen(fd, 8) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 50; port++) {
    const int fd = ListenLoopback(port);
    if (fd >= 0) {
      ::close(fd);
      return port;
    }
  }
  return -1;
}

auto ConnectTo(int port) -> int {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return -1;
  }
  SetSocketTimeoutMs(fd, 2000);
  return fd;
}

// ── 消息编解码（与 C6 wire 约定一致）──────────────────────────────────────

auto EncodeHelloRequest(uint32_t min_version, uint32_t max_version) -> std::vector<char> {
  std::vector<char> body;
  PutU32(&body, min_version);
  PutU32(&body, max_version);
  return body;
}

auto DecodeHelloReply(const std::vector<char> &body, ProtocolHelloReply *reply) -> bool {
  BodyReader reader{body};
  uint8_t ok = 0;
  uint32_t error_length = 0;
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

/** 按 declared_version 编码 SQL 请求：>=2 时体尾追加 u32（与生产 EncodeSqlRequest 同布局）。 */
auto EncodeSqlRequest(const SqlRequest &request, uint32_t declared_version) -> std::vector<char> {
  std::vector<char> body;
  PutU64(&body, request.request_id);
  PutU8(&body, request.allow_follower_read ? 1 : 0);
  PutU8(&body, request.request_read_index ? 1 : 0);
  PutU8(&body, request.request_txn_status ? 1 : 0);
  PutU8(&body, static_cast<uint8_t>(request.read_policy));
  PutU64(&body, request.min_apply_index);
  PutString(&body, request.client_id);
  PutString(&body, request.txn_id);
  PutString(&body, request.sql);
  if (declared_version >= kSqlRpcProtocolVersionV2) {
    PutU32(&body, declared_version);
  }
  return body;
}

auto DecodeSqlRequest(const std::vector<char> &body, SqlRequest *request, bool *has_version_field) -> bool {
  BodyReader reader{body};
  uint8_t allow_follower = 0;
  uint8_t request_read_index = 0;
  uint8_t request_txn_status = 0;
  uint8_t read_policy = 0;
  uint32_t sql_length = 0;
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
  if (read_policy > static_cast<uint8_t>(SqlReadPolicy::kFollowerReadIndex)) {
    return false;
  }
  request->read_policy = static_cast<SqlReadPolicy>(read_policy);
  request->client_id.assign(client_length, '\0');
  if (client_length != 0 && !reader.GetBytes(request->client_id.data(), client_length)) {
    return false;
  }
  if (!reader.GetU32(&txn_length) || txn_length > 4096) {
    return false;
  }
  request->txn_id.assign(txn_length, '\0');
  if (txn_length != 0 && !reader.GetBytes(request->txn_id.data(), txn_length)) {
    return false;
  }
  if (!reader.GetU32(&sql_length) || sql_length > 1024U * 1024U) {
    return false;
  }
  request->sql.assign(sql_length, '\0');
  if (sql_length != 0 && !reader.GetBytes(request->sql.data(), sql_length)) {
    return false;
  }
  *has_version_field = !reader.AtEnd();
  if (*has_version_field) {
    uint32_t version = 0;
    if (!reader.GetU32(&version)) {
      return false;
    }
    request->protocol_version = version;
  } else {
    request->protocol_version = kSqlRpcProtocolVersionV1;
  }
  return reader.AtEnd();
}

auto EncodeSqlReply(const SqlReply &reply) -> std::vector<char> {
  std::vector<char> body;
  PutI32(&body, reply.term);
  PutI32(&body, reply.leader_id);
  PutU8(&body, reply.success ? 1 : 0);
  PutU8(&body, reply.not_leader ? 1 : 0);
  PutU8(&body, reply.not_ready ? 1 : 0);
  PutU8(&body, reply.stale ? 1 : 0);
  PutI32(&body, reply.txn_status);
  PutU64(&body, reply.read_index);
  PutU64(&body, reply.applied_index);
  PutString(&body, reply.txn_id);
  PutString(&body, reply.output);
  PutString(&body, reply.error);
  if (reply.protocol_version >= kSqlRpcProtocolVersionV2) {
    PutU32(&body, reply.protocol_version);
  }
  return body;
}

auto DecodeSqlReply(const std::vector<char> &body, SqlReply *reply, bool *has_version_field) -> bool {
  BodyReader reader{body};
  uint8_t success = 0;
  uint8_t not_leader = 0;
  uint8_t not_ready = 0;
  uint8_t stale = 0;
  uint32_t output_length = 0;
  uint32_t error_length = 0;
  uint32_t txn_length = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetI32(&reply->leader_id) || !reader.GetU8(&success) ||
      !reader.GetU8(&not_leader) || !reader.GetU8(&not_ready) || !reader.GetU8(&stale) ||
      !reader.GetI32(&reply->txn_status) || !reader.GetU64(&reply->read_index) ||
      !reader.GetU64(&reply->applied_index) || !reader.GetU32(&txn_length) || txn_length > 4096) {
    return false;
  }
  reply->success = success != 0;
  reply->not_leader = not_leader != 0;
  reply->not_ready = not_ready != 0;
  reply->stale = stale != 0;
  reply->txn_id.assign(txn_length, '\0');
  if (txn_length != 0 && !reader.GetBytes(reply->txn_id.data(), txn_length)) {
    return false;
  }
  if (!reader.GetU32(&output_length) || output_length > 1024U * 1024U) {
    return false;
  }
  reply->output.assign(output_length, '\0');
  if (output_length != 0 && !reader.GetBytes(reply->output.data(), output_length)) {
    return false;
  }
  if (!reader.GetU32(&error_length) || error_length > 1024U * 1024U) {
    return false;
  }
  reply->error.assign(error_length, '\0');
  if (error_length != 0 && !reader.GetBytes(reply->error.data(), error_length)) {
    return false;
  }
  *has_version_field = !reader.AtEnd();
  if (*has_version_field) {
    uint32_t version = 0;
    if (!reader.GetU32(&version)) {
      return false;
    }
    reply->protocol_version = version;
  } else {
    reply->protocol_version = kSqlRpcProtocolVersionV1;
  }
  return reader.AtEnd();
}

// ── 假 server：模拟"老 server" / "只支持 v1 的新 server" ──────────────────────

/**
 * 老 server（C6 之前的代码）模拟器：
 *   - 收到任何帧先看类型；kProtocolHello 属于未知类型 → 立刻关连接（旧实现行为）；
 *   - 只认识 kSqlQuery，且严格按 legacy 布局解码（体尾多 4 字节就解码失败 = 旧实现行为）；
 *   - 回 legacy SqlReply（不带 protocol_version 尾字段）。
 * 用于验证"新 client 遇到老 server 时回退 v1"。
 */
class FakeLegacyServer {
 public:
  explicit FakeLegacyServer(int port) : port_(port) {}
  ~FakeLegacyServer() { Stop(); }

  FakeLegacyServer(const FakeLegacyServer &) = delete;
  auto operator=(const FakeLegacyServer &) -> FakeLegacyServer & = delete;

  auto Start() -> bool {
    listener_ = ListenLoopback(port_);
    if (listener_ < 0) {
      return false;
    }
    thread_ = std::thread([this] { Loop(); });
    return true;
  }

  void Stop() {
    stop_.store(true);
    if (thread_.joinable()) {
      thread_.join();
    }
    CloseSocket(listener_);
    listener_ = -1;
  }

  auto HelloCount() const -> int { return hello_count_.load(); }
  auto LegacySqlCount() const -> int { return legacy_sql_count_.load(); }
  auto SqlWithVersionTailCount() const -> int { return sql_with_version_tail_.load(); }

 private:
  void Loop() {
    while (!stop_.load()) {
      pollfd poller{listener_, POLLIN, 0};
      if (::poll(&poller, 1, 50) <= 0) {
        continue;
      }
      const int connection = ::accept(listener_, nullptr, nullptr);
      if (connection < 0) {
        continue;
      }
      SetSocketTimeoutMs(connection, 2000);
      ServeConnection(connection);
      CloseSocket(connection);
    }
  }

  void ServeConnection(int connection) {
    while (!stop_.load()) {
      uint8_t type = 0;
      std::vector<char> body;
      if (!RecvFrame(connection, &type, &body)) {
        return;
      }
      if (type == kMsgProtocolHello) {
        // 旧 server 的 Handle：未知 MsgType → 关连接（新 client 据此回退 v1）。
        hello_count_.fetch_add(1);
        return;
      }
      if (type != kMsgSqlQuery) {
        return;
      }
      SqlRequest request;
      bool has_version_field = false;
      if (!DecodeSqlRequest(body, &request, &has_version_field)) {
        return;  // 旧解码器严格 AtEnd；带版本尾字段会失败
      }
      (void)request;
      if (has_version_field) {
        // 旧 server 的 DecodeSqlRequest 以 reader.AtEnd() 收尾：多 4 字节 → 解码失败 → 关连接。
        sql_with_version_tail_.fetch_add(1);
        return;
      }
      legacy_sql_count_.fetch_add(1);
      SqlReply reply;
      reply.success = true;
      reply.term = 1;
      reply.output = "legacy-ok";
      reply.protocol_version = kSqlRpcProtocolVersionV1;  // legacy 编码：不写尾字段
      if (!SendFrame(connection, kMsgSqlQueryReply, EncodeSqlReply(reply))) {
        return;
      }
    }
  }

  int port_{0};
  int listener_{-1};
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<int> hello_count_{0};
  std::atomic<int> legacy_sql_count_{0};
  std::atomic<int> sql_with_version_tail_{0};
};

/**
 * "只支持 v1 的新 server"模拟器：认识 kProtocolHello 但只支持 [1,1]，回 agreed=1；
 * 之后 SQL 必须走 legacy 编码（体尾无版本字段）。用于验证 client 服从"server 返回 min"。
 */
class FakeV1OnlyServer {
 public:
  explicit FakeV1OnlyServer(int port) : port_(port) {}
  ~FakeV1OnlyServer() { Stop(); }

  FakeV1OnlyServer(const FakeV1OnlyServer &) = delete;
  auto operator=(const FakeV1OnlyServer &) -> FakeV1OnlyServer & = delete;

  auto Start() -> bool {
    listener_ = ListenLoopback(port_);
    if (listener_ < 0) {
      return false;
    }
    thread_ = std::thread([this] { Loop(); });
    return true;
  }

  void Stop() {
    stop_.store(true);
    if (thread_.joinable()) {
      thread_.join();
    }
    CloseSocket(listener_);
    listener_ = -1;
  }

  auto HelloCount() const -> int { return hello_count_.load(); }
  auto LegacySqlCount() const -> int { return legacy_sql_count_.load(); }
  auto SqlWithVersionTailCount() const -> int { return sql_with_version_tail_.load(); }
  auto LastClientMin() const -> uint32_t { return last_client_min_.load(); }
  auto LastClientMax() const -> uint32_t { return last_client_max_.load(); }

 private:
  void Loop() {
    while (!stop_.load()) {
      pollfd poller{listener_, POLLIN, 0};
      if (::poll(&poller, 1, 50) <= 0) {
        continue;
      }
      const int connection = ::accept(listener_, nullptr, nullptr);
      if (connection < 0) {
        continue;
      }
      SetSocketTimeoutMs(connection, 2000);
      ServeConnection(connection);
      CloseSocket(connection);
    }
  }

  void ServeConnection(int connection) {
    // 第一步：hello。
    {
      uint8_t type = 0;
      std::vector<char> body;
      if (!RecvFrame(connection, &type, &body) || type != kMsgProtocolHello) {
        return;
      }
      BodyReader reader{body};
      ProtocolHelloRequest hello;
      if (!reader.GetU32(&hello.min_version) || !reader.GetU32(&hello.max_version) || !reader.AtEnd()) {
        return;
      }
      hello_count_.fetch_add(1);
      last_client_min_.store(hello.min_version);
      last_client_max_.store(hello.max_version);
      ProtocolHelloReply reply;
      reply.ok = true;
      reply.server_min_version = kSqlRpcProtocolVersionV1;
      reply.server_max_version = kSqlRpcProtocolVersionV1;
      reply.agreed_version = kSqlRpcProtocolVersionV1;  // 双方上界取小 → v1
      std::vector<char> reply_body;
      PutU8(&reply_body, reply.ok ? 1 : 0);
      PutU32(&reply_body, reply.agreed_version);
      PutU32(&reply_body, reply.server_min_version);
      PutU32(&reply_body, reply.server_max_version);
      PutU32(&reply_body, 0);
      if (!SendFrame(connection, kMsgProtocolReply, reply_body)) {
        return;
      }
    }
    // 第二步及以后：legacy SQL（client 已降级 v1，不能带尾字段）。
    while (!stop_.load()) {
      uint8_t type = 0;
      std::vector<char> body;
      if (!RecvFrame(connection, &type, &body)) {
        return;
      }
      if (type != kMsgSqlQuery) {
        return;
      }
      SqlRequest request;
      bool has_version_field = false;
      if (!DecodeSqlRequest(body, &request, &has_version_field)) {
        return;
      }
      if (has_version_field) {
        sql_with_version_tail_.fetch_add(1);
        return;  // v1 只接受 legacy 布局
      }
      legacy_sql_count_.fetch_add(1);
      SqlReply reply;
      reply.success = true;
      reply.term = 1;
      reply.output = "v1-ok";
      reply.protocol_version = kSqlRpcProtocolVersionV1;
      if (!SendFrame(connection, kMsgSqlQueryReply, EncodeSqlReply(reply))) {
        return;
      }
    }
  }

  int port_{0};
  int listener_{-1};
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<int> hello_count_{0};
  std::atomic<int> legacy_sql_count_{0};
  std::atomic<int> sql_with_version_tail_{0};
  std::atomic<uint32_t> last_client_min_{0};
  std::atomic<uint32_t> last_client_max_{0};
};

// ── 测试夹具：真 server（只起 TCP 服务，SQL handler 回显）+ 常用请求 ─────────

auto MakeSqlRequest(const std::string &sql) -> SqlRequest {
  SqlRequest request;
  request.request_id = 1;
  request.allow_follower_read = true;  // 只测 wire/版本协商，不依赖 leader
  request.sql = sql;
  return request;
}

auto MakeFollowerEnv(int port, std::string *error) -> std::unique_ptr<replica::test::ReplicaTestEnv> {
  auto env = std::make_unique<replica::test::ReplicaTestEnv>(0, port);
  env->WithStartRaft(false);
  env->WithSqlHandler([](const SqlRequest &request) -> SqlReply {
    SqlReply reply;
    reply.success = true;
    reply.term = 7;
    reply.output = "echo:" + request.sql;
    return reply;
  });
  if (!env->Build()) {
    *error = env->Error();
    return nullptr;
  }
  return env;
}

}  // namespace

//===----------------------------------------------------------------------===//
// 1) 新 client ↔ 新 server：hello 协商 v2（server 返回 min）+ SQL 走 v2 编码
//===----------------------------------------------------------------------===//

TEST(SqlRpcVersionTest, NewClientNewServerNegotiatesMinVersionAndServesSqlV2) {
  const int port = PickFreePort(36300);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  // 1.1 raw hello：client 声明 [1,9]，server 区间 [1,2] → "server 返回 min(9,2)=2"。
  const int raw = ConnectTo(port);
  ASSERT_GE(raw, 0);
  ASSERT_TRUE(SendFrame(raw, kMsgProtocolHello, EncodeHelloRequest(1, 9)));
  uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  ProtocolHelloReply hello_reply;
  ASSERT_TRUE(DecodeHelloReply(body, &hello_reply)) << "kProtocolReply body 解码失败";
  EXPECT_TRUE(hello_reply.ok) << hello_reply.error;
  EXPECT_EQ(hello_reply.agreed_version, kSqlRpcProtocolVersionV2) << "server 必须返回 min(client_max, server_max)";
  EXPECT_EQ(hello_reply.server_min_version, kSqlRpcProtocolVersionMin);
  EXPECT_EQ(hello_reply.server_max_version, kSqlRpcProtocolVersionMax);

  // 1.2 同一连接发送 v2 SQL 请求（尾部 protocol_version=2）→ 应答也必须是 v2 布局。
  ASSERT_TRUE(SendFrame(raw, kMsgSqlQuery, EncodeSqlRequest(MakeSqlRequest("SELECT 1;"), 2)));
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  SqlReply raw_reply;
  bool has_version_field = false;
  ASSERT_TRUE(DecodeSqlReply(body, &raw_reply, &has_version_field)) << "v2 SqlReply 解码失败";
  EXPECT_TRUE(has_version_field) << "协商 v2 后 SqlReply 必须带 protocol_version 尾字段";
  EXPECT_EQ(raw_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_TRUE(raw_reply.success);
  EXPECT_EQ(raw_reply.output, "echo:SELECT 1;");
  CloseSocket(raw);

  // 1.3 真实 TcpTransport client：自动协商 v2 并完成 SQL。
  TcpTransport client{std::vector<int>{port}};
  SqlReply reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT 2;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT 2;");
  EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV2) << "新↔新应协商到 v2";

  server.Shutdown();
}

//===----------------------------------------------------------------------===//
// 2) 新 client ↔ 老 server（模拟）：老 server 关连接 → client 回退 v1
//===----------------------------------------------------------------------===//

TEST(SqlRpcVersionTest, NewClientFallsBackToV1WhenOldServerRejectsHello) {
  const int port = PickFreePort(36360);
  ASSERT_GT(port, 0);
  FakeLegacyServer old_server{port};
  ASSERT_TRUE(old_server.Start());

  TcpTransport client{std::vector<int>{port}};
  SqlReply reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT legacy;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "legacy-ok");
  EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV1) << "老 server 路径必须回退 legacy v1";
  EXPECT_GE(old_server.HelloCount(), 1) << "client 必须先尝试 hello（老 server 不认识才回退）";
  EXPECT_EQ(old_server.LegacySqlCount(), 1) << "回退后 SQL 必须走 legacy 布局";
  EXPECT_EQ(old_server.SqlWithVersionTailCount(), 0) << "回退 v1 的请求体不能带 protocol_version 尾字段";

  // 回退结果按连接缓存：第二次 SQL 不应再发 hello，也不会重复试探。
  SqlReply second;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT legacy2;"), &second)) << second.error;
  EXPECT_TRUE(second.success);
  EXPECT_EQ(second.output, "legacy-ok");
  EXPECT_EQ(old_server.HelloCount(), 1) << "同一连接只协商一次";
  EXPECT_EQ(old_server.LegacySqlCount(), 2);
}

//===----------------------------------------------------------------------===//
// 3) 新 client ↔ 只支持 v1 的新 server：服从"server 返回 min=1"（不是静默错位）
//===----------------------------------------------------------------------===//

TEST(SqlRpcVersionTest, NewClientHonorsNegotiatedV1FromV1OnlyServer) {
  const int port = PickFreePort(36420);
  ASSERT_GT(port, 0);
  FakeV1OnlyServer v1_server{port};
  ASSERT_TRUE(v1_server.Start());

  TcpTransport client{std::vector<int>{port}};
  SqlReply reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT v1;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "v1-ok");
  EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV1);
  EXPECT_EQ(v1_server.HelloCount(), 1);
  EXPECT_EQ(v1_server.LastClientMin(), kSqlRpcProtocolVersionMin) << "client 必须声明支持区间下界";
  EXPECT_EQ(v1_server.LastClientMax(), kSqlRpcProtocolVersionMax) << "client 必须声明支持区间上界";
  EXPECT_EQ(v1_server.LegacySqlCount(), 1) << "协商 v1 后请求必须用 legacy 布局";
  EXPECT_EQ(v1_server.SqlWithVersionTailCount(), 0);
}

//===----------------------------------------------------------------------===//
// 4) 老 client ↔ 新 server：无 hello 连接按 legacy v1 处理，缺失版本=1
//===----------------------------------------------------------------------===//

TEST(SqlRpcVersionTest, OldClientLegacySqlStillWorksAgainstNewServer) {
  const int port = PickFreePort(36480);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  const int raw = ConnectTo(port);
  ASSERT_GE(raw, 0);
  // 老 client：不发 hello，请求体是 legacy 布局（没有 protocol_version 尾字段）。
  ASSERT_TRUE(SendFrame(raw, kMsgSqlQuery, EncodeSqlRequest(MakeSqlRequest("SELECT old;"), 1)));
  uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  SqlReply reply;
  bool has_version_field = false;
  ASSERT_TRUE(DecodeSqlReply(body, &reply, &has_version_field)) << "legacy 应答必须能被旧解码器读通（读完=body 尾）";
  EXPECT_FALSE(has_version_field) << "老 client 的应答不能多出尾字段，否则旧解码器 AtEnd 失败";
  EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV1);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT old;");

  // 同一连接继续 legacy 请求：会话版本保持 v1，不错位。
  ASSERT_TRUE(SendFrame(raw, kMsgSqlQuery, EncodeSqlRequest(MakeSqlRequest("SELECT old2;"), 1)));
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  ASSERT_TRUE(DecodeSqlReply(body, &reply, &has_version_field));
  EXPECT_FALSE(has_version_field);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT old2;");
  CloseSocket(raw);

  server.Shutdown();
}

//===----------------------------------------------------------------------===//
// 5) 未知版本：hello 无交集 / 请求声明未知版本 / 未协商就声明 v2 → 明确错误
//===----------------------------------------------------------------------===//

TEST(SqlRpcVersionTest, UnknownProtocolVersionRangeRejectedExplicitly) {
  const int port = PickFreePort(36540);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  // 5.1 client 只支持 [5,9]，server 只支持 [1,2]：无交集 → ok=0 + 明确 error，然后关连接。
  const int raw = ConnectTo(port);
  ASSERT_GE(raw, 0);
  ASSERT_TRUE(SendFrame(raw, kMsgProtocolHello, EncodeHelloRequest(5, 9)));
  uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  ProtocolHelloReply reply;
  ASSERT_TRUE(DecodeHelloReply(body, &reply));
  EXPECT_FALSE(reply.ok) << "无交集版本区间必须明确拒绝";
  EXPECT_EQ(reply.agreed_version, 0U);
  EXPECT_NE(reply.error.find("overlapping"), std::string::npos) << reply.error;
  EXPECT_EQ(reply.server_min_version, kSqlRpcProtocolVersionMin);
  EXPECT_EQ(reply.server_max_version, kSqlRpcProtocolVersionMax);
  // 明确错误送达后 server 关连接：如果它还接受后续 SQL 才叫"静默降级"，这里必须是 EOF。
  EXPECT_FALSE(RecvFrame(raw, &type, &body)) << "版本不匹配后连接必须关闭，不能继续用未知版本语义";
  CloseSocket(raw);

  // 5.2 非法区间（min > max / min < 1）：同样明确拒绝，不静默修正。
  const int raw2 = ConnectTo(port);
  ASSERT_GE(raw2, 0);
  ASSERT_TRUE(SendFrame(raw2, kMsgProtocolHello, EncodeHelloRequest(2, 1)));
  ASSERT_TRUE(RecvFrame(raw2, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  ASSERT_TRUE(DecodeHelloReply(body, &reply));
  EXPECT_FALSE(reply.ok);
  EXPECT_FALSE(reply.error.empty());
  CloseSocket(raw2);

  server.Shutdown();
}

TEST(SqlRpcVersionTest, UnsupportedRequestVersionReturnsExplicitErrorNotMisparse) {
  const int port = PickFreePort(36600);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  // 6.1 协商 v2 后，请求却声明 v99：必须回明确错误（不是按 v2 语义静默执行）。
  const int raw = ConnectTo(port);
  ASSERT_GE(raw, 0);
  ASSERT_TRUE(SendFrame(raw, kMsgProtocolHello, EncodeHelloRequest(1, 9)));
  uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  ProtocolHelloReply hello_reply;
  ASSERT_TRUE(DecodeHelloReply(body, &hello_reply));
  ASSERT_TRUE(hello_reply.ok);
  ASSERT_TRUE(SendFrame(raw, kMsgSqlQuery, EncodeSqlRequest(MakeSqlRequest("SELECT bad-version;"), 99)));
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  SqlReply bad_reply;
  bool has_version_field = false;
  ASSERT_TRUE(DecodeSqlReply(body, &bad_reply, &has_version_field)) << "错误应答本身必须仍是合法可解码帧";
  EXPECT_TRUE(has_version_field) << "协商 v2 的错误应答保持 v2 布局（帧对齐，不错位）";
  EXPECT_FALSE(bad_reply.success);
  EXPECT_NE(bad_reply.error.find("99"), std::string::npos) << bad_reply.error;
  EXPECT_NE(bad_reply.error.find("mismatch"), std::string::npos) << bad_reply.error;
  CloseSocket(raw);

  // 6.2 不发 hello 就直接声明 v2：明确错误（未协商不允许用 v2），且回 legacy 布局。
  const int raw2 = ConnectTo(port);
  ASSERT_GE(raw2, 0);
  ASSERT_TRUE(SendFrame(raw2, kMsgSqlQuery, EncodeSqlRequest(MakeSqlRequest("SELECT no-hello;"), 2)));
  ASSERT_TRUE(RecvFrame(raw2, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  ASSERT_TRUE(DecodeSqlReply(body, &bad_reply, &has_version_field));
  EXPECT_FALSE(has_version_field) << "未协商连接的错误应答按 legacy 布局编码";
  EXPECT_FALSE(bad_reply.success);
  EXPECT_NE(bad_reply.error.find("negotiate"), std::string::npos) << bad_reply.error;
  CloseSocket(raw2);

  server.Shutdown();
}

//===----------------------------------------------------------------------===//
// 6) 畸形帧：畸形 hello / 畸形 SQL body 回明确错误；坏 magic / 超长 body 直接关连接
//===----------------------------------------------------------------------===//

TEST(SqlRpcVersionTest, MalformedHelloGetsExplicitError) {
  const int port = PickFreePort(36660);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  const int raw = ConnectTo(port);
  ASSERT_GE(raw, 0);
  // hello body 只给 3 字节（正常是 8 字节）：必须明确拒绝，不能当作某个版本"猜"。
  std::vector<char> truncated{1, 2, 3};
  ASSERT_TRUE(SendFrame(raw, kMsgProtocolHello, truncated));
  uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrame(raw, &type, &body)) << "畸形 hello 必须收到明确错误应答，而不是静默断开";
  ASSERT_EQ(type, kMsgProtocolReply);
  ProtocolHelloReply reply;
  ASSERT_TRUE(DecodeHelloReply(body, &reply));
  EXPECT_FALSE(reply.ok);
  EXPECT_FALSE(reply.error.empty());
  EXPECT_NE(reply.error.find("malformed"), std::string::npos) << reply.error;
  EXPECT_FALSE(RecvFrame(raw, &type, &body)) << "畸形 hello 后必须关连接";
  CloseSocket(raw);

  server.Shutdown();
}

TEST(SqlRpcVersionTest, MalformedSqlBodyGetsExplicitError) {
  const int port = PickFreePort(36720);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  const int raw = ConnectTo(port);
  ASSERT_GE(raw, 0);
  ASSERT_TRUE(SendFrame(raw, kMsgProtocolHello, EncodeHelloRequest(1, 2)));
  uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrame(raw, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  ProtocolHelloReply hello_reply;
  ASSERT_TRUE(DecodeHelloReply(body, &hello_reply));
  ASSERT_TRUE(hello_reply.ok);
  // 畸形 SQL body：截断到 3 字节。
  ASSERT_TRUE(SendFrame(raw, kMsgSqlQuery, std::vector<char>{9, 9, 9}));
  ASSERT_TRUE(RecvFrame(raw, &type, &body)) << "畸形 SQL 请求必须收到明确错误应答";
  ASSERT_EQ(type, kMsgSqlQueryReply);
  SqlReply reply;
  bool has_version_field = false;
  ASSERT_TRUE(DecodeSqlReply(body, &reply, &has_version_field));
  EXPECT_FALSE(reply.success);
  EXPECT_NE(reply.error.find("malformed"), std::string::npos) << reply.error;
  EXPECT_FALSE(RecvFrame(raw, &type, &body)) << "畸形 SQL 请求后必须关连接（帧边界不可信）";
  CloseSocket(raw);

  server.Shutdown();
}

TEST(SqlRpcVersionTest, BadMagicOrOversizedFrameClosesConnectionWithoutParsing) {
  const int port = PickFreePort(36780);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  // 6.1 坏 magic：server 不能尝试解析后续字节，直接关连接（无任何应答）。
  const int raw = ConnectTo(port);
  ASSERT_GE(raw, 0);
  ASSERT_TRUE(SendRawHeader(raw, 0xDEADBEEF, kFrameVersion, kMsgProtocolHello, 8));
  uint8_t type = 0;
  std::vector<char> body;
  EXPECT_FALSE(RecvFrame(raw, &type, &body)) << "坏 magic 必须直接断开（不应返回一帧）";
  CloseSocket(raw);

  // 6.2 声明 body 长度超过 8 MiB 上限：server 在分配内存之前就拒绝并关连接。
  const int raw2 = ConnectTo(port);
  ASSERT_GE(raw2, 0);
  ASSERT_TRUE(SendRawHeader(raw2, kFrameMagic, kFrameVersion, kMsgProtocolHello, 8U * 1024U * 1024U + 1U));
  EXPECT_FALSE(RecvFrame(raw2, &type, &body)) << "超长 body 必须直接断开（防止 OOM）";
  CloseSocket(raw2);

  // 6.3 帧头版本不是 3（既有 wire 版本）：同样快速失败。
  const int raw3 = ConnectTo(port);
  ASSERT_GE(raw3, 0);
  ASSERT_TRUE(SendRawHeader(raw3, kFrameMagic, 2, kMsgProtocolHello, 8));
  EXPECT_FALSE(RecvFrame(raw3, &type, &body)) << "帧头版本不匹配必须直接断开";
  CloseSocket(raw3);

  server.Shutdown();
}

//===----------------------------------------------------------------------===//
// 7) 协商后 SQL 功能不受影响：多次往返 + 不同 SQL 内容（防止版本尾字段吃掉最后 4 字节）
//===----------------------------------------------------------------------===//

TEST(SqlRpcVersionTest, NegotiatedV2KeepsRepeatedSqlRoundTripsAligned) {
  const int port = PickFreePort(36840);
  ASSERT_GT(port, 0);
  std::string error;
  auto env = MakeFollowerEnv(port, &error);
  ASSERT_TRUE(env != nullptr) << error;
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  TcpTransport client{std::vector<int>{port}};
  for (int i = 0; i < 5; i++) {
    const std::string sql = "SELECT " + std::to_string(i) + ";";
    SqlReply reply;
    ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest(sql), &reply)) << "第 " << i << " 次 SQL RPC 失败: " << reply.error;
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(reply.output, "echo:" + sql) << "协商 v2 后应答内容错位（尾部版本字段被当成内容）";
    EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV2);
  }

  server.Shutdown();
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
