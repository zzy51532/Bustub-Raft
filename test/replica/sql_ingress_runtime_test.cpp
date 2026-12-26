//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_runtime_test.cpp
//
// Identification: test/replica/sql_ingress_runtime_test.cpp
//
// Phase 2B：SqlIngressServer 的线程/背压/超时/停机语义测试（真实 loopback TCP）。
//
// 覆盖：
//   - handler 卸载到 worker 池：慢 handler 占住一个 worker 时，第二个连接快速得到应答；
//   - 有界队列满：worker=1 + max_pending_tasks=1，多余请求快速得到 "sql ingress busy\n"
//     错误应答并关闭连接，不阻塞 reactor，慢请求完成后服务恢复；
//   - handler 在途时客户端断开：reactor 及时清理连接，迟到结果按 token 丢弃，服务保持健康；
//   - 连接数上限：超出 max_connections 的新连接收到 kBusy {1} 后关闭并计数；
//   - 读超时：空闲连接与半帧连接在 read_timeout_ms 后被关闭，不牵连同进程其它连接；
//   - Stop()：在途 200ms handler 时 Stop 仍很快返回；join reactor 与 worker 池；幂等；关完
//     所有客户端连接；fds/线程数回到基线；组件 Stop 后可重新 Start；
//   - Start 失败（端口占用/非法地址/非法端口）：不残留线程或 fd，失败后可重试成功。
//
// 仅 Linux（真实 epoll 入口）。
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>  // NOLINT
#include <cstdint>
#include <stdexcept>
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
}  // namespace

// ── 1) 慢 handler 不阻塞 reactor：快客户端在慢请求仍在执行时拿到应答 ───────────────

TEST(SqlIngressRuntimeTest, SlowHandlerIsOffloadedSoFastClientIsNotBlocked) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  ManualGate slow_gate;
  std::atomic<bool> slow_started{false};
  std::atomic<bool> slow_finished{false};
  std::atomic<int> slow_calls{0};
  SqlIngressOptions options;
  options.worker_threads = 2;
  SqlIngressServer server(
      port,
      [&](const SqlRequest &request) {
        if (request.sql == "SLOW;") {
          slow_calls.fetch_add(1);
          slow_started.store(true);
          slow_gate.WaitFor(std::chrono::milliseconds(3000));
          slow_finished.store(true);
          SqlReply reply;
          reply.success = true;
          reply.output = "slow-done";
          return reply;
        }
        SqlReply reply;
        reply.success = true;
        reply.output = "fast-done";
        return reply;
      },
      "", options);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  SqlReply slow_reply;
  bool slow_ok = false;
  ScopedThread slow_client([&] {
    TcpTransport client{std::vector<int>{port}};
    slow_ok = client.SqlQuery(0, MakeSqlRequest("SLOW;"), &slow_reply);
  });
  ASSERT_TRUE(WaitUntil([&] { return slow_started.load(); })) << "slow handler did not start";
  EXPECT_FALSE(slow_finished.load());

  TcpTransport fast_client{std::vector<int>{port}};
  const auto begin = std::chrono::steady_clock::now();
  SqlReply fast_reply;
  const bool fast_ok = fast_client.SqlQuery(0, MakeSqlRequest("FAST;"), &fast_reply);
  const auto fast_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
  EXPECT_TRUE(fast_ok) << fast_reply.error;
  EXPECT_TRUE(fast_reply.success);
  EXPECT_EQ(fast_reply.output, "fast-done");
  EXPECT_LT(fast_ms, 200) << "fast client waited for the slow handler: handler not offloaded?";
  EXPECT_FALSE(slow_finished.load()) << "fast client must not wait for the slow handler";
  EXPECT_EQ(slow_calls.load(), 1);

  slow_gate.Open();
  slow_client.Join();
  EXPECT_TRUE(slow_ok) << slow_reply.error;
  EXPECT_TRUE(slow_reply.success);
  EXPECT_EQ(slow_reply.output, "slow-done");
  EXPECT_TRUE(slow_finished.load());
  server.Stop();
}

// ── 2) 有界队列满：多余请求快速失败（busy 错误 + 关闭），不阻塞、可恢复 ────────────

TEST(SqlIngressRuntimeTest, QueueFullReturnsBusyReplyAndServerRecovers) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  ManualGate gate;
  std::atomic<int> slow_started{0};
  SqlIngressOptions options;
  options.worker_threads = 1;
  options.max_pending_tasks = 1;
  options.read_timeout_ms = 5000;
  options.write_timeout_ms = 5000;
  SqlIngressServer server(
      port,
      [&](const SqlRequest &request) {
        if (request.sql.rfind("SLOW", 0) == 0) {
          slow_started.fetch_add(1);
          gate.WaitFor(std::chrono::milliseconds(5000));
          SqlReply reply;
          reply.success = true;
          reply.output = "slow:" + request.sql;
          return reply;
        }
        SqlReply reply;
        reply.success = true;
        reply.output = "ok:" + request.sql;
        return reply;
      },
      "", options);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // 连接 1 占住唯一的 worker；连接 2 进入 pending 队列（容量 1）。
  SqlReply first_reply;
  bool first_ok = false;
  ScopedThread first_client([&] {
    TcpTransport client{std::vector<int>{port}};
    first_ok = client.SqlQuery(0, MakeSqlRequest("SLOW-1;"), &first_reply);
  });
  ASSERT_TRUE(WaitUntil([&] { return slow_started.load() == 1; })) << "first slow handler did not start";
  EXPECT_EQ(server.RunningHandlers(), 1U);
  SqlReply second_reply;
  bool second_ok = false;
  ScopedThread second_client([&] {
    TcpTransport client{std::vector<int>{port}};
    second_ok = client.SqlQuery(0, MakeSqlRequest("SLOW-2;"), &second_reply);
  });
  ASSERT_TRUE(WaitUntil([&] { return server.QueuedHandlerTasks() == 1U; })) << "second request was not queued";
  EXPECT_EQ(server.RunningHandlers(), 1U);

  // 连接 3（队列已满）必须快速得到错误应答并被关闭，handler 不会被调用。
  TcpTransport busy_client{std::vector<int>{port}};
  SqlReply busy_reply;
  ASSERT_TRUE(busy_client.SqlQuery(0, MakeSqlRequest("SELECT busy;"), &busy_reply)) << busy_reply.error;
  EXPECT_FALSE(busy_reply.success);
  EXPECT_EQ(busy_reply.error, "sql ingress busy\n");
  EXPECT_EQ(busy_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(server.BusyCount(), 1U);
  EXPECT_EQ(slow_started.load(), 1);
  EXPECT_EQ(server.QueuedHandlerTasks(), 1U);

  gate.Open();
  first_client.Join();
  second_client.Join();
  ASSERT_TRUE(first_ok) << first_reply.error;
  ASSERT_TRUE(second_ok) << second_reply.error;
  EXPECT_TRUE(first_reply.success);
  EXPECT_EQ(first_reply.output, "slow:SLOW-1;");
  EXPECT_TRUE(second_reply.success);
  EXPECT_EQ(second_reply.output, "slow:SLOW-2;");
  EXPECT_EQ(slow_started.load(), 2);

  // 队列与 worker 释放后服务恢复，新请求正常执行。
  TcpTransport after_client{std::vector<int>{port}};
  SqlReply after_reply;
  ASSERT_TRUE(after_client.SqlQuery(0, MakeSqlRequest("SELECT after;"), &after_reply)) << after_reply.error;
  EXPECT_TRUE(after_reply.success);
  EXPECT_EQ(after_reply.output, "ok:SELECT after;");
  EXPECT_EQ(server.BusyCount(), 1U);
  server.Stop();
}

// ── 3) handler 在途时客户端断开：连接及时清理，迟到结果被忽略，服务保持健康 ─────────

TEST(SqlIngressRuntimeTest, ClientDisconnectWhileHandlerRunsIsCleanedUp) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  ManualGate gate;
  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  SqlIngressServer server(port, [&](const SqlRequest &request) {
    if (request.sql == "SLOW-DISCONNECT;") {
      started.store(true);
      gate.WaitFor(std::chrono::milliseconds(3000));
      finished.store(true);
      SqlReply reply;
      reply.success = true;
      reply.output = "late-result";
      return reply;
    }
    SqlReply reply;
    reply.success = true;
    reply.output = "after-disconnect";
    return reply;
  });
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const int fd = ConnectTo(port);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(SendFrameRaw(fd, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SLOW-DISCONNECT;"), 1, false)));
  ASSERT_TRUE(WaitUntil([&] { return started.load(); })) << "slow handler did not start";
  ASSERT_EQ(server.ConnectionCount(), 1U);
  // Client goes away while the handler is still blocked in the worker pool.
  CloseFd(fd);
  ASSERT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; })) << "disconnect was not detected in flight";
  EXPECT_FALSE(finished.load());

  // Let the handler finish and post for the now-closed token: the late result must be ignored.
  gate.Open();
  ASSERT_TRUE(WaitUntil([&] { return finished.load(); }));
  TcpTransport next_client{std::vector<int>{port}};
  SqlReply next_reply;
  ASSERT_TRUE(next_client.SqlQuery(0, MakeSqlRequest("SELECT ok;"), &next_reply)) << next_reply.error;
  EXPECT_TRUE(next_reply.success);
  EXPECT_EQ(next_reply.output, "after-disconnect");
  EXPECT_TRUE(server.Running());
  EXPECT_EQ(server.ConnectionCount(), 1U);

  server.Stop();
  EXPECT_FALSE(server.Running());
  EXPECT_EQ(server.ConnectionCount(), 0U);
}

// ── 4) max_connections 背压：新连接尽力收到 kBusy{1} 后关闭并计数，槽位释放后恢复 ────

TEST(SqlIngressRuntimeTest, MaxConnectionsRejectsExcessWithBusyFrame) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressOptions options;
  options.max_connections = 1;
  options.read_timeout_ms = 5000;
  SqlIngressServer server(port, EchoHandler(&calls), "", options);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  const int idle = ConnectTo(port);
  ASSERT_GE(idle, 0);
  ASSERT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 1U; }));
  const int excess = ConnectTo(port);
  ASSERT_GE(excess, 0);
  std::uint8_t type = 0;
  std::vector<char> body;
  ASSERT_TRUE(RecvFrameRaw(excess, &type, &body)) << "excess connection should receive the kBusy frame";
  EXPECT_EQ(type, kMsgBusy);
  ASSERT_EQ(body.size(), 1U);
  EXPECT_EQ(static_cast<std::uint8_t>(body[0]), 1U);
  EXPECT_FALSE(RecvFrameRaw(excess, &type, &body)) << "kBusy rejection must be followed by close";
  CloseFd(excess);
  EXPECT_EQ(server.RejectedCount(), 1U);
  EXPECT_EQ(server.ConnectionCount(), 1U);

  // Release the single slot: the next connection is served normally.
  CloseFd(idle);
  ASSERT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; }));
  TcpTransport client{std::vector<int>{port}};
  SqlReply reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT allowed;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "echo:SELECT allowed;");
  EXPECT_EQ(calls.load(), 1);
  server.Stop();
}

// ── 5) 读超时：空闲连接和半帧连接都在 read_timeout_ms 后被关闭，不影响其它连接 ──────

TEST(SqlIngressRuntimeTest, ReadAndPartialFrameTimeoutsCloseIdleConnections) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressOptions options;
  options.worker_threads = 1;
  options.read_timeout_ms = 150;
  SqlIngressServer server(port, EchoHandler(&calls), "", options);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  // 空闲连接（accept 后一个字节都没有）：到期直接关闭。
  auto begin = std::chrono::steady_clock::now();
  const int idle = ConnectTo(port, 3000);
  ASSERT_GE(idle, 0);
  std::uint8_t type = 0;
  std::vector<char> body;
  EXPECT_FALSE(RecvFrameRaw(idle, &type, &body));
  auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
  EXPECT_GE(elapsed, 100);
  EXPECT_LT(elapsed, 2500);
  CloseFd(idle);

  // 半帧连接（只发了 5 字节帧头）：同样在固定读预算到期后关闭。
  begin = std::chrono::steady_clock::now();
  const int partial = ConnectTo(port, 3000);
  ASSERT_GE(partial, 0);
  const std::string frame =
      BuildWireFrame(kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SELECT stalled;"), 1, false));
  ASSERT_TRUE(SendAll(partial, frame.substr(0, 5)));
  EXPECT_FALSE(RecvFrameRaw(partial, &type, &body));
  elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
  EXPECT_GE(elapsed, 100);
  EXPECT_LT(elapsed, 2500);
  CloseFd(partial);
  EXPECT_TRUE(WaitUntil([&] { return server.ConnectionCount() == 0U; }));
  EXPECT_EQ(calls.load(), 0);

  // Server still accepts and serves a normal client after idle/partial timeouts.
  TcpTransport client{std::vector<int>{port}};
  SqlReply reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT fine;"), &reply)) << reply.error;
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(calls.load(), 1);
  server.Stop();
}

// ── 6) Stop：在途 200ms handler 时仍快速返回；幂等；连接关闭；无 fd/线程泄漏；可重启 ──

TEST(SqlIngressRuntimeTest, StopIsBoundedWithSlowHandlerAndRestartWorks) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  const std::size_t fds_before = CountOpenFds();
  const std::size_t threads_before = CountThreads();
  {
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::atomic<int> calls{0};
    SqlIngressServer server(port, [&](const SqlRequest &request) {
      calls.fetch_add(1);
      if (request.sql == "SLOW;") {
        started.store(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        finished.store(true);
        SqlReply reply;
        reply.success = true;
        reply.output = "slow-done";
        return reply;
      }
      SqlReply reply;
      reply.success = true;
      reply.output = "echo:" + request.sql;
      return reply;
    });
    std::string error;
    ASSERT_TRUE(server.Start(&error)) << error;

    const int fd = ConnectTo(port, 3000);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(SendFrameRaw(fd, kMsgSqlQuery, EncodeSqlRequestBody(MakeSqlRequest("SLOW;"), 1, false)));
    ASSERT_TRUE(WaitUntil([&] { return started.load(); })) << "slow handler did not start";

    // Stop() waits for the running handler (≈200ms), not for any read/write timeout (default 3000ms).
    const auto begin = std::chrono::steady_clock::now();
    server.Stop();
    const auto stop_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
    EXPECT_LT(stop_ms, 1000);
    EXPECT_TRUE(finished.load());
    EXPECT_FALSE(server.Running());
    EXPECT_EQ(server.ConnectionCount(), 0U);
    EXPECT_EQ(server.RunningHandlers(), 0U);
    EXPECT_EQ(server.QueuedHandlerTasks(), 0U);
    // In-flight client connection is closed by Stop().
    std::uint8_t type = 0;
    std::vector<char> body;
    EXPECT_FALSE(RecvFrameRaw(fd, &type, &body));
    CloseFd(fd);
    server.Stop();  // idempotent
    EXPECT_FALSE(server.Running());

    // The same component can be started again after Stop(); queued/completed state is clean.
    ASSERT_TRUE(server.Start(&error)) << error;
    EXPECT_TRUE(server.Running());
    TcpTransport client{std::vector<int>{port}};
    SqlReply reply;
    ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT again;"), &reply)) << reply.error;
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(reply.output, "echo:SELECT again;");
    EXPECT_EQ(calls.load(), 2);
    const auto second_begin = std::chrono::steady_clock::now();
    server.Stop();
    const auto second_stop_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - second_begin).count();
    EXPECT_LT(second_stop_ms, 1000);
    EXPECT_FALSE(server.Running());
  }
  EXPECT_EQ(CountOpenFds(), fds_before) << "listener/epoll/eventfd/connection fds leaked";
  EXPECT_EQ(CountThreads(), threads_before) << "reactor or worker threads leaked";
}

// ── 7) Start 失败（端口占用/非法地址/非法端口）：无残留、可重试成功 ──────────────────

TEST(SqlIngressRuntimeTest, StartFailuresLeaveNoThreadsOrFdsAndCanRetry) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  const std::size_t fds_baseline = CountOpenFds();
  const std::size_t threads_baseline = CountThreads();
  const int blocker = ListenLoopback(port);
  ASSERT_GE(blocker, 0);
  std::atomic<int> calls{0};
  {
    SqlIngressServer server(port, EchoHandler(&calls));
    std::string error;
    EXPECT_FALSE(server.Start(&error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(server.Running());
    EXPECT_EQ(server.ConnectionCount(), 0U);
    EXPECT_EQ(CountOpenFds(), fds_baseline + 1U) << "failed Start leaked descriptors";
    EXPECT_EQ(CountThreads(), threads_baseline) << "failed Start leaked threads";
    server.Stop();  // safe after failed Start
    EXPECT_FALSE(server.Running());

    // Free the port and retry the same component: Start() must now succeed.
    CloseFd(blocker);
    ASSERT_TRUE(server.Start(&error)) << error;
    EXPECT_TRUE(server.Running());
    TcpTransport client{std::vector<int>{port}};
    SqlReply reply;
    ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT retry;"), &reply)) << reply.error;
    EXPECT_TRUE(reply.success);
    EXPECT_EQ(reply.output, "echo:SELECT retry;");
    server.Stop();
  }
  EXPECT_EQ(CountOpenFds(), fds_baseline);

  // Invalid bind address and invalid port are rejected before any thread/fd is created.
  SqlIngressOptions bad_options;
  bad_options.bind_address = "not-an-ip";
  SqlIngressServer bad_bind(PickFreePort(), EchoHandler(&calls), "", bad_options);
  std::string error;
  EXPECT_FALSE(bad_bind.Start(&error));
  EXPECT_NE(error.find("bind address"), std::string::npos) << error;
  EXPECT_FALSE(bad_bind.Running());
  bad_bind.Stop();
  SqlIngressServer bad_port(0, EchoHandler(&calls));
  EXPECT_FALSE(bad_port.Start(&error));
  EXPECT_NE(error.find("invalid sql ingress port"), std::string::npos) << error;
  EXPECT_FALSE(bad_port.Running());
  bad_port.Stop();
  EXPECT_EQ(CountOpenFds(), fds_baseline);
  EXPECT_EQ(CountThreads(), threads_baseline);
}

// ── 8) handler 抛异常：回固定错误应答，worker 存活且同一连接可继续查询 ──────────────

TEST(SqlIngressRuntimeTest, HandlerExceptionBecomesErrorReplyAndWorkerSurvives) {
  const int port = PickFreePort();
  ASSERT_GT(port, 0);
  std::atomic<int> calls{0};
  SqlIngressOptions options;
  options.worker_threads = 1;  // 唯一 worker 必须能从异常中恢复
  SqlIngressServer server(
      port,
      [&calls](const SqlRequest &request) {
        calls.fetch_add(1);
        if (request.sql == "THROW;") {
          throw std::runtime_error("intentional handler failure");
        }
        SqlReply reply;
        reply.success = true;
        reply.output = "echo:" + request.sql;
        return reply;
      },
      "", options);
  std::string error;
  ASSERT_TRUE(server.Start(&error)) << error;

  TcpTransport client{std::vector<int>{port}};
  SqlReply thrown_reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("THROW;"), &thrown_reply)) << thrown_reply.error;
  EXPECT_FALSE(thrown_reply.success);
  EXPECT_EQ(thrown_reply.error, "sql ingress handler error\n");
  EXPECT_EQ(thrown_reply.protocol_version, kSqlRpcProtocolVersionV2);

  // The single worker survived the exception and the same connection is still usable.
  SqlReply ok_reply;
  ASSERT_TRUE(client.SqlQuery(0, MakeSqlRequest("SELECT after-throw;"), &ok_reply)) << ok_reply.error;
  EXPECT_TRUE(ok_reply.success);
  EXPECT_EQ(ok_reply.output, "echo:SELECT after-throw;");
  EXPECT_EQ(ok_reply.protocol_version, kSqlRpcProtocolVersionV2);
  EXPECT_EQ(calls.load(), 2);
  EXPECT_TRUE(server.Running());
  server.Stop();
}

#endif  // defined(__linux__)

}  // namespace bustub::replication
