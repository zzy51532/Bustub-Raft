//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// metrics_test.cpp
//
// P1：指标与健康检查。
//   1) /metrics 能抓到 raft_/tcp_/wal_ 指标；
//   2) /healthz 永远 200，/readyz 在有 leader 后变 200；
//   3) Propose 之后 raft_appends_total 增长、延迟直方图有样本；
//   4) 配置文件能解析、未知 key 报错。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/config.h"
#include "replication/http_server.h"
#include "replication/metrics.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto TempPath(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_metrics_test";
  std::filesystem::create_directories(dir);
  const auto path = dir / name;
  std::filesystem::remove(path);
  return path.string();
}

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

#if !defined(_WIN32)
/** 极简 HTTP GET：返回响应体；失败返回空串。 */
auto HttpGet(int port, const std::string &path, int *status) -> std::string {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return "";
  }
  timeval timeout{2, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return "";
  }
  const std::string request = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);

  std::string response;
  char buffer[4096];
  while (true) {
    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
    if (n <= 0) {
      break;
    }
    response.append(buffer, static_cast<std::size_t>(n));
  }
  ::close(fd);
  const auto header_end = response.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return "";
  }
  if (status != nullptr) {
    *status = response.find(" 200 ") != std::string::npos ? 200 : 503;
  }
  return response.substr(header_end + 4);
}
#endif

}  // namespace

TEST(MetricsTest, ConfigParsesKnownKeysAndRejectsUnknown) {
  const auto path = TempPath("replication.conf");
  {
    std::ofstream out(path);
    out << "# node config\n"
        << "node_id = 2\n"
        << "port = 7002\n"
        << "peers = 0:7000,1:7001,2:7002\n"
        << "wal = /tmp/wal-2.log\n"
        << "metrics_port = 9100\n"
        << "election_timeout_ms = 250\n";
  }
  ReplicaConfig config;
  std::string error;
  ASSERT_TRUE(config.LoadFromFile(path, &error)) << error;
  EXPECT_EQ(config.node_id, 2);
  EXPECT_EQ(config.port, 7002);
  ASSERT_EQ(config.peers.size(), 3U);
  EXPECT_EQ(config.peers[1], 7001);
  EXPECT_EQ(config.metrics_port, 9100);
  EXPECT_EQ(config.election_timeout_ms, 250);

  const auto bad_path = TempPath("bad.conf");
  {
    std::ofstream out(bad_path);
    out << "typo_key = 1\n";
  }
  ReplicaConfig bad;
  EXPECT_FALSE(bad.LoadFromFile(bad_path, &error));
  EXPECT_NE(error.find("unknown config key"), std::string::npos);
}

#if !defined(_WIN32)

TEST(MetricsTest, HttpEndpointsAndCounters) {
  const int node_port = PickFreePort(18901);
  const int metrics_port = PickFreePort(18951);
  ASSERT_GT(node_port, 0);
  ASSERT_GT(metrics_port, 0);

  MetricsRegistry registry;
  TcpTransport transport{std::vector<int>{node_port}};
  KvStateMachine state_machine;
  // P4b：装配走 ReplicaTestEnv（ReplicaBuilder）：SetStateMachine/SetClusterPorts/SetTransport/
  // 超时参数/SetMetrics 全部变成 Config 字段 + With*。
  ReplicaTestEnv env{0, node_port};
  env.Config().peers = std::vector<int>{node_port};
  env.Config().election_timeout_ms = 200;
  env.Config().heartbeat_ms = 50;
  env.WithStateMachine(&state_machine).WithTransport(&transport).WithMetrics(&registry);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());
  server.StartRaft();

  HttpServer http{metrics_port};
  http.Route("/metrics", [&registry]() { return HttpResponse{200, registry.Render()}; });
  http.Route("/healthz", []() { return HttpResponse{200, "ok\n"}; });
  http.Route("/readyz", [&server]() {
    const bool ready = server.LeaderId() >= 0;
    return HttpResponse{ready ? 200 : 503, ready ? "ready\n" : "no leader\n"};
  });
  std::string http_error;
  ASSERT_TRUE(http.Start(&http_error)) << http_error;

  // 等单节点选主 + ready。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  int ready_status = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto body = HttpGet(metrics_port, "/readyz", &ready_status);
    if (ready_status == 200) {
      EXPECT_EQ(body, "ready\n");
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_EQ(ready_status, 200) << "单节点应该很快 ready";

  int health_status = 0;
  EXPECT_EQ(HttpGet(metrics_port, "/healthz", &health_status), "ok\n");
  EXPECT_EQ(health_status, 200);

  // 提交 5 条，appends_total 要涨。
  for (int i = 1; i <= 5; i++) {
    ProposeReply reply;
    ASSERT_TRUE(transport.Propose(0, "v" + std::to_string(i), i, &reply)) << "propose " << i;
    ASSERT_TRUE(reply.success);
  }

  int metrics_status = 0;
  const auto body = HttpGet(metrics_port, "/metrics", &metrics_status);
  EXPECT_EQ(metrics_status, 200);
  EXPECT_NE(body.find("raft_term{node=\"0\"}"), std::string::npos) << body;
  EXPECT_NE(body.find("raft_role{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_appends_total{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_propose_latency_seconds_count{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("tcp_connections{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("wal_fsync_total{node=\"0\"}"), std::string::npos);
  // U11 新增：apply lag / RPC 指标 / WAL append / propose 失败计数。
  EXPECT_NE(body.find("raft_apply_lag{node=\"0\"}"), std::string::npos) << body;
  EXPECT_NE(body.find("raft_rpc_requests_total{node=\"0\",type=\"propose\"}"), std::string::npos) << body;
  EXPECT_NE(body.find("raft_rpc_errors_total{node=\"0\",type=\"propose\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_rpc_latency_seconds_count{node=\"0\",type=\"propose\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_wal_append_seconds_count{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_snapshot_send_seconds_count{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_propose_failures_total{node=\"0\"}"), std::string::npos);
  // lease 指标即使默认关闭也应可观测（valid=0，counter=0）。
  EXPECT_NE(body.find("raft_lease_valid{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_lease_renewals_total{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_lease_reads_total{node=\"0\"}"), std::string::npos);
  EXPECT_NE(body.find("raft_readindex_fallbacks_total{node=\"0\"}"), std::string::npos);

  // RPC calls 至少等于 5（本测试调了 5 次 Propose）。
  const auto rpc_pos = body.find("raft_rpc_requests_total{node=\"0\",type=\"propose\"} ");
  ASSERT_NE(rpc_pos, std::string::npos);
  const auto rpc_value =
      std::stoull(body.substr(rpc_pos + std::string("raft_rpc_requests_total{node=\"0\",type=\"propose\"} ").size()));
  EXPECT_GE(rpc_value, 5U);

  // apply lag 在状态机追上后应为 0。
  const auto lag_pos = body.find("raft_apply_lag{node=\"0\"} ");
  ASSERT_NE(lag_pos, std::string::npos);
  EXPECT_EQ(body.substr(lag_pos + std::string("raft_apply_lag{node=\"0\"} ").size(), 2), "0\n");

  // 计数至少是 5（warmup 不需要，这里只提交了 5 条）。
  const auto pos = body.find("raft_appends_total{node=\"0\"} ");
  ASSERT_NE(pos, std::string::npos);
  const auto value = std::stoull(body.substr(pos + std::string("raft_appends_total{node=\"0\"} ").size()));
  EXPECT_GE(value, 5U);

  server.StopRaft();
  http.Stop();
}

#endif

#if !defined(_WIN32)
TEST(MetricsTest, RpcScopeCountsFailuresPerType) {
  // 端口 1 上没有服务：RPC 会快速失败，正好覆盖 RpcScope 的失败计数与延迟统计。
  TcpTransport transport{std::vector<int>{1}};
  ProposeReply propose_reply;
  EXPECT_FALSE(transport.Propose(0, "x", 1, &propose_reply));
  QueryRequest query_request;
  query_request.key = "k";
  QueryReply query_reply;
  EXPECT_FALSE(transport.Query(0, query_request, &query_reply));
  RequestVoteRequest vote_request;
  RequestVoteReply vote_reply;
  EXPECT_FALSE(transport.RequestVote(0, vote_request, &vote_reply));

  EXPECT_EQ(transport.RpcCalls(RpcKind::kPropose), 1U);
  EXPECT_EQ(transport.RpcErrors(RpcKind::kPropose), 1U);
  EXPECT_EQ(transport.RpcErrors(RpcKind::kQuery), 1U);
  EXPECT_EQ(transport.RpcErrors(RpcKind::kVote), 1U);
  ASSERT_NE(transport.RpcLatency(RpcKind::kPropose), nullptr);
  EXPECT_EQ(transport.RpcLatency(RpcKind::kPropose)->Count(), 1U);
  EXPECT_NE(transport.RpcCallsCounter(RpcKind::kPropose), nullptr);
  EXPECT_NE(transport.RpcErrorsCounter(RpcKind::kPropose), nullptr);
  EXPECT_EQ(transport.RpcCalls(RpcKind::kCount), 0U) << "越界 kind 应安全返回 0";
}
#endif

}  // namespace bustub::replication
