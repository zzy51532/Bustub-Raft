//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_replica_test.cpp
//
// Identification: test/replica/sql_ingress_replica_test.cpp
//
// Phase 2B：SqlIngressServer 与 ReplicaServer/ReplicaBuilder 的集成 + 配置测试。
//
// 覆盖：
//   - ReplicaConfig 默认值（sql_ingress_port=0 / workers=4）、LoadFromFile 解析两个新 key；
//     ValidateConfig 的端口区间、与主端口冲突、worker 区间规则；
//   - ReplicaTestEnv（ReplicaBuilder 装配）配置 sql_ingress_port 后：真实 TcpTransport 走入口
//     SQL 请求到达注入的 handler（v2 协商、allow_follower_read 绕过 leader gating），主端口
//     同时保持原有 SQL 服务；auth_token 同时覆盖入口与主端口；Shutdown 后两个监听都关闭；
//   - ingress 端口被占用 → ReplicaServer::Start() 失败且回滚主监听（kStopped 可重试）→
//     释放端口后同一 ReplicaServer 重试 Start 成功，两端口均可用；
//   - 默认 sql_ingress_port=0：Start 只启动原有主监听（线程数 +1），不创建入口线程。
//
// 配置测试跨平台；ReplicaServer 集成用例仅 Linux（epoll 入口）。
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "replication/config.h"
#include "replication/startup.h"
#include "replication/tcp_transport.h"

#if defined(__linux__)
#include "../support/replica_test_env.h"
#include "sql_ingress_test_util.h"
#endif

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_sql_ingress_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

void WriteFile(const std::string &path, const std::string &content) {
  std::ofstream out(path);
  out << content;
}

auto HasError(const ConfigCheck &check, const std::string &needle) -> bool {
  for (const auto &error : check.errors) {
    if (error.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

/** 最小合法（无目录副作用）配置：仅用于 ValidateConfig。 */
auto MakeMinimalConfig() -> ReplicaConfig {
  ReplicaConfig config;
  config.node_id = 0;
  config.port = 29100;
  config.state_machine = "kv";
  return config;
}

}  // namespace

// ── 配置：默认值与 LoadFromFile 解析 ──────────────────────────────────────────

TEST(SqlIngressReplicaTest, ConfigDefaultsAndFileKeys) {
  const ReplicaConfig defaults;
  EXPECT_EQ(defaults.sql_ingress_port, 0) << "SQL ingress must be opt-in (default disabled)";
  EXPECT_EQ(defaults.sql_ingress_workers, 4);

  const auto dir = TempDir("config-keys");
  const auto with_keys = (std::filesystem::path(dir) / "ingress.conf").string();
  WriteFile(with_keys,
            "# sql ingress keys\n"
            "node_id = 1\n"
            "port = 29110\n"
            "sql_ingress_port = 29111\n"
            "sql_ingress_workers = 6\n");
  ReplicaConfig loaded;
  std::string error;
  ASSERT_TRUE(loaded.LoadFromFile(with_keys, &error)) << error;
  EXPECT_TRUE(error.empty());
  EXPECT_EQ(loaded.node_id, 1);
  EXPECT_EQ(loaded.port, 29110);
  EXPECT_EQ(loaded.sql_ingress_port, 29111);
  EXPECT_EQ(loaded.sql_ingress_workers, 6);

  // 未写新 key 的旧配置文件：两个字段保持默认（0 = 关闭 / 4 个 worker）。
  const auto legacy = (std::filesystem::path(dir) / "legacy.conf").string();
  WriteFile(legacy, "node_id = 2\nport = 29120\nstate_machine = kv\n");
  // LoadFromFile 直接写入已有对象字段（不重置）；验证缺省即默认必须用新对象。
  ReplicaConfig fresh;
  ASSERT_TRUE(fresh.LoadFromFile(legacy, &error)) << error;
  EXPECT_EQ(fresh.node_id, 2);
  EXPECT_EQ(fresh.port, 29120);
  EXPECT_EQ(fresh.sql_ingress_port, 0);
  EXPECT_EQ(fresh.sql_ingress_workers, 4);
}

// ── 配置校验：端口范围/与主端口冲突/worker 范围 ──────────────────────────────

TEST(SqlIngressReplicaTest, ValidateConfigChecksSqlIngress) {
  {
    auto config = MakeMinimalConfig();
    const auto check = ValidateConfig(config);
    EXPECT_TRUE(check.Ok()) << (check.errors.empty() ? "" : check.errors.front());
  }
  {
    auto config = MakeMinimalConfig();
    config.sql_ingress_port = 29101;
    config.sql_ingress_workers = 4;
    const auto check = ValidateConfig(config);
    EXPECT_TRUE(check.Ok()) << (check.errors.empty() ? "" : check.errors.front());
  }
  // 合法边界：worker 1 / 64，端口 1 / 65535。
  for (const int workers : {1, 64}) {
    for (const int port : {1, 65535}) {
      SCOPED_TRACE("workers=" + std::to_string(workers) + " port=" + std::to_string(port));
      auto config = MakeMinimalConfig();
      config.sql_ingress_port = port;
      config.sql_ingress_workers = workers;
      EXPECT_TRUE(ValidateConfig(config).Ok());
    }
  }
  // 与主端口冲突。
  {
    auto config = MakeMinimalConfig();
    config.sql_ingress_port = config.port;
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "sql_ingress_port must differ from the raft port"));
  }
  // 端口越界。
  for (const int port : {-1, 65536, 70000}) {
    SCOPED_TRACE("port=" + std::to_string(port));
    auto config = MakeMinimalConfig();
    config.sql_ingress_port = port;
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "sql_ingress_port must be in 0..65535"));
  }
  // worker 越界。
  for (const int workers : {-1, 0, 65, 100}) {
    SCOPED_TRACE("workers=" + std::to_string(workers));
    auto config = MakeMinimalConfig();
    config.sql_ingress_port = 29101;
    config.sql_ingress_workers = workers;
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "sql_ingress_workers must be in 1..64"));
  }
}

#if defined(__linux__)

namespace {
using namespace sql_ingress_test;

auto MakeIngressEnv(int main_port, int ingress_port, int workers, std::atomic<int> *calls, std::string auth_token = {})
    -> std::unique_ptr<replica::test::ReplicaTestEnv> {
  auto env = std::make_unique<replica::test::ReplicaTestEnv>(0, main_port);
  env->WithStartRaft(false);
  env->Config().sql_ingress_port = ingress_port;
  env->Config().sql_ingress_workers = workers;
  env->Config().auth_token = std::move(auth_token);
  env->WithSqlHandler([calls](const SqlRequest &request) {
    calls->fetch_add(1);
    SqlReply reply;
    reply.success = true;
    reply.term = 11;
    reply.leader_id = 0;
    reply.output = "handler:" + request.sql;
    return reply;
  });
  return env;
}
}  // namespace

// ── 集成：Builder 装配的 ReplicaServer 在入口端口服务 SQL，同时主端口保持可用 ─────────

TEST(SqlIngressReplicaTest, ReplicaServerServesIngressAndMainPort) {
  const int main_port = PickFreePort();
  const int ingress_port = PickFreePort();
  ASSERT_GT(main_port, 0);
  ASSERT_GT(ingress_port, 0);
  ASSERT_NE(main_port, ingress_port);
  std::atomic<int> calls{0};
  auto env = MakeIngressEnv(main_port, ingress_port, 2, &calls);
  ASSERT_TRUE(env->Build()) << env->Error();
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  // Ingress port: real SQL client protocol (hello → v2) reaches ReplicaServer::HandleSql → handler.
  TcpTransport ingress_client{std::vector<int>{ingress_port}};
  SqlReply ingress_reply;
  ASSERT_TRUE(ingress_client.SqlQuery(0, MakeSqlRequest("SELECT ingress;"), &ingress_reply)) << ingress_reply.error;
  EXPECT_TRUE(ingress_reply.success);
  EXPECT_EQ(ingress_reply.term, 11);
  EXPECT_EQ(ingress_reply.output, "handler:SELECT ingress;");
  EXPECT_EQ(ingress_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(calls.load(), 1);

  // The existing main listener/Raft port keeps serving SQL with unchanged behavior/encoding.
  TcpTransport main_client{std::vector<int>{main_port}};
  SqlReply main_reply;
  ASSERT_TRUE(main_client.SqlQuery(0, MakeSqlRequest("SELECT main;"), &main_reply)) << main_reply.error;
  EXPECT_TRUE(main_reply.success);
  EXPECT_EQ(main_reply.term, 11);
  EXPECT_EQ(main_reply.output, "handler:SELECT main;");
  EXPECT_EQ(main_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(calls.load(), 2);

  // Shutdown stops both listeners (the ingress reactor/pool are joined by ReplicaServer::Stop).
  server.Shutdown();
  EXPECT_EQ(calls.load(), 2);
  EXPECT_LT(ConnectTo(ingress_port, 200), 0) << "SQL ingress listener must be closed after Shutdown";
  EXPECT_LT(ConnectTo(main_port, 200), 0) << "main listener must be closed after Shutdown";
  // Idempotent teardown (env destructor calls Shutdown again).
  server.Shutdown();
  EXPECT_EQ(calls.load(), 2);
}

// ── 集成：auth_token 同时作用于入口与主端口 ────────────────────────────────────

TEST(SqlIngressReplicaTest, ReplicaServerPropagatesAuthTokenToIngress) {
  const int main_port = PickFreePort();
  const int ingress_port = PickFreePort();
  ASSERT_GT(main_port, 0);
  ASSERT_GT(ingress_port, 0);
  ASSERT_NE(main_port, ingress_port);
  std::atomic<int> calls{0};
  auto env = MakeIngressEnv(main_port, ingress_port, 2, &calls, "ingress-secret");
  ASSERT_TRUE(env->Build()) << env->Error();
  auto &server = env->Server();
  ASSERT_TRUE(server.Start());

  // No token on the ingress port: rejected before reaching the handler.
  TcpTransport denied{std::vector<int>{ingress_port}};
  SqlReply denied_reply;
  EXPECT_FALSE(denied.SqlQuery(0, MakeSqlRequest("SELECT denied;"), &denied_reply));
  EXPECT_EQ(calls.load(), 0);

  // Correct token via TcpTransport (sends kAuth first) works on the ingress port.
  TcpTransport ingress_client{std::vector<int>{ingress_port}};
  ingress_client.SetAuthToken("ingress-secret");
  SqlReply ingress_reply;
  ASSERT_TRUE(ingress_client.SqlQuery(0, MakeSqlRequest("SELECT auth-ingress;"), &ingress_reply))
      << ingress_reply.error;
  EXPECT_TRUE(ingress_reply.success);
  EXPECT_EQ(ingress_reply.output, "handler:SELECT auth-ingress;");
  EXPECT_EQ(ingress_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(calls.load(), 1);

  // Main port uses the same token (unchanged main-path auth).
  TcpTransport main_client{std::vector<int>{main_port}};
  main_client.SetAuthToken("ingress-secret");
  SqlReply main_reply;
  ASSERT_TRUE(main_client.SqlQuery(0, MakeSqlRequest("SELECT auth-main;"), &main_reply)) << main_reply.error;
  EXPECT_TRUE(main_reply.success);
  EXPECT_EQ(main_reply.output, "handler:SELECT auth-main;");
  EXPECT_EQ(calls.load(), 2);
  server.Shutdown();
  EXPECT_EQ(calls.load(), 2);
}

// ── 集成：ingress 端口被占用 → Start 回滚主监听（kStopped 可重试）──────────────────

TEST(SqlIngressReplicaTest, IngressStartFailureRollsBackMainListenerAndRetrySucceeds) {
  const int main_port = PickFreePort();
  const int ingress_port = PickFreePort();
  ASSERT_GT(main_port, 0);
  ASSERT_GT(ingress_port, 0);
  ASSERT_NE(main_port, ingress_port);
  const int blocker = ListenLoopback(ingress_port);
  ASSERT_GE(blocker, 0);
  std::atomic<int> calls{0};
  auto env = MakeIngressEnv(main_port, ingress_port, 2, &calls);
  ASSERT_TRUE(env->Build()) << env->Error();
  auto &server = env->Server();

  // Ingress bind fails (port occupied) → Start returns false and must roll back the main listener.
  EXPECT_FALSE(server.Start());
  EXPECT_LT(ConnectTo(main_port, 200), 0) << "main listener must not remain bound after ingress Start failure";

  // Existing lifecycle contract: failed Start returns to kStopped and may be retried with the same server.
  CloseFd(blocker);
  ASSERT_TRUE(server.Start());
  TcpTransport ingress_client{std::vector<int>{ingress_port}};
  SqlReply ingress_reply;
  ASSERT_TRUE(ingress_client.SqlQuery(0, MakeSqlRequest("SELECT retry-ingress;"), &ingress_reply))
      << ingress_reply.error;
  EXPECT_TRUE(ingress_reply.success);
  EXPECT_EQ(ingress_reply.output, "handler:SELECT retry-ingress;");
  TcpTransport main_client{std::vector<int>{main_port}};
  SqlReply main_reply;
  ASSERT_TRUE(main_client.SqlQuery(0, MakeSqlRequest("SELECT retry-main;"), &main_reply)) << main_reply.error;
  EXPECT_TRUE(main_reply.success);
  EXPECT_EQ(calls.load(), 2);
  server.Shutdown();
}

// ── 集成：默认 sql_ingress_port=0 → 只起原有主监听，不创建入口线程 ──────────────────

TEST(SqlIngressReplicaTest, DefaultConfigStartsOnlyTheMainListener) {
  const int main_port = PickFreePort();
  ASSERT_GT(main_port, 0);
  const std::size_t threads_before_env = CountThreads();
  std::atomic<int> calls{0};
  replica::test::ReplicaTestEnv env{0, main_port};
  env.WithStartRaft(false);
  env.WithSqlHandler([&calls](const SqlRequest &request) {
    calls.fetch_add(1);
    SqlReply reply;
    reply.success = true;
    reply.output = "main:" + request.sql;
    return reply;
  });
  ASSERT_EQ(env.Config().sql_ingress_port, 0);
  ASSERT_EQ(env.Config().sql_ingress_workers, 4);
  ASSERT_TRUE(env.Build()) << env.Error();
  const std::size_t threads_before_start = CountThreads();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());
  // Without sql_ingress_port only the original accept/serve thread is created (no reactor/worker pool).
  EXPECT_EQ(CountThreads(), threads_before_start + 1U);

  TcpTransport main_client{std::vector<int>{main_port}};
  SqlReply reply;
  ASSERT_TRUE(main_client.SqlQuery(0, MakeSqlRequest("SELECT default;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "main:SELECT default;");
  EXPECT_EQ(calls.load(), 1);

  server.Shutdown();
  // Shutdown also joins the WAL writer thread started by recovery during Build, so only the test main remains.
  EXPECT_EQ(CountThreads(), threads_before_env);
  EXPECT_LT(ConnectTo(main_port, 200), 0);
}

#endif  // defined(__linux__)

}  // namespace bustub::replication
