//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s4_lifecycle_regression_test.cpp
//
// Identification: test/replica/s4_lifecycle_regression_test.cpp
//
// S4-B0-1（T05T）：把 doc19 §11.1 / doc13 §5.2 要求的 T05 验收用例落成仓库内回归测试。
// 只调用既有公共 API 校验生命周期/锁序语义，不改 Raft 行为：
//   T-LK-01 / T-14 : HTTP /metrics 持续 scrape 与 SetMetrics 并发（B1 ABBA 回归，deadline 判挂起）
//   T-11           : blackhole peer + inflight Propose 时 Shutdown() ≤ 2s
//   T-12           : 二次 Start 返回 false、Stop/Shutdown 幂等、Shutdown 后 RPC 秒失败
//   T-LK-06        : 并发 Stop()/StartRaft() 不 terminate；worker 线程内 Shutdown() 被拒绝
//   C3（A-25）     : 运行期 setter 只打 warning、不改行为（C15-8 配置冻结）
//
// 凡"缺陷时表现为挂起"的用例都带 watchdog：到 deadline 未完成直接打印现场并 abort，
// 让 ctest / `timeout 60` 判红，而不是把 CI 卡死。
// T-LK-06 子用例③（运行期 setter × 并发 RPC 的 TSan 级配置冻结）按 doc15 §8.5 仍归
// S4b/T08，本文件不启用（当前预期红，不能作为门禁）。
//
// 平台差异（S7 补）：Shutdown()/Stop() 要 join 阻塞在 recv() 上的 worker 线程，而连接 socket 的
// 收发超时是 tcp_transport.cpp 的 kSocketTimeoutMs=3000ms。Linux 上 shutdown(SHUT_RDWR)/close 会
// 立即唤醒阻塞 recv；Windows 上同样路径要等满 3s 超时（S7 实测首次 Shutdown 3003–3007ms）。
// 因此 T12 / T-LK-06 的停机墙钟阈值按平台给：Linux <2s（不放宽；T-LK-06 由原 3s 收紧），
// Windows <5s（3s 超时 + 2s 余量），见 kShutdownBudgetMs。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>   // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/http_server.h"
#include "replication/log.h"
#include "replication/metrics.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
// P4a：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

auto ElapsedMs(std::chrono::steady_clock::time_point start) -> long {
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return predicate();
}

/**
 * 停机墙钟预算（S7 Windows 4 例修复之一）。
 *
 * 根因：tcp_transport.cpp 对连接 socket 设了 SO_RCVTIMEO/SO_SNDTIMEO = kSocketTimeoutMs = 3000ms。
 * Linux 上 Shutdown()/Stop() 里的 shutdown(SHUT_RDWR) 会立即唤醒阻塞在 recv() 的 worker，
 * 停机部分实测远小于 1s；Windows 上同一路径要等满 3s 收发超时才会返回（S7 实测首次 Shutdown
 * 3003–3007ms），属平台行为差异、不是生产回归。故 Windows 预算 = 3s 超时 + 2s 余量，
 * Linux 保持严格预算（T-LK-06 由原 3s 收紧到 2s，Linux 断言不放宽）。
 */
#if defined(_WIN32)
constexpr long kShutdownBudgetMs = 5000;
#else
constexpr long kShutdownBudgetMs = 2000;
#endif

/** 端口探测（同既有测试）：用"浪费一个 ReplicaServer"的方式拿刚释放、确定可 bind 的端口。 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/**
 * 防挂起看门狗：被测缺陷（ABBA / join 自己 / 二次 join）会让 join 永久阻塞，
 * gtest 自身没有超时；到 deadline 还没 Disarm 就打印现场并 abort（ctest/`timeout` 判红）。
 */
class HangWatchdog {
 public:
  HangWatchdog(std::chrono::milliseconds timeout, std::string what) : what_(std::move(what)) {
    thread_ = std::thread([this, timeout]() {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (!done_.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() >= deadline) {
          std::fprintf(stderr, "\n[s4_lifecycle_regression] watchdog timeout: %s\n", what_.c_str());
          std::fflush(stderr);
          std::abort();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    });
  }
  ~HangWatchdog() { Disarm(); }
  HangWatchdog(const HangWatchdog &) = delete;
  auto operator=(const HangWatchdog &) -> HangWatchdog & = delete;

  void Disarm() {
    done_.store(true, std::memory_order_relaxed);
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::string what_;
  std::atomic<bool> done_{false};
  std::thread thread_;
};

/**
 * 捕获 Logger 输出（C3 告警 / worker 线程拒绝的断言用）。
 * Logger::Event 持自己的 sink_latch_ 调 sink，所以 sink 里不得再调 Logger。
 */
class LogCapture {
 public:
  LogCapture() {
    Logger::SetSink([this](const std::string &line) {
      std::scoped_lock lock(mutex_);
      lines_.push_back(line);
    });
  }
  ~LogCapture() { Logger::SetSink({}); }
  LogCapture(const LogCapture &) = delete;
  auto operator=(const LogCapture &) -> LogCapture & = delete;

  auto Count(const std::string &needle) -> std::size_t {
    std::scoped_lock lock(mutex_);
    std::size_t count = 0;
    for (const auto &line : lines_) {
      if (line.find(needle) != std::string::npos) {
        count++;
      }
    }
    return count;
  }

  auto Text() -> std::string {
    std::scoped_lock lock(mutex_);
    std::string text;
    for (const auto &line : lines_) {
      text += line;
    }
    return text;
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

/** worker 线程内 Shutdown 用例的请求：allow_follower_read 让请求走到 sql_handler_（不需要先当选 leader）。 */
auto MakeSqlRequest() -> SqlRequest {
  SqlRequest request;
  request.request_id = 1;
  request.allow_follower_read = true;
  request.sql = "select 1";
  return request;
}

#if !defined(_WIN32)

/** 极简 HTTP GET（与 test/recovery/metrics_test.cpp 相同）：返回响应体，status 输出 200/503。 */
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

/**
 * N 节点真实 socket 集群（POSIX-only：与仓库其它集群测试一致，Windows 调度时序不稳）。
 * 所有节点共享一个 TcpTransport，和 bustub-replica 的装配方式相同。
 *
 * P4a：每个节点用 ReplicaTestEnv（ReplicaBuilder）装配，替代旧的
 * `ReplicaServer + SetStateMachine/SetClusterPorts/SetTransport/时序 setter` 序列。
 */
class Cluster {
 public:
  auto Start(int nodes, int base_port, int election_timeout_ms, int heartbeat_ms) -> bool {
    nodes_ = nodes;
    for (int i = 0; i < nodes; i++) {
      const int port = PickFreePort(base_port + i * 40);
      if (port <= 0) {
        return false;
      }
      for (int old : ports_) {
        if (old == port) {
          return false;
        }
      }
      ports_.push_back(port);
    }
    transport_ = std::make_unique<TcpTransport>(ports_);
    for (int i = 0; i < nodes; i++) {
      auto state_machine = std::make_unique<KvStateMachine>();
      auto env = std::make_unique<ReplicaTestEnv>(i, ports_[i]);
      env->Config().peers = ports_;
      env->Config().state_machine = "kv";
      env->Config().election_timeout_ms = election_timeout_ms;
      env->Config().heartbeat_ms = heartbeat_ms;
      env->WithStateMachine(state_machine.get()).WithTransport(transport_.get());
      if (!env->Build()) {
        return false;
      }
      if (!env->Server().Start()) {
        return false;
      }
      state_machines_.push_back(std::move(state_machine));
      envs_.push_back(std::move(env));
    }
    for (auto &env : envs_) {
      env->Server().StartRaft();
    }
    return WaitUntil([this] { return LeaderIndex() >= 0; }, 15000);
  }

  auto LeaderIndex() -> int {
    for (int i = 0; i < static_cast<int>(envs_.size()); i++) {
      if (envs_[i] != nullptr && envs_[i]->Server().GetRole() == Role::LEADER) {
        return i;
      }
    }
    return -1;
  }

  auto Server(int index) -> ReplicaServer * { return &envs_[index]->Server(); }
  auto Transport() -> TcpTransport * { return transport_.get(); }
  auto Size() -> int { return static_cast<int>(envs_.size()); }

  /** Shutdown 幂等，所以已单独 Shutdown 过的节点再调一次也是 no-op。 */
  void StopAll() {
    for (auto &env : envs_) {
      if (env != nullptr) {
        env->Server().Shutdown();
      }
    }
    envs_.clear();
    state_machines_.clear();
    transport_.reset();
    ports_.clear();
  }

 private:
  int nodes_{0};
  std::vector<int> ports_;
  std::unique_ptr<TcpTransport> transport_;
  /** 声明顺序 = 析构逆序：状态机 / transport 都必须活过 Env（借用契约 R-TH-07）。 */
  std::vector<std::unique_ptr<KvStateMachine>> state_machines_;
  std::vector<std::unique_ptr<ReplicaTestEnv>> envs_;
};

#endif  // !defined(_WIN32)

}  // namespace

//===----------------------------------------------------------------------===//
// T-LK-01 / T-14：SetMetrics 与 /metrics 并发注册（B1 ABBA 回归）
//===----------------------------------------------------------------------===//

// P4a：本用例**不迁移**到 ReplicaBuilder——断言对象就是"运行期 SetMetrics 与 /metrics
// Render 并发"的 ABBA 回归；Builder 只在 Build（Start 之前）注册一次指标，迁移会改变被
// 测时序。因此保留 setter 兼容路径，并只在用例范围内关闭 deprecation 警告（本文件其余
// 用例已迁移到 ReplicaTestEnv）。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

TEST(S4B01LifecycleRegressionTest, Tlk01SetMetricsWhileHttpScrapeNoDeadlock) {
#if defined(_WIN32)
  GTEST_SKIP() << "HTTP scrape 用例只在 POSIX 上跑（与 metrics_test 一致）";
#else
  const int node_port = PickFreePort(29601);
  const int metrics_port = PickFreePort(29651);
  ASSERT_GT(node_port, 0);
  ASSERT_GT(metrics_port, 0);

  MetricsRegistry registry;
  TcpTransport transport{std::vector<int>{node_port}};
  ReplicaServer server{0, node_port};
  KvStateMachine state_machine;
  server.SetStateMachine(&state_machine);
  server.SetClusterPorts(std::vector<int>{node_port});
  server.SetTransport(&transport);
  server.SetElectionTimeoutMs(200);
  server.SetHeartbeatMs(50);
  ASSERT_TRUE(server.Start());
  server.StartRaft();
  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000)) << "单节点没选出 leader";

  // 生产顺序（tools/bustub-replica/main.cpp）：HTTP 先 Start 对外服务，随后才 SetMetrics。
  // 这正是 LK15-01 的 ABBA 窗口：Render 持 registry 锁回调 gauge（registry → latch_），
  // SetMetrics 旧实现持 latch_ 调 Register*（latch_ → registry）→ 互等挂起。
  HttpServer http{metrics_port};
  http.Route("/metrics", [&registry]() { return HttpResponse{200, registry.Render()}; });
  std::string http_error;
  ASSERT_TRUE(http.Start(&http_error)) << http_error;

  HangWatchdog watchdog(std::chrono::seconds(30), "T-LK-01: SetMetrics 与 /metrics Render 互等");
  std::atomic<int> ok_scrapes{0};
  std::thread scraper([&]() {
    for (int i = 0; i < 100; i++) {
      int status = 0;
      (void)HttpGet(metrics_port, "/metrics", &status);
      if (status == 200) {
        ok_scrapes.fetch_add(1);
      }
      // 拉开 scrape 窗口：保证 SetMetrics 执行时确实有 /metrics 请求在 Render。
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  // 让 scrape 先进入 Render（有并发在飞），主线程再注册指标。
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const auto set_start = std::chrono::steady_clock::now();
  server.SetMetrics(&registry);
  const auto set_ms = ElapsedMs(set_start);
  scraper.join();
  watchdog.Disarm();

  EXPECT_EQ(ok_scrapes.load(), 100) << "SetMetrics 并发期间 HTTP /metrics 有 scrape 失败";
  EXPECT_LT(set_ms, 5000) << "SetMetrics 被 /metrics Render 拖住（疑似锁序反转）";
  const auto rendered = registry.Render();
  EXPECT_NE(rendered.find("raft_term{node=\"0\"}"), std::string::npos) << rendered;
  EXPECT_NE(rendered.find("tcp_connections{node=\"0\"}"), std::string::npos) << rendered;

  http.Stop();  // C15-9：HTTP 必须先于 server Shutdown 停
  server.Shutdown();
#endif
}

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

// P4a：同 T-LK-01，本用例也不迁移——断言对象是"重复 SetMetrics × 并发 Render 不死锁"，
// 依赖运行期再次调用 SetMetrics 的兼容语义。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

TEST(S4B01LifecycleRegressionTest, Tlk14RepeatedSetMetricsWhileRenderNoDeadlock) {
  const int node_port = PickFreePort(29701);
  ASSERT_GT(node_port, 0);

  MetricsRegistry registry;
  TcpTransport transport{std::vector<int>{node_port}};
  ReplicaServer server{0, node_port};
  KvStateMachine state_machine;
  server.SetStateMachine(&state_machine);
  server.SetClusterPorts(std::vector<int>{node_port});
  server.SetTransport(&transport);
  ASSERT_TRUE(server.Start());

  // T-14：一个线程循环 Render，主线程重复 SetMetrics；两线程都必须在 5s 内返回。
  HangWatchdog watchdog(std::chrono::seconds(20), "T-14: SetMetrics 与 registry.Render 互等");
  std::atomic<bool> renderer_done{false};
  std::thread renderer([&]() {
    for (int i = 0; i < 200; i++) {
      (void)registry.Render();
    }
    renderer_done.store(true);
  });
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 10; i++) {
    server.SetMetrics(&registry);
  }
  renderer.join();
  const auto elapsed_ms = ElapsedMs(start);
  watchdog.Disarm();

  EXPECT_TRUE(renderer_done.load());
  EXPECT_LT(elapsed_ms, 5000) << "SetMetrics × Render 并发超过 5s（疑似死锁/长临界区）";
  EXPECT_GT(registry.Render().size(), 0U);
  server.Shutdown();
}

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

//===----------------------------------------------------------------------===//
// T-11：blackhole peer + inflight Propose 时 Shutdown ≤ 2s
//===----------------------------------------------------------------------===//

TEST(S4B01LifecycleRegressionTest, T11ShutdownWithInflightProposeUnder2s) {
#if defined(_WIN32)
  GTEST_SKIP() << "集群用例只在 POSIX 上跑（与 multi_node_test 一致）";
#else
  HangWatchdog watchdog(std::chrono::seconds(45), "T-11: Shutdown 被 inflight Propose 拖住");
  Cluster cluster;
  // election_timeout 取 1200ms：CheckQuorum 宽限 3×timeout，给"Shutdown 抢在 leader 退位前"
  // 留出足够窗口（用例真正要覆盖的是 stopping_ 快速失败，不是时钟竞速）。
  ASSERT_TRUE(cluster.Start(3, 30501, 1200, 80)) << "3 节点集群没有选出 leader";
  const int leader = cluster.LeaderIndex();
  ASSERT_GE(leader, 0);

  // blackhole：leader 发往两个 follower 的 RPC 全部丢弃 → 复制拿不到多数派、commit 不前进。
  for (int peer = 0; peer < cluster.Size(); peer++) {
    if (peer != leader) {
      NetworkFaults faults;
      faults.partition = true;
      cluster.Transport()->SetNetworkFaults(peer, faults);
    }
  }

  ReplicaServer *leader_server = cluster.Server(leader);
  const int log_size_before = leader_server->LogSize();
  ProposeReply reply;
  std::atomic<bool> propose_returned{false};
  std::atomic<long> propose_ms{-1};
  std::thread proposer([&]() {
    const auto start = std::chrono::steady_clock::now();
    (void)cluster.Transport()->Propose(leader, "t11=inflight", 11, &reply);
    propose_ms.store(ElapsedMs(start));
    propose_returned.store(true);
  });

  // 等 Propose 真的进入服务端等待循环（日志已 append、commit 卡住），再计时 Shutdown。
  ASSERT_TRUE(WaitUntil([&] { return leader_server->LogSize() > log_size_before; }, 3000))
      << "Propose 请求没有进入 leader";
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  const auto shutdown_start = std::chrono::steady_clock::now();
  leader_server->Shutdown();
  const auto shutdown_ms = ElapsedMs(shutdown_start);

  proposer.join();
  watchdog.Disarm();

  EXPECT_LE(shutdown_ms, 2000) << "Shutdown 被 inflight Propose 拖住 " << shutdown_ms << "ms（stopping_ 快失败失效）";
  EXPECT_TRUE(propose_returned.load());
  EXPECT_LT(propose_ms.load(), 9000) << "Propose 等满 10s 提交 deadline 才返回（停机快失败失效）";
  EXPECT_FALSE(reply.success) << "blackhole 下 commit 不前进，Propose 不应成功";

  // Shutdown 之后 RPC 必须秒失败，而不是等满 socket 超时。
  const auto rpc_start = std::chrono::steady_clock::now();
  ProposeReply late_reply;
  EXPECT_FALSE(cluster.Transport()->Propose(leader, "t11=late", 12, &late_reply));
  EXPECT_LT(ElapsedMs(rpc_start), 2000);

  cluster.StopAll();
#endif
}

//===----------------------------------------------------------------------===//
// T-12：生命周期幂等/不可重入 + Shutdown 后不可重启
//===----------------------------------------------------------------------===//

TEST(S4B01LifecycleRegressionTest, T12LifecycleIdempotentAndRestartRejected) {
  const int port = PickFreePort(30101);
  ASSERT_GT(port, 0);

  TcpTransport transport{std::vector<int>{port}};
  KvStateMachine state_machine;
  // P4a：原来逐 Set* 装配；现在用 ReplicaBuilder（固定 B7 序列）在 Build 时完成同样的装配。
  ReplicaTestEnv env{0, port};
  env.Config().peers = std::vector<int>{port};
  env.Config().state_machine = "kv";
  env.Config().election_timeout_ms = 200;
  env.Config().heartbeat_ms = 50;
  env.WithStateMachine(&state_machine).WithTransport(&transport);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();

  ASSERT_TRUE(server.Start());
  // 二次 Start：旧实现会对 joinable 的 std::thread 赋值 = std::terminate；B6 后必须明确返回 false。
  EXPECT_FALSE(server.Start()) << "二次 Start 必须返回 false";
  server.StartRaft();
  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000));

  // 正常业务不受生命周期保护影响：单节点提交必须成功。
  ProposeReply reply;
  ASSERT_TRUE(transport.Propose(0, "t12=ok", 1, &reply));
  EXPECT_TRUE(reply.success);

  // StopRaft → StartRaft 可重入（既有测试依赖"冻住后台循环再断言"的用法）。
  server.StopRaft();
  server.StartRaft();

  // Shutdown 幂等：第二次（以及析构里的再次调用）必须立即返回，不能 double join/double close。
  const auto first_start = std::chrono::steady_clock::now();
  server.Shutdown();
  const auto first_ms = ElapsedMs(first_start);
  const auto second_start = std::chrono::steady_clock::now();
  server.Shutdown();
  const auto second_ms = ElapsedMs(second_start);
  server.Stop();  // Shutdown 之后 Stop 也是 no-op
  EXPECT_LT(first_ms, kShutdownBudgetMs) << "首次 Shutdown 超时（预算 " << kShutdownBudgetMs << "ms）";
  EXPECT_LT(second_ms, 1000) << "二次 Shutdown 不是 no-op";

  // Stop 之后不可 Start（更不能"假启动"）；StartRaft 被拒绝且不 terminate。
  EXPECT_FALSE(server.Start()) << "Stop/Shutdown 之后 Start 必须返回 false";
  server.StartRaft();

  // Shutdown 后 RPC 秒失败。
  const auto rpc_start = std::chrono::steady_clock::now();
  ProposeReply late_reply;
  EXPECT_FALSE(transport.Propose(0, "t12=late", 2, &late_reply));
  EXPECT_LT(ElapsedMs(rpc_start), 2000) << "Shutdown 后 RPC 没有快速失败";
}

//===----------------------------------------------------------------------===//
// T-LK-06：并发 Stop/StartRaft 不 terminate；worker 线程内 Shutdown 被拒绝
//===----------------------------------------------------------------------===//

TEST(S4B01LifecycleRegressionTest, Tlk06ConcurrentStopAndStartRaftNoTerminate) {
  const int port = PickFreePort(30701);
  ASSERT_GT(port, 0);

  TcpTransport transport{std::vector<int>{port}};
  // P4a：装配走 ReplicaBuilder；本用例不再关心配置细节，只验证生命周期并发语义。
  ReplicaTestEnv env{0, port};
  env.Config().peers = std::vector<int>{port};
  env.WithTransport(&transport);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());

  // ① 两个线程并发 Stop()/StartRaft()：旧实现无锁 → 对 joinable 线程赋值 std::terminate。
  std::atomic<bool> go{false};
  std::thread stopper([&]() {
    go.store(true);
    server.Stop();
  });
  std::thread rafter([&]() {
    while (!go.load()) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 20; i++) {
      server.StartRaft();
      server.StopRaft();
    }
  });
  stopper.join();
  rafter.join();

  // Stop 之后 StartRaft 一律被拒绝；收尾路径必须幂等。
  server.StartRaft();
  server.Shutdown();
  server.Shutdown();
  SUCCEED();
}

TEST(S4B01LifecycleRegressionTest, Tlk06ShutdownFromWorkerThreadRejected) {
  const int port = PickFreePort(30901);
  ASSERT_GT(port, 0);

  TcpTransport transport{std::vector<int>{port}};
  // P4a：装配走 ReplicaBuilder；SQL handler 通过 Builder::WithSqlHandler 注入，语义与
  // 旧 SetSqlHandler 相同（handler 在 worker 线程执行）。
  ReplicaTestEnv env{0, port};
  env.Config().peers = std::vector<int>{port};
  env.WithTransport(&transport);
  // SQL handler 在 worker 线程里执行：它调 Shutdown() 必须被 tls_server_thread 归属检测拒绝，
  // 否则 Shutdown → Stop → join 当前 worker = 永久挂起（C15-6 第 3 条 / LK15-12）。
  env.WithSqlHandler([&env](const SqlRequest &) -> SqlReply {
    env.Server().Shutdown();
    SqlReply reply;
    reply.success = true;
    reply.output = "worker-shutdown-rejected";
    return reply;
  });
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start());

  LogCapture capture;
  SqlReply reply;
  const auto start = std::chrono::steady_clock::now();
  const bool rpc_ok = transport.SqlQuery(0, MakeSqlRequest(), &reply);
  const auto elapsed = ElapsedMs(start);

  EXPECT_TRUE(rpc_ok) << "worker 内 Shutdown 被拒绝后 SQL 请求仍应正常应答";
  EXPECT_EQ(reply.output, "worker-shutdown-rejected");
  EXPECT_LT(elapsed, 2000) << "worker 线程内 Shutdown 未被拒绝（会 join 自己 → 挂起）";
  EXPECT_GE(capture.Count("lifecycle_reject"), 1U) << capture.Text();
  EXPECT_GE(capture.Count("op=shutdown"), 1U) << capture.Text();
  EXPECT_GE(capture.Count("reason=from_own_thread"), 1U) << capture.Text();

  // 关键：server 没有被 worker 线程停掉，主线程仍可正常 Shutdown。
  const auto shutdown_start = std::chrono::steady_clock::now();
  server.Shutdown();
  EXPECT_LT(ElapsedMs(shutdown_start), kShutdownBudgetMs)
      << "主线程收尾 Shutdown 超时（预算 " << kShutdownBudgetMs << "ms）";
}

//===----------------------------------------------------------------------===//
// C3（A-25）：运行期 setter 只告警、不改行为（C15-8 配置冻结）
//===----------------------------------------------------------------------===//

// P4a：本用例**不迁移**——断言对象就是"Start 之后调用配置 setter 只告警、不改行为"
// （C15-8 配置冻结 / A-25）本身；Builder 的装配发生在 Start 之前，无法表达"运行期 setter"。
// 保留 setter 兼容路径，并局部关闭 deprecation 警告。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

TEST(S4B01LifecycleRegressionTest, C3SetterAfterStartWarnsWithoutChangingBehavior) {
  const int port = PickFreePort(31101);
  ASSERT_GT(port, 0);

  TcpTransport transport{std::vector<int>{port}};
  ReplicaServer server{0, port};
  KvStateMachine state_machine;
  server.SetStateMachine(&state_machine);
  server.SetClusterPorts(std::vector<int>{port});
  server.SetTransport(&transport);

  LogCapture capture;
  // Start 之前调用 setter 是合法装配顺序：不得告警。
  server.SetTransport(&transport);
  server.SetStateMachine(&state_machine);
  EXPECT_EQ(capture.Count("setter_after_start"), std::size_t{0}) << "Start 之前的 setter 不应告警";

  ASSERT_TRUE(server.Start());
  // 运行期改配置：只打 warn、不 assert、不拒绝、不丢配置（C15-8 目前只"兼容 + 告警"，S4b 才收紧）。
  server.SetTransport(&transport);
  server.SetStateMachine(&state_machine);
  server.SetSnapshotStore(nullptr);
  server.SetClusterPorts(std::vector<int>{port});
  EXPECT_EQ(capture.Count("setter_after_start"), std::size_t{4}) << capture.Text();
  EXPECT_GE(capture.Count("op=SetTransport"), 1U) << capture.Text();
  EXPECT_GE(capture.Count("reason=config_frozen_after_start"), 1U) << capture.Text();

  // 不改行为：server 仍在服务、配置仍生效、二次 Start 仍按"已启动"拒绝。
  int log_size = -1;
  int commit_index = -1;
  EXPECT_TRUE(transport.QueryStatus(0, &log_size, &commit_index)) << "运行期 setter 不应让 server 失效";
  EXPECT_FALSE(server.Start());
  server.Shutdown();
}

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

}  // namespace bustub::replication
