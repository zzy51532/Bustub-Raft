//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// auth_test.cpp
//
// Identification: test/recovery/auth_test.cpp
//
// 安全最小集回归：
//   1) 配置 --auth-token 后，正确 token 的客户端可以正常 RPC；
//   2) 不带 token / token 错误时连接被拒绝（RPC 返回 false）。
//
// POSIX-only：与其它真实 socket 集群测试保持一致。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/tcp_transport.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 60; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

}  // namespace

TEST(AuthTest, TokenHandshakeAcceptsCorrectAndRejectsMissingOrWrong) {
  const int port = PickFreePort(27300);
  ASSERT_GT(port, 0);
  const std::vector<int> ports{port};

  TcpTransport server_transport{ports};
  server_transport.SetAuthToken("s3cret");
  // P4b：装配走 ReplicaTestEnv（ReplicaBuilder）：20 个配置 setter 全部变成
  // ReplicaConfig 字段 / With*（auth_token / peers / transport / 超时参数）。
  ReplicaTestEnv env{0, port};
  env.Config().peers = ports;
  env.Config().auth_token = "s3cret";
  env.Config().election_timeout_ms = 100;
  env.Config().heartbeat_ms = 30;
  env.WithTransport(&server_transport);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());
  server.StartRaft();

  TcpTransport good{ports};
  good.SetAuthToken("s3cret");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  bool leader = false;
  while (std::chrono::steady_clock::now() < deadline) {
    ReplicaStats stats;
    if (good.QueryStats(0, &stats) && stats.role == static_cast<int>(Role::LEADER)) {
      leader = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(leader) << "带正确 token 的客户端应能查到 leader";

  ProposeReply reply;
  ASSERT_TRUE(good.Propose(0, "k=v", 1, &reply));
  EXPECT_TRUE(reply.success);

  TcpTransport missing{ports};
  ProposeReply missing_reply;
  EXPECT_FALSE(missing.Propose(0, "k=v", 2, &missing_reply)) << "不带 token 必须被拒绝";

  TcpTransport wrong{ports};
  wrong.SetAuthToken("wrong");
  ProposeReply wrong_reply;
  EXPECT_FALSE(wrong.Propose(0, "k=v", 3, &wrong_reply)) << "错误 token 必须被拒绝";

  server.StopRaft();
  server.Stop();
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
