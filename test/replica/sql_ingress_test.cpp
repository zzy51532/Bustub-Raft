//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_test.cpp
//
// Identification: test/replica/sql_ingress_test.cpp
//
// Phase 2B：SqlIngressServer 组件级 SQL 协议兼容测试（真实 loopback TCP）。
//
// 覆盖：
//   - 真实 TcpTransport 客户端：自动 hello 协商 v2 + 同一连接多次 SqlQuery（持久连接复用）；
//   - raw legacy 客户端：无 hello 直接 v1 请求/应答，多次往返；
//   - 认证：非空 token 必须首帧 kAuth（正确/错误/畸形），空 token 下 kAuth 是意外帧；
//   - 协议对等：hello 返回 min(client_max, server_max)、重复 hello、错误文案/编码版本与
//     ServeConnection 逐字一致；畸形 SQL、坏 magic/版本/超长 body、未知/服务端/AppendEntries
//     帧类型（绝不路由 Raft）的静默关闭；
//   - 流式组帧：分片 header/body、hello+SQL 合包、流水线两帧按顺序应答；
//   - 超过 8 MiB 上限的 handler 应答被替换为明确错误且连接仍可用。
//
// 仅 Linux（真实 epoll 入口）；非 Linux 平台无用例。wire 编解码与 raw socket 工具在
// sql_ingress_test_util.h 中独立实现，不复用生产编解码做断言。
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>  // NOLINT
#include <cstdint>
#include <functional>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "replication/client_messages.h"
#include "replication/sql_ingress_server.h"
#include "replication/tcp_transport.h"

#if defined(__linux__)
#include "sql_ingress_test_util.h"
#endif

namespace bustub::replication {

#if defined(__linux__)

namespace {

using namespace sql_ingress_test;

/** 完成 hello [1,2] → v2 协商；用于错误路径测试的 setup 回调。 */
void NegotiateV2(int fd) {
  ASSERT_TRUE(SendFrameRaw(fd, kMsgProtocolHello, EncodeHelloRequest(1, 2)));
  std::uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  DecodedHelloReply reply;
  ASSERT_TRUE(DecodeHelloReplyBody(body, &reply));
  ASSERT_TRUE(reply.ok) << reply.error;
}

/**
 * 新开连接 → 可选 setup（如 hello 协商）→ 发指定帧 → 断言收到预期的错误 SQL 应答
 * （错误文案、是否带版本尾字段、编码版本）→ 断言连接被关闭。
 */
void WriteRawFrameAndExpectSqlError(int port, const std::function<void(int)> &setup, std::uint8_t type,
                                    const std::vector<char> &body, const std::string &expected_error,
                                    bool expect_version_tail, std::uint32_t expected_version) {
  const int fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  setup(fd);
  ASSERT_TRUE(SendFrameRaw(fd, type, body));
  std::uint8_t reply_type = 0;
  std::vector<char> reply_body;
  ASSERT_TRUE(RecvFrameRaw(fd, &reply_type, &reply_body)) << "expected an explicit error reply";
  ASSERT_EQ(reply_type, kMsgSqlQueryReply);
  SqlReply reply;
  bool has_version_tail = false;
  ASSERT_TRUE(DecodeSqlReplyBody(reply_body, &reply, &has_version_tail));
  EXPECT_FALSE(reply.success);
  EXPECT_EQ(reply.error, expected_error);
  EXPECT_EQ(has_version_tail, expect_version_tail);
  EXPECT_EQ(reply.protocol_version, expected_version);
  EXPECT_FALSE(RecvFrameRaw(fd, &reply_type, &reply_body)) << "error reply must be followed by close";
  CloseFd(fd);
}

}  // namespace

// ── 1) 真实 TcpTransport：自动 v2 协商 + 持久连接复用 + 请求字段透传 ────────────

TEST(SqlIngressTest, TcpTransportPersistentConnectionAndV2Negotiation) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlRequest seen;
  std::mutex seen_mutex;
  SqlIngressServer server(port, [&](const SqlRequest &request) {
    calls.fetch_add(1);
    {
      std::scoped_lock lock(seen_mutex);
      seen = request;
    }
    SqlReply reply;
    reply.success = true;
    reply.term = 9;
    reply.leader_id = 3;
    reply.output = "ok:" + request.sql;
    return reply;
  });
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  ASSERT_TRUE(server.Running());

  TcpTransport client{std::vector<int>{port}};
  for (int index = 0; index < 3; ++index) {
    SqlRequest request = MakeSqlRequest("SELECT " + std::to_string(index) + ";", static_cast<std::uint64_t>(index + 1));
    request.allow_follower_read = false;
    request.read_policy = SqlReadPolicy::kFollowerReadIndex;
    request.min_apply_index = 42;
    request.client_id = "client-x";
    request.txn_id = "txn-x";
    SqlReply reply;
    ASSERT_TRUE(client.SqlQuery(0, request, &reply)) << reply.error;
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(reply.term, 9);
    EXPECT_EQ(reply.leader_id, 3);
    EXPECT_EQ(reply.output, "ok:" + request.sql);
    EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV2);
  }
  EXPECT_EQ(calls.load(), 3) << "TcpTransport must reuse one persistent connection (one negotiation)";
  EXPECT_EQ(server.ConnectionCount(), 1U);
  EXPECT_EQ(server.RequestCount(), 4U) << "1 hello + 3 SQL frames on the reused connection";
  {
    std::scoped_lock lock(seen_mutex);
    EXPECT_EQ(seen.request_id, 3U);
    EXPECT_FALSE(seen.allow_follower_read);
    EXPECT_EQ(seen.read_policy, SqlReadPolicy::kFollowerReadIndex);
    EXPECT_EQ(seen.min_apply_index, 42U);
    EXPECT_EQ(seen.client_id, "client-x");
    EXPECT_EQ(seen.txn_id, "txn-x");
    EXPECT_EQ(seen.sql, "SELECT 2;");
    EXPECT_EQ(seen.protocol_version, kSqlRpcProtocolVersionV2) << "handler must see the negotiated session version";
  }
  server.Stop();
  EXPECT_FALSE(server.Running());
  EXPECT_EQ(server.ConnectionCount(), 0U);
  server.Stop();  // idempotent
}

// ── 2) raw legacy 客户端：不发 hello，按 v1 往返且可复用同一连接 ─────────────────

TEST(SqlIngressTest, RawLegacyPersistentConnectionWithoutHello) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const int fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  for (const std::string &sql : {"SELECT legacy-1;", "SELECT legacy-2;"}) {
    ASSERT_TRUE(SendFrameRaw(fd, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest(sql, 7), 1, false)));
    std::uint8_t type = 0;
    std::vector<char> body;
    ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
    ASSERT_EQ(type, kMsgSqlQueryReply);
    SqlReply reply;
    bool has_version_tail = true;
    ASSERT_TRUE(DecodeSqlReplyBody(body, &reply, &has_version_tail));
    EXPECT_FALSE(has_version_tail) << "legacy replies must remain decodable by old clients (no version tail)";
    EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV1);
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(reply.output, "echo:" + sql);
  }
  EXPECT_EQ(calls.load(), 2);
  EXPECT_EQ(server.RequestCount(), 2U);
  CloseFd(fd);
  EXPECT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; }));
  server.Stop();
}

// ── 3) 认证：非空 token 必须首帧 kAuth ──────────────────────────────────────────

TEST(SqlIngressTest, AuthTokenIsRequiredForEveryConnection) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls), "s3cret-token");
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  std::uint8_t type = 0;
  std::vector<char> body;
  // (a) 无认证直接发 hello：静默关闭，无应答，handler 不被调用。
  int fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrameRaw(fd, kMsgProtocolHello, EncodeHelloRequest(1, 2)));
  EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
  CloseFd(fd);
  // (b) 错误 token：静默关闭。
  fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrameRaw(fd, kMsgAuth, EncodeAuthBody("wrong-token")));
  EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
  CloseFd(fd);
  // (c) 畸形 kAuth body：静默关闭。
  fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrameRaw(fd, kMsgAuth, std::vector<char>{1, 2, 3}));
  EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
  CloseFd(fd);
  EXPECT_EQ(calls.load(), 0);

  // (d) 正确 token → legacy SQL 可用；认证后重复 kAuth 是意外帧 → 关闭。
  fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrameRaw(fd, kMsgAuth, EncodeAuthBody("s3cret-token")));
  ASSERT_TRUE(SendFrameRaw(fd, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT authed;"), 1, false)));
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  SqlReply reply;
  bool has_version_tail = true;
  ASSERT_TRUE(DecodeSqlReplyBody(body, &reply, &has_version_tail));
  EXPECT_FALSE(has_version_tail);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT authed;");
  ASSERT_TRUE(SendFrameRaw(fd, kMsgAuth, EncodeAuthBody("s3cret-token")));
  EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
  CloseFd(fd);
  EXPECT_EQ(calls.load(), 1);

  // (e) 真实 TcpTransport 带正确 token：自动先发 kAuth，再 hello → v2。
  TcpTransport client{std::vector<int>{port}};
  client.SetAuthToken("s3cret-token");
  SqlReply client_reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT client;"), &client_reply)) << client_reply.error;
  EXPECT_TRUE(client_reply.success);
  EXPECT_EQ(client_reply.output, "echo:SELECT client;");
  EXPECT_EQ(client_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(calls.load(), 2);
  // (f) 不带 token 的真实 TcpTransport 失败且不触达 handler。
  TcpTransport denied{std::vector<int>{port}};
  SqlReply denied_reply;
  EXPECT_FALSE(denied.SqlQuery(0, MakeSqlRequest("SELECT denied;"), &denied_reply));
  EXPECT_EQ(calls.load(), 2);
  server.Stop();
}

// ── 4) 空 token：kAuth 是意外帧，直接关闭；正常客户端不受影响 ───────────────────

TEST(SqlIngressTest, EmptyAuthTokenTreatsAuthFrameAsUnexpected) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const int fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrameRaw(fd, kMsgAuth, EncodeAuthBody("anything")));
  std::uint8_t type = 0;
  std::vector<char> body;
  EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
  CloseFd(fd);
  EXPECT_EQ(calls.load(), 0);

  TcpTransport client{std::vector<int>{port}};
  SqlReply reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT no-auth;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT no-auth;");
  EXPECT_EQ(calls.load(), 1);
  server.Stop();
}

// ── 5) hello 协商：server 返回 min(client_max, server_max) + 重复 hello 报错 ─────

TEST(SqlIngressTest, HelloNegotiationAgreesMinAndDuplicateHelloErrors) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const int fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  // client [1,9] vs server [1,2] → agreed = min(9,2) = 2。
  ASSERT_TRUE(SendFrameRaw(fd, kMsgProtocolHello, EncodeHelloRequest(1, 9)));
  std::uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  DecodedHelloReply hello_reply;
  ASSERT_TRUE(DecodeHelloReplyBody(body, &hello_reply));
  EXPECT_TRUE(hello_reply.ok) << hello_reply.error;
  EXPECT_EQ(hello_reply.agreed_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(hello_reply.server_min_version, kSqlRpcProtocolVersionMin);
  EXPECT_EQ(hello_reply.server_max_version, kSqlRpcProtocolVersionMax);
  EXPECT_TRUE(hello_reply.error.empty());
  EXPECT_EQ(calls.load(), 0);

  // 协商 v2 后：请求尾版本 2 → 应答尾版本 2，内容一致。
  ASSERT_TRUE(SendFrameRaw(fd, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT v2;"), 2, true)));
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  SqlReply reply;
  bool has_version_tail = false;
  ASSERT_TRUE(DecodeSqlReplyBody(body, &reply, &has_version_tail));
  EXPECT_TRUE(has_version_tail);
  EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT v2;");

  // 同一连接再次 hello：明确错误（带已协商版本文案）→ 关闭。
  ASSERT_TRUE(SendFrameRaw(fd, kMsgProtocolHello, EncodeHelloRequest(1, 2)));
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  DecodedHelloReply duplicate;
  ASSERT_TRUE(DecodeHelloReplyBody(body, &duplicate));
  EXPECT_FALSE(duplicate.ok);
  EXPECT_EQ(duplicate.agreed_version, 0U);
  EXPECT_EQ(duplicate.server_min_version, kSqlRpcProtocolVersionMin);
  EXPECT_EQ(duplicate.server_max_version, kSqlRpcProtocolVersionMax);
  EXPECT_EQ(duplicate.error, "duplicate protocol hello on one connection: already negotiated v2");
  EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
  CloseFd(fd);
  EXPECT_EQ(calls.load(), 1);
  server.Stop();
}

// ── 6) hello 拒绝：畸形 / 非法区间 / 无交集 → 文案逐字对齐 ServeConnection ─────────

TEST(SqlIngressTest, HelloRejectionsUseServeConnectionErrorTexts) {
  struct HelloCase {
    const char *name;
    std::vector<char> body;
    std::string expected_error;
  };
  std::vector<HelloCase> cases;
  cases.push_back({"malformed", std::vector<char>{1, 2, 3},
                   "malformed protocol hello frame: expect min_version(u32)+max_version(u32)"});
  cases.push_back(
      {"min_gt_max", EncodeHelloRequest(2, 1), "invalid protocol version range: client [2,1], server [1,2]"});
  cases.push_back(
      {"min_below_range", EncodeHelloRequest(0, 5), "invalid protocol version range: client [0,5], server [1,2]"});
  cases.push_back(
      {"no_overlap", EncodeHelloRequest(5, 9), "no overlapping sql rpc protocol version: client [5,9], server [1,2]"});
  cases.push_back({"above_server", EncodeHelloRequest(3, 3),
                   "no overlapping sql rpc protocol version: client [3,3], server [1,2]"});

  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  for (const auto &tc : cases) {
    SCOPED_TRACE(tc.name);
    const int fd = ConnectTo(port);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(SendFrameRaw(fd, kMsgProtocolHello, tc.body));
    std::uint8_t type = 0;
    std::vector<char> body;
    ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
    ASSERT_EQ(type, kMsgProtocolReply);
    DecodedHelloReply reply;
    ASSERT_TRUE(DecodeHelloReplyBody(body, &reply));
    EXPECT_FALSE(reply.ok);
    EXPECT_EQ(reply.agreed_version, 0U);
    EXPECT_EQ(reply.server_min_version, kSqlRpcProtocolVersionMin);
    EXPECT_EQ(reply.server_max_version, kSqlRpcProtocolVersionMax);
    EXPECT_EQ(reply.error, tc.expected_error);
    EXPECT_FALSE(RecvFrameRaw(fd, &type, &body)) << "protocol reply with ok=false must be followed by close";
    CloseFd(fd);
  }
  EXPECT_EQ(calls.load(), 0);
  EXPECT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; }));
  server.Stop();
}

// ── 7) SQL 版本不匹配：文案 + 编码版本（未协商=v1 legacy，协商后=v2）逐字对齐 ─────

TEST(SqlIngressTest, SqlVersionMismatchErrorsMirrorServeConnection) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // 未协商连接声明 v2：按 legacy 布局回明确错误（无版本尾）后关闭。
  WriteRawFrameAndExpectSqlError(
      port, [](int) {}, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT v2-without-hello;"), 2, true),
      "sql rpc protocol version mismatch: request declares v2 but this connection did not negotiate", false,
      kSqlRpcProtocolVersionV1);
  // 未协商连接声明 v0：同样明确错误，仍是 legacy 布局。
  WriteRawFrameAndExpectSqlError(
      port, [](int) {}, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT v0;"), 0, true),
      "sql rpc protocol version mismatch: request declares v0 but this connection did not "
      "negotiate",
      false, kSqlRpcProtocolVersionV1);
  // 协商 v2 后声明 v99：错误应答保持 v2 布局（体尾带版本 2）。
  WriteRawFrameAndExpectSqlError(
      port, NegotiateV2, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT v99;"), 99, true),
      "sql rpc protocol version mismatch: negotiated v2 but request declares v99", true, kSqlRpcProtocolVersionV2);
  // 协商 v2 后发 legacy 请求（无尾字段 → 解码为 v1）：错误应答仍按 v2 布局。
  WriteRawFrameAndExpectSqlError(
      port, NegotiateV2, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT legacy-after-v2;"), 1, false),
      "sql rpc protocol version mismatch: negotiated v2 but request declares v1", true, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(calls.load(), 0);
  EXPECT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; }));
  server.Stop();
}

// ── 8) 畸形 SQL body：明确错误（按连接版本编码）后关闭 ───────────────────────────

TEST(SqlIngressTest, MalformedSqlFrameGetsVersionedErrorThenClose) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const std::string expected = "malformed sql request frame: body does not match any supported layout";
  // 未协商：legacy 错误应答（旧客户端也能解）。
  WriteRawFrameAndExpectSqlError(
      port, [](int) {}, kMsgSqlQuery, std::vector<char>{9, 9, 9}, expected, false, kSqlRpcProtocolVersionV1);
  // 协商 v2 后：错误应答保持 v2 布局。
  WriteRawFrameAndExpectSqlError(port, NegotiateV2, kMsgSqlQuery, std::vector<char>{9, 9, 9}, expected, true,
                                 kSqlRpcProtocolVersionV2);
  EXPECT_EQ(calls.load(), 0);
  EXPECT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; }));
  server.Stop();
}

// ── 9) 坏帧头 / 意外帧类型：静默关闭、不路由 Raft；服务保持健康 ─────────────────

TEST(SqlIngressTest, InvalidHeadersAndUnexpectedFrameTypesCloseSilently) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  struct HeaderCase {
    const char *name;
    std::uint32_t magic;
    std::uint8_t version;
    std::uint8_t type;
    std::uint32_t body_length;
  };
  const std::vector<HeaderCase> header_cases = {
      {"bad magic", 0xDEADBEEFU, kWireVersion, kMsgSqlQuery, 0},
      {"bad frame version", kWireMagic, 2, kMsgSqlQuery, 0},
      {"oversized body", kWireMagic, kWireVersion, kMsgProtocolHello, kWireMaxBodyBytes + 1U},
      {"unknown frame type", kWireMagic, kWireVersion, 99, 0},
      {"server-to-client type", kWireMagic, kWireVersion, kMsgProtocolReply, 0},
      {"auth frame when token unset", kWireMagic, kWireVersion, kMsgAuth, 0},
  };
  for (const auto &tc : header_cases) {
    SCOPED_TRACE(tc.name);
    const int fd = ConnectTo(port);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(SendRawHeader(fd, tc.magic, tc.version, tc.type, tc.body_length));
    std::uint8_t type = 0;
    std::vector<char> body;
    EXPECT_FALSE(RecvFrameRaw(fd, &type, &body)) << "server must close without a reply";
    CloseFd(fd);
  }
  // A well-formed AppendEntries body must still be rejected: Raft peer RPCs never route to this ingress.
  std::vector<char> append_body;
  for (int index = 0; index < 5; ++index) {
    PutI32(&append_body, 0);
  }
  PutU32(&append_body, 0);
  {
    const int fd = ConnectTo(port);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(SendFrameRaw(fd, kMsgAppendEntries, append_body));
    std::uint8_t type = 0;
    std::vector<char> body;
    EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
    CloseFd(fd);
  }
  EXPECT_EQ(calls.load(), 0);
  EXPECT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; }));
  // Server stays healthy after malformed/rejected frames.
  TcpTransport client{std::vector<int>{port}};
  SqlReply reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT healthy;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT healthy;");
  EXPECT_EQ(calls.load(), 1);
  server.Stop();
}

// ── 10) 流式组帧：分片 header/body、hello+SQL 合包、流水线两帧顺序应答 ────────────

TEST(SqlIngressTest, FragmentedAndCoalescedFramesAreHandledInOrder) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, EchoHandler(&calls));
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;
  std::uint8_t type = 0;
  std::vector<char> body;

  // 1) 分片：一个 legacy SQL 帧按 5 + 7 + 3 + 剩余字节分次发送。
  int fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  const std::string frame =
      BuildWireFrame(kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT fragmented;"), 1, false));
  ASSERT_TRUE(SendAll(fd, frame.substr(0, 5)));
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(SendAll(fd, frame.substr(5, 7)));
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(SendAll(fd, frame.substr(12, 3)));
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  ASSERT_TRUE(SendAll(fd, frame.substr(15)));
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  SqlReply reply;
  bool has_version_tail = true;
  ASSERT_TRUE(DecodeSqlReplyBody(body, &reply, &has_version_tail));
  EXPECT_FALSE(has_version_tail);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT fragmented;");
  CloseFd(fd);

  // 2) 合并发送：hello 帧 + v2 SQL 帧同一批到达 → 依次得到协议应答、SQL 应答。
  fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  const std::string coalesced =
      BuildWireFrame(kMsgProtocolHello, EncodeHelloRequest(1, 2)) +
      BuildWireFrame(kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT coalesced;"), 2, true));
  ASSERT_TRUE(SendAll(fd, coalesced));
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgProtocolReply);
  DecodedHelloReply hello_reply;
  ASSERT_TRUE(DecodeHelloReplyBody(body, &hello_reply));
  EXPECT_TRUE(hello_reply.ok) << hello_reply.error;
  ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
  ASSERT_EQ(type, kMsgSqlQueryReply);
  ASSERT_TRUE(DecodeSqlReplyBody(body, &reply, &has_version_tail));
  EXPECT_TRUE(has_version_tail);
  EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(reply.output, "echo:SELECT coalesced;");

  // 3) 流水线：同一连接一次写入两个 v2 SQL 帧 → 只允许一个在途帧，应答顺序与请求一致。
  const std::string pipelined =
      BuildWireFrame(kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT first;"), 2, true)) +
      BuildWireFrame(kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT second;"), 2, true));
  ASSERT_TRUE(SendAll(fd, pipelined));
  for (const std::string &expected : {"echo:SELECT first;", "echo:SELECT second;"}) {
    ASSERT_TRUE(RecvFrameRaw(fd, &type, &body));
    ASSERT_EQ(type, kMsgSqlQueryReply);
    ASSERT_TRUE(DecodeSqlReplyBody(body, &reply, &has_version_tail));
    EXPECT_TRUE(has_version_tail);
    EXPECT_EQ(reply.protocol_version, kSqlRpcProtocolVersionV2);
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(reply.output, expected);
  }
  CloseFd(fd);
  EXPECT_EQ(calls.load(), 4);
  server.Stop();
}

// ── 11) 超过 8 MiB 的单帧上限：替换为明确错误，连接保持可用 ─────────────────────

TEST(SqlIngressTest, OversizedHandlerReplyBecomesExplicitErrorAndKeepsConnection) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressServer server(port, [&calls](const SqlRequest &request) {
    calls.fetch_add(1);
    SqlReply reply;
    reply.success = true;
    if (request.sql == "SELECT huge;") {
      reply.output.assign(9U * 1024U * 1024U, 'x');  // > 8 MiB frame-body cap
    } else {
      reply.output = "small:" + request.sql;
    }
    return reply;
  });
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  TcpTransport client{std::vector<int>{port}};
  SqlReply huge_reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT huge;"), &huge_reply)) << huge_reply.error;
  EXPECT_FALSE(huge_reply.success);
  EXPECT_EQ(huge_reply.error, "sql reply too large\n");
  EXPECT_EQ(huge_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_TRUE(huge_reply.output.empty());
  // The oversized reply was replaced (not streamed partially): the same connection is still aligned and usable.
  SqlReply small_reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT small;"), &small_reply)) << small_reply.error;
  EXPECT_TRUE(small_reply.success);
  EXPECT_EQ(small_reply.output, "small:SELECT small;");
  EXPECT_EQ(calls.load(), 2);
  EXPECT_EQ(server.BusyCount(), 0U);
  server.Stop();
}

#endif  // defined(__linux__)

}  // namespace bustub::replication
