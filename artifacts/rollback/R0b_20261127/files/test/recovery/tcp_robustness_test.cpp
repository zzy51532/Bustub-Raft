//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// tcp_robustness_test.cpp
//
// 回归测试：TCP 连接的"快速失败"行为。
// 这两条对应 Linux 移植时踩过的两个坑：
//   1) 端口关闭后 connect 必须快速返回失败，不能卡在 SYN 重试上；
//   2) ReplicaServer::Stop() 之后建立的连接必须立刻失败，不能挂住调用方。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/tcp_transport.h"

namespace bustub::replication {

namespace {
auto ElapsedMs(std::chrono::steady_clock::time_point start) -> long {
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
}
}  // namespace

TEST(TcpRobustnessTest, ProbeClosedPortReturnsFast) {
  const auto start = std::chrono::steady_clock::now();
  // 19997 上没有任何监听者
  EXPECT_FALSE(TcpTransport::Probe(19997, 300));
  const auto elapsed = ElapsedMs(start);
  EXPECT_LT(elapsed, 2000) << "Probe 应该快速失败，实际耗时 " << elapsed << "ms";
}

TEST(TcpRobustnessTest, QueryStatusAfterServerStopFailsFast) {
  constexpr int kPort = 19996;
  {
    ReplicaServer server(0, kPort);
    ASSERT_TRUE(server.Start()) << "cannot bind port " << kPort;
    TcpTransport transport{std::vector<int>{kPort}};
    int log_size = -1;
    int commit_index = -1;
    EXPECT_TRUE(transport.QueryStatus(0, &log_size, &commit_index));
  }  // ReplicaServer 析构 → Stop() → listener 关闭

  const auto start = std::chrono::steady_clock::now();
  TcpTransport transport{std::vector<int>{kPort}};
  int log_size = -1;
  int commit_index = -1;
  EXPECT_FALSE(transport.QueryStatus(0, &log_size, &commit_index));
  const auto elapsed = ElapsedMs(start);
  EXPECT_LT(elapsed, 2000) << "服务停止后应该快速失败，实际耗时 " << elapsed << "ms";
}

/// 长跑服务端的两个"看不见的泄漏"：连接表越攒越多、线程只建不收。
TEST(TcpRobustnessTest, StatusQueriesRecycleConnectionsAndThreads) {
  // 不写死端口：CI 上可能有上一次跑挂掉、还没释放端口的进程。
  std::unique_ptr<ReplicaServer> server;
  int port = -1;
  for (int candidate = 19990; candidate <= 19999 && server == nullptr; candidate++) {
    auto probe = std::make_unique<ReplicaServer>(0, candidate);
    if (probe->Start()) {
      port = candidate;
      server = std::move(probe);
    }
  }
  ASSERT_NE(server, nullptr) << "19990..19999 上没有可用端口";

  const auto thread_count = []() -> int {
#if defined(_WIN32)
    return -1;
#else
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
      if (line.rfind("Threads:", 0) == 0) {
        return std::stoi(line.substr(8));
      }
    }
    return -1;
#endif
  };

  const int baseline_threads = thread_count();
  constexpr int kQueries = 100;
  for (int i = 0; i < kQueries; i++) {
    TcpTransport transport{std::vector<int>{port}};  // 每次一条新连接 = 短连接
    int log_size = -1;
    int commit_index = -1;
    ASSERT_TRUE(transport.QueryStatus(0, &log_size, &commit_index)) << "query " << i;
  }

  // 连接关闭是异步的：给 worker 一点时间退出、让 ServeLoop 把它们回收掉。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline &&
         (server->ConnectionCount() != 0 || thread_count() > baseline_threads + 2)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_EQ(server->ConnectionCount(), 0U) << kQueries << " 次短连接查询后连接表没清空（fd 会攒到上限）";
#if !defined(_WIN32)
  if (baseline_threads > 0) {
    EXPECT_LE(thread_count(), baseline_threads + 2)
        << kQueries << " 次短连接查询后线程数从 " << baseline_threads << " 涨到 " << thread_count()
        << "（worker 只建不收）";
  }
#endif
}

}  // namespace bustub::replication
