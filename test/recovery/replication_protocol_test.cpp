//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replication_protocol_test.cpp
//
// 协议层测试：不经过 TcpTransport 的封装，直接用原始 socket 拼字节。
// 目的有三个：
//   1) 证明"帧格式"本身是对的（magic / 版本 / 长度 / 小端）；
//   2) 证明畸形输入不会让服务端崩、不会按声明去分配内存；
//   3) 证明 follower 的三种回退信息（XLen / XTerm / 过期任期）算得对——
//      这些正是 Raft 论文里"日志不一致时怎么追上"的核心，正常路径测不到。
//
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/tcp_transport.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace {

using bustub::replication::ReplicaStats;
using bustub::replication::TcpTransport;

constexpr uint32_t kMagic = 0x314C5242;
constexpr uint8_t kVersion = 3;

enum class MsgType : uint8_t {
  kAppendEntries = 1,
  kStatusRequest = 2,
  kAppendReply = 3,
  kStatusReply = 4,
  kBusy = 5,
};

// ---- 小端编码（测试自己实现一份，故意不复用被测代码） ----
void PutU8(std::vector<char> *out, uint8_t value) { out->push_back(static_cast<char>(value)); }
void PutU16(std::vector<char> *out, uint16_t value) {
  PutU8(out, static_cast<uint8_t>(value & 0xFFU));
  PutU8(out, static_cast<uint8_t>((value >> 8U) & 0xFFU));
}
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
void PutI64(std::vector<char> *out, int64_t value) { PutU64(out, static_cast<uint64_t>(value)); }

uint8_t GetU8(const char **cursor) {
  const auto value = static_cast<uint8_t>(**cursor);
  *cursor += 1;
  return value;
}
uint16_t GetU16(const char **cursor) {
  const auto low = static_cast<uint16_t>(GetU8(cursor));
  const auto high = static_cast<uint16_t>(GetU8(cursor));
  return static_cast<uint16_t>(low | (high << 8U));
}
uint32_t GetU32(const char **cursor) {
  uint32_t value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    value |= static_cast<uint32_t>(GetU8(cursor)) << shift;
  }
  return value;
}
int32_t GetI32(const char **cursor) { return static_cast<int32_t>(GetU32(cursor)); }
uint64_t GetU64(const char **cursor) {
  uint64_t value = 0;
  for (int shift = 0; shift < 64; shift += 8) {
    value |= static_cast<uint64_t>(GetU8(cursor)) << shift;
  }
  return value;
}
int64_t GetI64(const char **cursor) { return static_cast<int64_t>(GetU64(cursor)); }

/** 把 type + body 包成帧（头 12 字节）。 */
auto MakeFrame(MsgType type, const std::vector<char> &body) -> std::vector<char> {
  std::vector<char> frame;
  PutU32(&frame, kMagic);
  PutU8(&frame, kVersion);
  PutU8(&frame, static_cast<uint8_t>(type));
  PutU16(&frame, 0);
  PutU32(&frame, static_cast<uint32_t>(body.size()));
  frame.insert(frame.end(), body.begin(), body.end());
  return frame;
}

struct AppendResult {
  bool parsed{false};
  int32_t term{0};
  bool success{false};
  int32_t x_term{0};
  int32_t x_index{0};
  int32_t x_len{0};
  int32_t match_index{0};
};

/** 一条原始 TCP 连接：发字节、读帧、判断对端是否关闭。 */
class RawClient {
 public:
  explicit RawClient(int port) {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) {
      return;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    connected_ = ::connect(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    timeval timeout{2, 0};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  }
  ~RawClient() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  RawClient(const RawClient &) = delete;
  auto operator=(const RawClient &) -> RawClient & = delete;

  auto Connected() const -> bool { return connected_; }

  auto Send(const std::vector<char> &data) -> bool {
    size_t sent = 0;
    while (sent < data.size()) {
      const ssize_t n = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
      if (n <= 0) {
        return false;
      }
      sent += static_cast<size_t>(n);
    }
    return true;
  }

  /** 读一个完整帧；false = 对端关闭或超时。 */
  auto ReadFrame(MsgType *type, std::vector<char> *body) -> bool {
    char header[12];
    if (!ReadAll(header, sizeof(header))) {
      return false;
    }
    const char *cursor = header;
    if (GetU32(&cursor) != kMagic || GetU8(&cursor) != kVersion) {
      return false;
    }
    *type = static_cast<MsgType>(GetU8(&cursor));
    GetU16(&cursor);
    const uint32_t body_length = GetU32(&cursor);
    if (body_length > (8U * 1024U * 1024U)) {
      return false;
    }
    body->assign(body_length, 0);
    return body_length == 0 || ReadAll(body->data(), body_length);
  }

  /** 对端关闭连接时返回 true。 */
  auto ClosedByPeer() -> bool {
    char byte = 0;
    const ssize_t n = ::recv(fd_, &byte, 1, 0);
    return n == 0;
  }

 private:
  auto ReadAll(char *buffer, size_t length) -> bool {
    size_t received = 0;
    while (received < length) {
      const ssize_t n = ::recv(fd_, buffer + received, length - received, 0);
      if (n <= 0) {
        return false;
      }
      received += static_cast<size_t>(n);
    }
    return true;
  }

  int fd_{-1};
  bool connected_{false};
};

auto MakeAppendBody(int32_t term, int32_t prev_index, int32_t prev_term, int32_t leader_commit,
                    const std::vector<std::pair<int32_t, std::string>> &entries) -> std::vector<char> {
  std::vector<char> body;
  PutI32(&body, term);
  PutI32(&body, 0);  // leader_id
  PutI32(&body, prev_index);
  PutI32(&body, prev_term);
  PutI32(&body, leader_commit);
  PutU32(&body, static_cast<uint32_t>(entries.size()));
  for (const auto &[entry_term, payload] : entries) {
    PutI32(&body, entry_term);
    PutI64(&body, 0);  // lsn
    PutU32(&body, static_cast<uint32_t>(payload.size()));
    body.insert(body.end(), payload.begin(), payload.end());
  }
  return body;
}

auto ParseAppendReply(const std::vector<char> &body) -> AppendResult {
  AppendResult result;
  if (body.size() < 4 + 1 + 4 * 4) {
    return result;
  }
  const char *cursor = body.data();
  result.term = GetI32(&cursor);
  result.success = GetU8(&cursor) != 0;
  result.x_term = GetI32(&cursor);
  result.x_index = GetI32(&cursor);
  result.x_len = GetI32(&cursor);
  result.match_index = GetI32(&cursor);
  result.parsed = true;
  return result;
}

auto ParseStatus(const std::vector<char> &body) -> ReplicaStats {
  ReplicaStats stats;
  if (body.size() < 4 * 3 + 4 + 8 * 3) {
    return stats;
  }
  const char *cursor = body.data();
  stats.log_size = GetI32(&cursor);
  stats.commit_index = GetI32(&cursor);
  stats.term = GetI32(&cursor);
  stats.connections = GetU32(&cursor);
  stats.requests = GetU64(&cursor);
  stats.rejected = GetU64(&cursor);
  stats.uptime_ms = GetU64(&cursor);
  return stats;
}

}  // namespace

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

TEST(ReplicationProtocolTest, StatusFrameRoundTrip) {
  constexpr int kPort = 19701;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  RawClient client{kPort};
  ASSERT_TRUE(client.Connected());
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kStatusRequest, {})));

  MsgType type{};
  std::vector<char> body;
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  EXPECT_EQ(type, MsgType::kStatusReply);
  const auto stats = ParseStatus(body);
  EXPECT_EQ(stats.log_size, 0);
  EXPECT_EQ(stats.commit_index, 0);
  EXPECT_GE(stats.requests, 1U);
  EXPECT_EQ(stats.rejected, 0U);
}

TEST(ReplicationProtocolTest, BadMagicClosesConnectionButServerSurvives) {
  constexpr int kPort = 19702;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  {
    RawClient bad{kPort};
    ASSERT_TRUE(bad.Connected());
    std::vector<char> frame;
    PutU32(&frame, 0xDEADBEEF);  // 错误的 magic
    PutU8(&frame, kVersion);
    PutU8(&frame, static_cast<uint8_t>(MsgType::kStatusRequest));
    PutU16(&frame, 0);
    PutU32(&frame, 0);
    ASSERT_TRUE(bad.Send(frame));
    EXPECT_TRUE(bad.ClosedByPeer()) << "magic 不对必须直接关连接，不能继续解析";
  }

  // 服务端必须还活着：换一条正常连接还能查状态。
  RawClient good{kPort};
  ASSERT_TRUE(good.Connected());
  ASSERT_TRUE(good.Send(MakeFrame(MsgType::kStatusRequest, {})));
  MsgType type{};
  std::vector<char> body;
  EXPECT_TRUE(good.ReadFrame(&type, &body));
  EXPECT_EQ(type, MsgType::kStatusReply);
}

TEST(ReplicationProtocolTest, OversizeFrameRejectedWithoutAllocating) {
  constexpr int kPort = 19703;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  RawClient client{kPort};
  ASSERT_TRUE(client.Connected());
  std::vector<char> frame;
  PutU32(&frame, kMagic);
  PutU8(&frame, kVersion);
  PutU8(&frame, static_cast<uint8_t>(MsgType::kAppendEntries));
  PutU16(&frame, 0);
  PutU32(&frame, 512U * 1024U * 1024U);  // 声明 512 MiB，但一个字节都不发
  ASSERT_TRUE(client.Send(frame));
  EXPECT_TRUE(client.ClosedByPeer()) << "超过上限的帧必须在读 body 之前就拒绝";

  RawClient good{kPort};
  ASSERT_TRUE(good.Connected());
  ASSERT_TRUE(good.Send(MakeFrame(MsgType::kStatusRequest, {})));
  MsgType type{};
  std::vector<char> body;
  EXPECT_TRUE(good.ReadFrame(&type, &body));
}

TEST(ReplicationProtocolTest, HugeEntryCountRejected) {
  constexpr int kPort = 19704;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  RawClient client{kPort};
  ASSERT_TRUE(client.Connected());
  std::vector<char> body;
  PutI32(&body, 1);  // term
  PutI32(&body, 0);  // leader_id
  PutI32(&body, 0);  // prev_index
  PutI32(&body, 0);  // prev_term
  PutI32(&body, 0);  // leader_commit
  PutU32(&body, 1'000'000U);  // 声明一百万条，后面没有数据
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kAppendEntries, body)));
  EXPECT_TRUE(client.ClosedByPeer()) << "条目数超限必须拒绝，不能 resize 到 OOM";
}

TEST(ReplicationProtocolTest, FollowerReportsXLenWhenLogIsTooShort) {
  constexpr int kPort = 19705;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  RawClient client{kPort};
  ASSERT_TRUE(client.Connected());
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kAppendEntries, MakeAppendBody(1, 5, 1, 0, {{1, "x"}}))));

  MsgType type{};
  std::vector<char> body;
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  const auto reply = ParseAppendReply(body);
  ASSERT_TRUE(reply.parsed);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.x_len, 1) << "空日志时 x_len 应该是 last+1 = 1";
  EXPECT_EQ(reply.term, 1);
}

TEST(ReplicationProtocolTest, FollowerReportsXTermOnTermConflict) {
  constexpr int kPort = 19706;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  RawClient client{kPort};
  ASSERT_TRUE(client.Connected());

  // 先在 index 1..3 写入任期 1 的三条记录
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kAppendEntries,
                                    MakeAppendBody(1, 0, 0, 0, {{1, "a"}, {1, "b"}, {1, "c"}}))));
  MsgType type{};
  std::vector<char> body;
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  EXPECT_TRUE(ParseAppendReply(body).success);

  // prev_log_index=3 但 prev_log_term=2：冲突。follower 应该回 x_term=1 / x_index=1
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kAppendEntries, MakeAppendBody(2, 3, 2, 0, {}))));
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  const auto reply = ParseAppendReply(body);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.x_term, 1);
  EXPECT_EQ(reply.x_index, 1) << "x_index 应该是该任期的第一条";
}

TEST(ReplicationProtocolTest, FollowerAppendsOnMatchAndAdvancesCommit) {
  constexpr int kPort = 19707;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  RawClient client{kPort};
  ASSERT_TRUE(client.Connected());
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kAppendEntries,
                                    MakeAppendBody(1, 0, 0, 2, {{1, "a"}, {1, "b"}, {1, "c"}}))));

  MsgType type{};
  std::vector<char> body;
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  const auto reply = ParseAppendReply(body);
  ASSERT_TRUE(reply.success);
  EXPECT_EQ(reply.match_index, 3);

  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kStatusRequest, {})));
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  const auto stats = ParseStatus(body);
  EXPECT_EQ(stats.log_size, 3);
  EXPECT_EQ(stats.commit_index, 2) << "commit 由 leader_commit 推进，且不能超过日志末尾";
}

TEST(ReplicationProtocolTest, StaleTermRequestIsRejected) {
  constexpr int kPort = 19708;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  RawClient client{kPort};
  ASSERT_TRUE(client.Connected());
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kAppendEntries, MakeAppendBody(5, 0, 0, 0, {{5, "a"}}))));
  MsgType type{};
  std::vector<char> body;
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  ASSERT_TRUE(ParseAppendReply(body).success);

  // 任期 3 < 5：拒绝，并把当前任期告诉对方
  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kAppendEntries, MakeAppendBody(3, 0, 0, 0, {{3, "z"}}))));
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  const auto reply = ParseAppendReply(body);
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.term, 5);

  ASSERT_TRUE(client.Send(MakeFrame(MsgType::kStatusRequest, {})));
  ASSERT_TRUE(client.ReadFrame(&type, &body));
  EXPECT_EQ(ParseStatus(body).log_size, 1) << "过期任期的请求不能改日志";
}

TEST(ReplicationProtocolTest, StopIsIdempotent) {
  constexpr int kPort = 19709;
  // P4b：ReplicaTestEnv 装配（Build 只装配，Start 仍由用例自己控制）。
  ReplicaTestEnv env{0, kPort};
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;
  server.Stop();
  server.Stop();  // 第二次必须是 no-op，不能 join 已 join 的线程 / close 已 close 的 fd
  SUCCEED();
}

TEST(ReplicationProtocolTest, BackpressureRejectsBeyondConnectionCap) {
  constexpr int kPort = 19710;
  // P4b：背压上限走 ReplicaConfig（旧 SetMaxConnections(4)），装配走 ReplicaTestEnv。
  ReplicaTestEnv env{0, kPort};
  env.Config().max_connections = 4;
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "cannot bind " << kPort;

  std::vector<std::unique_ptr<RawClient>> clients;
  int busy = 0;
  for (int i = 0; i < 10; i++) {
    auto client = std::make_unique<RawClient>(kPort);
    if (!client->Connected()) {
      continue;
    }
    if (!client->Send(MakeFrame(MsgType::kStatusRequest, {}))) {
      busy++;  // 已经在对端被关掉
      continue;
    }
    MsgType type{};
    std::vector<char> body;
    if (!client->ReadFrame(&type, &body)) {
      busy++;
      continue;
    }
    if (type == MsgType::kBusy) {
      busy++;
    }
    clients.push_back(std::move(client));
  }

  EXPECT_GT(busy, 0) << "连接数超过上限时必须明确拒绝";
  EXPECT_GT(server.RejectedCount(), 0U);

  // 先把压满的连接放掉，再验证服务端仍然健康（否则 probe 自己也会被背压拒掉）。
  clients.clear();
  TcpTransport probe{std::vector<int>{kPort}};
  int log_size = -1;
  int commit_index = -1;
  EXPECT_TRUE(probe.QueryStatus(0, &log_size, &commit_index));
}

}  // namespace bustub::replication

#else

TEST(ReplicationProtocolTest, PosixOnly) { GTEST_SKIP() << "raw socket 测试只在 POSIX 上跑"; }

#endif
