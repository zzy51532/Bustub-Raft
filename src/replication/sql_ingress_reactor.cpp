//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_reactor.cpp
//
// Identification: src/replication/sql_ingress_reactor.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// Phase 2B：SqlIngressServer 的 epoll reactor 线程与 SQL 客户端协议状态机。
//
// 本 TU 只包含 Linux epoll 实现（非 Linux 平台编译为空 TU）：
//   - 流式有界组帧（12 字节帧头 → 校验 magic/version/body≤8 MiB → 按声明长度读 body）；
//   - 连接级状态机（认证 → hello 版本协商 → 至多一个在途 SQL 帧 → 写回应答 → 回到读帧）；
//   - 与 ServeConnection 逐字一致的版本判定/错误文案/v1/v2 编解码；
//   - worker 完成回投（eventfd 唤醒 + token 查表）与迟到结果丢弃；
//   - 读/写截止时间、连接数背压、Stop 时关闭全部连接并 join worker 池。
//
// 线程与所有权契约见 sql_ingress_server.h；共享类型声明见 sql_ingress_internal.h。
//
//===----------------------------------------------------------------------===//

#include "sql_ingress_internal.h"

#if defined(__linux__)

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <unordered_map>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "wire_codec_internal.h"

namespace bustub::replication {
namespace {

using sql_ingress_internal::Completion;
using sql_ingress_internal::CompletionMailbox;
using sql_ingress_internal::Connection;
using sql_ingress_internal::ConnState;
using sql_ingress_internal::EpollContext;
using sql_ingress_internal::HandlerTaskStats;

enum class WaitResult : std::uint8_t {
  kReady,
  kInterrupted,
  kFailed,
};

// ── 帧常量：必须与 wire_codec.cpp 的 kMagic / kProtocolVersion / kMaxBodyBytes 逐字节一致 ──
constexpr std::uint32_t kFrameMagic = 0x314C5242U;  // 小端 'B' 'R' 'L' '1'
constexpr std::uint8_t kFrameProtocolVersion = 3;
constexpr std::size_t kFrameHeaderBytes = 12;
constexpr std::size_t kMaxFrameBodyBytes = 8U * 1024U * 1024U;
constexpr std::size_t kMaxEpollEvents = 128;

auto Milliseconds(int ms) -> std::chrono::steady_clock::duration { return std::chrono::milliseconds(ms); }

auto ReadU32LE(const char *data) -> std::uint32_t {
  std::uint32_t value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(*data++)) << shift;
  }
  return value;
}

/** 与 wire_codec.cpp WriteFrame 相同的 12 字节帧头 + body；reserved 恒 0。 */
auto BuildFrame(tcp_internal::MsgType type, const tcp_internal::ByteWriter &body) -> std::string {
  tcp_internal::ByteWriter frame;
  frame.PutU32(kFrameMagic);
  frame.PutU8(kFrameProtocolVersion);
  frame.PutU8(static_cast<std::uint8_t>(type));
  frame.PutU16(0);
  frame.PutU32(static_cast<std::uint32_t>(body.Size()));
  frame.PutBytes(body.Data().data(), body.Size());
  return std::string(frame.Data().data(), frame.Size());
}

/** 与主监听路径相同的错误应答构造：success=false + error，其余默认，按其版本编码。 */
auto BuildSqlErrorFrame(const std::string &error, std::uint32_t encode_version) -> std::string {
  SqlReply reply;
  reply.success = false;
  reply.error = error;
  reply.protocol_version = encode_version;
  tcp_internal::ByteWriter body;
  tcp_internal::EncodeSqlReply(reply, &body);
  return BuildFrame(tcp_internal::MsgType::kSqlQueryReply, body);
}

/** 编码 handler 应答；超过单帧 8 MiB body 上限时替换为固定错误应答（保持协议合法）。 */
auto BuildHandlerReplyFrame(const SqlReply &reply) -> std::string {
  tcp_internal::ByteWriter body;
  tcp_internal::EncodeSqlReply(reply, &body);
  if (body.Size() <= kMaxFrameBodyBytes) {
    return BuildFrame(tcp_internal::MsgType::kSqlQueryReply, body);
  }
  return BuildSqlErrorFrame("sql reply too large\n", reply.protocol_version);
}

/** 连接数背压帧：与主监听 ServeLoop 的 kBusy 一致（body = {u8 1}）。 */
auto BuildBusyFrame() -> std::string {
  tcp_internal::ByteWriter body;
  body.PutU8(1);
  return BuildFrame(tcp_internal::MsgType::kBusy, body);
}

void DrainWakeFd(int wake_fd) {
  std::uint64_t value = 0;
  for (;;) {
    const ssize_t n = ::read(wake_fd, &value, sizeof(value));
    if (n > 0) {
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return;  // EAGAIN：所有 Stop/完成唤醒都已排空
  }
}

void FlushOutput(EpollContext &ctx, std::uint64_t token);
void HandleReadable(EpollContext &ctx, std::uint64_t token);
void SubmitSql(EpollContext &ctx, std::uint64_t token, std::uint32_t encode_version, SqlRequest request);
void HandleAuthFrame(EpollContext &ctx, std::uint64_t token, std::uint8_t raw_type, const std::vector<char> &body);
void HandleAuthenticatedFrame(EpollContext &ctx, std::uint64_t token, std::uint8_t raw_type, std::vector<char> &body);

auto UpdateInterest(EpollContext &ctx, Connection &connection, std::uint32_t events) -> bool {
  if (connection.registered_events == events) {
    return true;
  }
  epoll_event event{};
  event.events = events;
  event.data.u64 = connection.token;
  int rc = 0;
  do {
    rc = ::epoll_ctl(ctx.epoll_fd, EPOLL_CTL_MOD, connection.fd, &event);
  } while (rc != 0 && errno == EINTR);
  if (rc != 0) {
    return false;
  }
  connection.registered_events = events;
  return true;
}

void CloseConnection(EpollContext &ctx, std::uint64_t token) {
  // 擦除即析构 Connection → close(fd)；批内已拷贝的旧事件仍带该 token，查表落空后被忽略，
  // 即使 fd 号马上被新连接复用也不会串连接。
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  ctx.connections.erase(it);
  ctx.impl->active_connections.fetch_sub(1, std::memory_order_relaxed);
}

/** 仅由 worker 执行：handler 的异常不能杀死 worker；结果经 mailbox + eventfd 交还 reactor。 */
void RunSqlHandler(SqlIngressServer::SqlHandler handler, std::uint64_t token,
                   std::shared_ptr<CompletionMailbox> mailbox, int wake_fd, std::shared_ptr<HandlerTaskStats> stats,
                   SqlRequest request) {
  stats->queued.fetch_sub(1, std::memory_order_relaxed);
  stats->running.fetch_add(1, std::memory_order_relaxed);
  SqlReply reply;
  try {
    reply = handler(request);
  } catch (...) {
    reply = SqlReply{};
    reply.success = false;
    reply.error = "sql ingress handler error\n";
  }
  stats->running.fetch_sub(1, std::memory_order_relaxed);
  mailbox->Post(token, std::move(reply));
  WakeSqlIngressEventFd(wake_fd);
}

/** 应答入队：切换到 kWritingReply、设固定写预算并立即尝试非阻塞 flush。 */
void QueueReply(EpollContext &ctx, std::uint64_t token, std::string frame, bool close_after) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  connection.output = std::move(frame);
  connection.output_offset = 0;
  connection.close_after_write = close_after;
  connection.state = ConnState::kWritingReply;
  connection.deadline = std::chrono::steady_clock::now() + Milliseconds(ctx.impl->options.write_timeout_ms);
  std::vector<char>{}.swap(connection.input);
  connection.expected_frame_bytes = 0;
  if (!UpdateInterest(ctx, connection, EPOLLOUT)) {
    CloseConnection(ctx, token);
    return;
  }
  FlushOutput(ctx, token);
}

/**
 * 写应答直到 EAGAIN/全部写完。
 *
 * 不在本函数里递归调用 HandleReadable：写完只把兴趣切回 EPOLLIN 并设置下一帧读预算；
 * 内核里已到达的后续帧由 LT epoll 立刻再次唤醒（若本函数是被 HandleReadable 的同步
 * flush 调用的，则 HandleReadable 的循环看到 kReading 会继续读），避免深层流水线递归。
 */
void FlushOutput(EpollContext &ctx, std::uint64_t token) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  while (connection.output_offset < connection.output.size()) {
    const ssize_t written = ::send(connection.fd, connection.output.data() + connection.output_offset,
                                   connection.output.size() - connection.output_offset, MSG_NOSIGNAL);
    if (written > 0) {
      connection.output_offset += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!UpdateInterest(ctx, connection, EPOLLOUT)) {
        CloseConnection(ctx, token);
      }
      return;
    }
    // EPIPE/ECONNRESET（对端已走）或其它 send 错误：直接丢弃连接并关 fd。
    CloseConnection(ctx, token);
    return;
  }
  if (connection.close_after_write) {
    CloseConnection(ctx, token);
    return;
  }
  connection.output.clear();
  connection.output_offset = 0;
  connection.close_after_write = false;
  connection.state = ConnState::kReading;
  connection.expected_frame_bytes = 0;
  connection.deadline = std::chrono::steady_clock::now() + Milliseconds(ctx.impl->options.read_timeout_ms);
  if (!UpdateInterest(ctx, connection, EPOLLIN)) {
    CloseConnection(ctx, token);
  }
}

/** handler 在途时对端可读：只看一眼。EOF/RST → 立刻清理；流水线数据 → 暂停读事件到应答写完。 */
void CheckPeerWhileWaiting(EpollContext &ctx, std::uint64_t token) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  char byte = 0;
  const ssize_t peeked = ::recv(connection.fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  if (peeked > 0) {
    // 客户端提前流水线了下一帧：字节留在内核，等本帧应答写完再读（顺序 + 有界内存）。
    if (!UpdateInterest(ctx, connection, 0)) {
      CloseConnection(ctx, token);
    }
    return;
  }
  if (peeked == 0) {
    // 读侧 EOF：对端已关闭；正在跑/排队的 handler 结果之后按 token 找不到连接而被忽略。
    CloseConnection(ctx, token);
    return;
  }
  if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
    return;
  }
  CloseConnection(ctx, token);
}

void DeliverCompletion(EpollContext &ctx, Completion completion) {
  const auto it = ctx.connections.find(completion.token);
  if (it == ctx.connections.end() || it->second->state != ConnState::kWaitingHandler) {
    return;  // 连接已关闭/超时/状态已变：迟到结果按 token 丢弃
  }
  SqlReply reply = std::move(completion.reply);
  reply.protocol_version = it->second->reply_version;  // 与 ServeConnection 一致：按连接版本编码
  // 先按字符串体量做 O(1) 检查，避免为明显超限的应答再编码出一份接近 8 MiB 的帧。
  const std::size_t payload_bytes = reply.output.size() + reply.error.size() + reply.txn_id.size();
  std::string frame;
  if (payload_bytes > kMaxFrameBodyBytes) {
    frame = BuildSqlErrorFrame("sql reply too large\n", reply.protocol_version);
  } else {
    frame = BuildHandlerReplyFrame(reply);
  }
  QueueReply(ctx, completion.token, std::move(frame), false);
}

void DrainCompletions(EpollContext &ctx) {
  for (Completion &completion : ctx.mailbox->TakeAll()) {
    DeliverCompletion(ctx, std::move(completion));
  }
}

/** kProtocolHello：判定顺序/文案/应答布局逐字对齐 ServeConnection；ok=false 时回完关连接。 */
void HandleHelloFrame(EpollContext &ctx, std::uint64_t token, const std::vector<char> &body) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  ProtocolHelloRequest hello;
  ProtocolHelloReply hello_reply;
  hello_reply.server_min_version = kSqlRpcProtocolVersionMin;
  hello_reply.server_max_version = kSqlRpcProtocolVersionMax;
  if (!tcp_internal::DecodeProtocolHello(body, &hello)) {
    hello_reply.ok = false;
    hello_reply.error = "malformed protocol hello frame: expect min_version(u32)+max_version(u32)";
  } else if (hello.min_version < kSqlRpcProtocolVersionMin || hello.min_version > hello.max_version) {
    hello_reply.ok = false;
    hello_reply.error = "invalid protocol version range: client [" + std::to_string(hello.min_version) + "," +
                        std::to_string(hello.max_version) + "], server [" + std::to_string(kSqlRpcProtocolVersionMin) +
                        "," + std::to_string(kSqlRpcProtocolVersionMax) + "]";
  } else if (connection.negotiated) {
    hello_reply.ok = false;
    hello_reply.error =
        "duplicate protocol hello on one connection: already negotiated v" + std::to_string(connection.session_version);
  } else {
    const auto overlap_hi = std::min(hello.max_version, kSqlRpcProtocolVersionMax);
    if (overlap_hi < hello.min_version) {
      hello_reply.ok = false;
      hello_reply.error = "no overlapping sql rpc protocol version: client [" + std::to_string(hello.min_version) +
                          "," + std::to_string(hello.max_version) + "], server [" +
                          std::to_string(kSqlRpcProtocolVersionMin) + "," + std::to_string(kSqlRpcProtocolVersionMax) +
                          "]";
    } else {
      hello_reply.ok = true;
      hello_reply.agreed_version = overlap_hi;
      connection.session_version = overlap_hi;
      connection.negotiated = true;
    }
  }
  tcp_internal::ByteWriter reply_body;
  tcp_internal::EncodeProtocolReply(hello_reply, &reply_body);
  QueueReply(ctx, token, BuildFrame(tcp_internal::MsgType::kProtocolReply, reply_body), !hello_reply.ok);
}

/** kSqlQuery：畸形/版本错误逐字回明确错误并关闭；合法请求交给 worker pool（不在 reactor 执行）。 */
void HandleSqlFrame(EpollContext &ctx, std::uint64_t token, const std::vector<char> &body) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  SqlRequest request;
  if (!tcp_internal::DecodeSqlRequest(body, &request)) {
    QueueReply(ctx, token,
               BuildSqlErrorFrame("malformed sql request frame: body does not match any supported layout",
                                  connection.session_version),
               true);
    return;
  }
  const std::uint32_t encode_version = connection.negotiated ? connection.session_version : kSqlRpcProtocolVersionV1;
  if (!connection.negotiated && request.protocol_version != kSqlRpcProtocolVersionV1) {
    const std::string error = "sql rpc protocol version mismatch: request declares v" +
                              std::to_string(request.protocol_version) + " but this connection did not negotiate";
    QueueReply(ctx, token, BuildSqlErrorFrame(error, encode_version), true);
    return;
  }
  if (connection.negotiated && request.protocol_version != connection.session_version) {
    const std::string error = "sql rpc protocol version mismatch: negotiated v" +
                              std::to_string(connection.session_version) + " but request declares v" +
                              std::to_string(request.protocol_version);
    QueueReply(ctx, token, BuildSqlErrorFrame(error, encode_version), true);
    return;
  }
  if (request.protocol_version < kSqlRpcProtocolVersionMin || request.protocol_version > kSqlRpcProtocolVersionMax) {
    const std::string error = "unsupported sql rpc protocol version " + std::to_string(request.protocol_version) +
                              " (supported [" + std::to_string(kSqlRpcProtocolVersionMin) + "," +
                              std::to_string(kSqlRpcProtocolVersionMax) + "])";
    QueueReply(ctx, token, BuildSqlErrorFrame(error, encode_version), true);
    return;
  }
  request.protocol_version = encode_version;  // handler 也能看到"本连接实际使用的版本"
  SubmitSql(ctx, token, encode_version, std::move(request));
}

/** 提交合法 SQL 请求；队列满/池已停不阻塞：回 "sql ingress busy\n" 并关闭连接。 */
void SubmitSql(EpollContext &ctx, std::uint64_t token, std::uint32_t encode_version, SqlRequest request) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  connection.state = ConnState::kWaitingHandler;
  connection.reply_version = encode_version;
  connection.deadline = std::chrono::steady_clock::time_point::max();  // 等 handler 不受读写超时约束
  // 保留 EPOLLIN：handler 运行期间仍要发现对端 EOF/RST（但不读取下一帧，见 CheckPeerWhileWaiting）。
  if (!UpdateInterest(ctx, connection, EPOLLIN)) {
    CloseConnection(ctx, token);
    return;
  }
  const auto stats = ctx.impl->stats;
  stats->queued.fetch_add(1, std::memory_order_relaxed);
  bool accepted = false;
  try {
    auto future = ctx.pool->TrySubmit(RunSqlHandler, ctx.impl->handler, token, ctx.mailbox, ctx.wake_fd, stats,
                                      std::move(request));
    accepted = future.has_value();
  } catch (...) {
    accepted = false;  // 例如分配任务共享状态失败：按队列满一样快速失败
  }
  if (accepted) {
    return;
  }
  stats->queued.fetch_sub(1, std::memory_order_relaxed);
  ctx.impl->busy_total.fetch_add(1, std::memory_order_relaxed);
  if (ctx.connections.find(token) == ctx.connections.end()) {
    return;
  }
  QueueReply(ctx, token, BuildSqlErrorFrame("sql ingress busy\n", encode_version), true);
}

/** 尚未认证的连接：只接受合法 kAuth（常量时间比较）；任何其它情况都静默关闭（同 ServeConnection）。 */
void HandleAuthFrame(EpollContext &ctx, std::uint64_t token, std::uint8_t raw_type, const std::vector<char> &body) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  std::string token_value;
  const bool ok = raw_type == static_cast<std::uint8_t>(tcp_internal::MsgType::kAuth) &&
                  tcp_internal::DecodeAuth(body, &token_value) &&
                  tcp_internal::ConstantTimeEquals(token_value, ctx.impl->auth_token);
  if (!ok) {
    CloseConnection(ctx, token);
    return;
  }
  connection.authenticated = true;
  connection.deadline = std::chrono::steady_clock::now() + Milliseconds(ctx.impl->options.read_timeout_ms);
}

/** 已认证连接：只接受 kProtocolHello / kSqlQuery；重复 kAuth、Raft/管理 RPC、未知类型一律关连接。 */
void HandleAuthenticatedFrame(EpollContext &ctx, std::uint64_t token, std::uint8_t raw_type, std::vector<char> &body) {
  const auto type = static_cast<tcp_internal::MsgType>(raw_type);
  if (type == tcp_internal::MsgType::kProtocolHello) {
    HandleHelloFrame(ctx, token, body);
    return;
  }
  if (type == tcp_internal::MsgType::kSqlQuery) {
    HandleSqlFrame(ctx, token, body);
    return;
  }
  CloseConnection(ctx, token);
}

/** 校验 12 字节帧头：坏 magic/版本或声明 body > 8 MiB 直接拒绝（不分配声明的长度）。 */
auto ParseFrameHeader(Connection *connection) -> bool {
  const char *header = connection->input.data();
  const std::uint32_t magic = ReadU32LE(header);
  const auto version = static_cast<std::uint8_t>(header[4]);
  const auto raw_type = static_cast<std::uint8_t>(header[5]);
  const std::uint32_t body_length = ReadU32LE(header + 8);
  if (magic != kFrameMagic || version != kFrameProtocolVersion || body_length > kMaxFrameBodyBytes) {
    return false;
  }
  connection->frame_type = raw_type;
  connection->expected_frame_bytes = kFrameHeaderBytes + static_cast<std::size_t>(body_length);
  return true;
}

/** 一帧完整到达：取走 body、清空输入缓冲、计数，再按认证/类型分发到各 handler。 */
void DispatchFrame(EpollContext &ctx, std::uint64_t token) {
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;
  }
  Connection &connection = *it->second;
  const auto raw_type = connection.frame_type;
  std::vector<char> body;
  if (connection.input.size() > kFrameHeaderBytes) {
    body.assign(connection.input.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes), connection.input.end());
  }
  std::vector<char>{}.swap(connection.input);
  connection.expected_frame_bytes = 0;
  ctx.impl->frames_total.fetch_add(1, std::memory_order_relaxed);
  if (!connection.authenticated) {
    HandleAuthFrame(ctx, token, raw_type, body);
    return;
  }
  HandleAuthenticatedFrame(ctx, token, raw_type, body);
}

/**
 * 从 socket 读并处理完整帧。LT epoll 下每次可读事件都会被调用：
 * 先解析已缓冲的帧头/处理已完成帧，再按"当前帧剩余字节"（帧头未知时最多 12 字节）增量 recv。
 */
void HandleReadable(EpollContext &ctx, std::uint64_t token) {
  char buffer[16384];
  for (;;) {
    auto it = ctx.connections.find(token);
    if (it == ctx.connections.end() || it->second->state != ConnState::kReading) {
      return;
    }
    Connection &connection = *it->second;
    if (connection.expected_frame_bytes == 0 && connection.input.size() >= kFrameHeaderBytes) {
      if (!ParseFrameHeader(&connection)) {
        CloseConnection(ctx, token);
        return;
      }
      continue;
    }
    if (connection.expected_frame_bytes != 0 && connection.input.size() >= connection.expected_frame_bytes) {
      DispatchFrame(ctx, token);
      continue;
    }
    const std::size_t target =
        connection.expected_frame_bytes != 0 ? connection.expected_frame_bytes : kFrameHeaderBytes;
    const std::size_t want = std::min<std::size_t>(sizeof(buffer), target - connection.input.size());
    const ssize_t received = ::recv(connection.fd, buffer, want, 0);
    if (received > 0) {
      connection.input.insert(connection.input.end(), buffer, buffer + received);
      continue;
    }
    if (received == 0) {
      CloseConnection(ctx, token);  // EOF（含半包）：主路径 ReadFrame 失败 → 关连接
      return;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return;
    }
    CloseConnection(ctx, token);
    return;
  }
}

/** 连接数超限的新连接：尽力非阻塞发 kBusy {1} 后关闭（不阻塞 reactor，不计入跟踪连接）。 */
void RejectExcessConnection(int fd) {
  const std::string frame = BuildBusyFrame();
  std::size_t sent = 0;
  while (sent < frame.size()) {
    const ssize_t written = ::send(fd, frame.data() + sent, frame.size() - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (written > 0) {
      sent += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    break;  // EAGAIN 或错误：best-effort
  }
  ::close(fd);
}

void AcceptConnections(EpollContext &ctx, int listener) {
  for (;;) {
    const int fd = static_cast<int>(::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) {
        continue;
      }
      return;  // EAGAIN（已排空）或 EMFILE/ENOBUFS 等：等后续唤醒，不在 reactor 忙等
    }
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    SqlIngressServerImpl &impl = *ctx.impl;
    if (ctx.connections.size() >= impl.options.max_connections) {
      RejectExcessConnection(fd);
      impl.rejected_total.fetch_add(1, std::memory_order_relaxed);
      continue;
    }
    auto connection = std::make_unique<Connection>();
    connection->fd = fd;
    connection->token = ctx.next_token++;
    connection->state = ConnState::kReading;
    connection->authenticated = impl.auth_token.empty();
    connection->session_version = kSqlRpcProtocolVersionV1;
    connection->registered_events = EPOLLIN;
    connection->deadline = std::chrono::steady_clock::now() + Milliseconds(impl.options.read_timeout_ms);
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = connection->token;
    if (::epoll_ctl(ctx.epoll_fd, EPOLL_CTL_ADD, fd, &event) != 0) {
      continue;  // connection 析构关闭 fd
    }
    const auto token = connection->token;
    ctx.connections.emplace(token, std::move(connection));
    impl.active_connections.fetch_add(1, std::memory_order_relaxed);
  }
}

auto ComputeWaitTimeout(const EpollContext &ctx) -> int {
  if (ctx.connections.empty()) {
    return -1;  // 只等 listener / eventfd / 信号
  }
  auto nearest = std::chrono::steady_clock::time_point::max();
  for (const auto &entry : ctx.connections) {
    nearest = std::min(nearest, entry.second->deadline);
  }
  if (nearest == std::chrono::steady_clock::time_point::max()) {
    return -1;  // 所有连接都在等 handler：没有读写截止时间，仍由 eventfd/事件唤醒
  }
  const auto now = std::chrono::steady_clock::now();
  if (nearest <= now) {
    return 0;
  }
  const auto remaining_ms = std::chrono::ceil<std::chrono::milliseconds>(nearest - now).count();
  const auto bounded = std::min<long long>(remaining_ms, std::numeric_limits<int>::max());
  return static_cast<int>(std::max<long long>(bounded, 0));
}

void ExpireConnections(EpollContext &ctx) {
  if (ctx.connections.empty()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  std::vector<std::uint64_t> expired;
  for (const auto &entry : ctx.connections) {
    if (entry.second->deadline <= now) {
      expired.push_back(entry.first);  // kWaitingHandler 的 deadline 为 max()，不会被选中
    }
  }
  for (const auto token : expired) {
    CloseConnection(ctx, token);
  }
}

auto WaitForEvents(int epoll_fd, epoll_event *events, int timeout_ms, int *ready_out) -> WaitResult {
  const int ready = ::epoll_wait(epoll_fd, events, static_cast<int>(kMaxEpollEvents), timeout_ms);
  if (ready < 0) {
    return errno == EINTR ? WaitResult::kInterrupted : WaitResult::kFailed;
  }
  *ready_out = ready;
  return WaitResult::kReady;
}

/** 按 token 分发一个就绪事件：wake eventfd、listener 或某个连接（旧 token 自动忽略）。 */
void HandleReadyEvent(EpollContext &ctx, int listener, const epoll_event &event) {
  const std::uint64_t token = event.data.u64;
  const std::uint32_t mask = event.events;
  if (token == kSqlIngressWakeToken) {
    DrainWakeFd(ctx.wake_fd);
    DrainCompletions(ctx);
    return;
  }
  if (token == kSqlIngressListenerToken) {
    if ((mask & (EPOLLIN | EPOLLERR | EPOLLHUP)) != 0) {
      AcceptConnections(ctx, listener);
    }
    return;
  }
  const auto it = ctx.connections.find(token);
  if (it == ctx.connections.end()) {
    return;  // 本批事件里已关闭连接的旧事件
  }
  const ConnState state = it->second->state;
  if (state == ConnState::kReading) {
    if ((mask & (EPOLLIN | EPOLLERR | EPOLLHUP)) != 0) {
      HandleReadable(ctx, token);
    }
    return;
  }
  if (state == ConnState::kWaitingHandler) {
    if ((mask & EPOLLIN) != 0) {
      CheckPeerWhileWaiting(ctx, token);
    }
    if ((mask & (EPOLLERR | EPOLLHUP)) != 0 && ctx.connections.find(token) != ctx.connections.end()) {
      CloseConnection(ctx, token);
    }
    return;
  }
  if ((mask & (EPOLLOUT | EPOLLERR | EPOLLHUP)) != 0) {
    FlushOutput(ctx, token);
  }
}

/**
 * reactor 线程主体：独占 ctx.connections；循环检查 stop、排空完成队列、按最近截止时间等待 epoll。
 *
 * 退出时先关闭全部连接（connections.clear() 触发 fd close），再 reset(pool) 销毁最后一个
 * shared_ptr<ThreadPool> → join 全部 worker（正在运行的 handler 在这里被等待，多余排队任务被丢弃）。
 * wake_fd 由外部 Stop() 在本线程 join 之后才关闭，所以 worker 收尾时仍可安全写 eventfd。
 */
void RunReactorLoop(SqlIngressServerImpl &impl, int listener, int epoll_fd, int wake_fd,
                    std::shared_ptr<ThreadPool> pool) {
  EpollContext ctx;
  ctx.impl = &impl;
  ctx.epoll_fd = epoll_fd;
  ctx.wake_fd = wake_fd;
  ctx.pool = pool.get();
  ctx.mailbox = std::make_shared<CompletionMailbox>();

  epoll_event events[kMaxEpollEvents];
  while (!impl.stop.load(std::memory_order_acquire)) {
    DrainCompletions(ctx);
    const int timeout_ms = ComputeWaitTimeout(ctx);
    int ready = 0;
    const WaitResult result = WaitForEvents(epoll_fd, events, timeout_ms, &ready);
    if (result == WaitResult::kInterrupted) {
      continue;
    }
    if (result == WaitResult::kFailed) {
      break;  // epoll 不可恢复错误：退出循环；资源由 Stop() join 后统一关闭
    }
    for (int index = 0; index < ready; ++index) {
      HandleReadyEvent(ctx, listener, events[index]);
    }
    ExpireConnections(ctx);
  }
  ctx.connections.clear();
  ctx.mailbox.reset();
  pool.reset();  // 在这里 join 所有 worker，早于 reactor 线程退出
  impl.active_connections.store(0, std::memory_order_relaxed);
  impl.stats->queued.store(0, std::memory_order_relaxed);
  impl.stats->running.store(0, std::memory_order_relaxed);
  impl.running.store(false, std::memory_order_release);
}

}  // namespace

void RunSqlIngressReactor(SqlIngressServerImpl &impl, int listener, int epoll_fd, int wake_fd,
                          std::shared_ptr<ThreadPool> pool) {
  RunReactorLoop(impl, listener, epoll_fd, wake_fd, std::move(pool));
}

}  // namespace bustub::replication

#endif  // defined(__linux__)
