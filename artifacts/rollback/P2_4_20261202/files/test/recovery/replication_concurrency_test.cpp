//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replication_concurrency_test.cpp
//
// 验证"网络 IO 已移出 latch_"：一个卡住的 follower 不能让状态查询阻塞。
//
// 做法：起一个只 accept、不回包的 TCP 监听者当作"半死"的 follower，
// 让 Append 卡在它的 recv 上；同时从另一个线程调用 LogSize()，应当立刻返回。
//
// 仅 POSIX：需要裸 socket 来模拟"连上但不回"的对端。
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include <atomic>  // NOLINT\n#include <cstdio>
#include <chrono>  // NOLINT
#include <thread>  // NOLINT
#include <vector>

#include "replication/replicated_wal.h"
#include "replication/tcp_transport.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace bustub::replication {
namespace {

// P4b：本文件回归的是 legacy 的进程内 Raft harness `ReplicatedWal`（已标 [[deprecated]]：
// 仅测试保留，生产 target 不链接）。它的进程内同步复制语义无法机械迁移到 ReplicaServer
// 的 socket 语义，因此测试保留，并在本 TU 内局部关闭 deprecation 警告。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

#if !defined(_WIN32)
/** 起一个只 accept 不回包的监听者，返回监听 fd；失败返回 -1。 */
auto StartBlackHole(int port, std::atomic<bool> *ready) -> int {
  int listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener < 0) {
    return -1;
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    close(listener);
    return -1;
  }
  if (listen(listener, 8) != 0) {
    close(listener);
    return -1;
  }
  ready->store(true);
  std::thread([listener]() {
    const int conn = accept(listener, nullptr, nullptr);
    if (conn >= 0) {
      std::this_thread::sleep_for(std::chrono::seconds(4));  // 收下请求但不回
      close(conn);
    }
  }).detach();
  return listener;
}
#endif

}  // namespace

TEST(ReplicationConcurrencyTest, StatusQueryNotBlockedBySlowFollower) {
#if defined(_WIN32)
  GTEST_SKIP() << "POSIX-only test";
#else
  constexpr int kPort = 19995;
  std::atomic<bool> ready{false};
  const int listener = StartBlackHole(kPort, &ready);
  ASSERT_GE(listener, 0) << "cannot listen on " << kPort;
  for (int i = 0; i < 100 && !ready.load(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  // 一个真实 follower（参与选举、回复 AppendEntries）+ 一个 blackhole（收下请求但不回）。
  // 这样 quorum=2 能选出来，而"慢 follower"只影响复制、不影响状态查询。
  const int real_port = kPort - 1;
  ReplicaServer real_follower{1, real_port};
  ASSERT_TRUE(real_follower.Start()) << "cannot bind " << real_port;

  // transport 必须先于 wal 声明：wal 的 ticker 线程会用到 transport，
  // 析构顺序反了就是 use-after-free（ASan 抓过）。
  TcpTransport transport{std::vector<int>{kPort, real_port, kPort}};
  ReplicatedWal wal(3);  // 3 副本才容易选出 leader（quorum=2）
  wal.SetRaftTransport(&transport);
  wal.SetTimeoutMs(500);

  std::atomic<bool> append_done{false};
  std::thread appender([&]() {
    wal.Append("payload", static_cast<lsn_t>(7));
    append_done.store(true);
  });

  // 选举发生在 Append 内部：等它选出 leader
  int leader = -1;
  for (int i = 0; i < 100; ++i) {
    leader = wal.LeaderId();
    if (leader >= 0) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_GE(leader, 0) << "election failed";

  // 给 Append 一点时间进入"锁外发送"
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto start = std::chrono::steady_clock::now();
  const int log_size = wal.LogSize(leader);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();

  EXPECT_GE(log_size, 1);
  EXPECT_LT(elapsed, 200) << "LogSize 被慢 follower 阻塞了 " << elapsed << "ms";
  EXPECT_FALSE(append_done.load()) << "Append 本应卡在半死 follower 上";

  appender.join();
  close(listener);
#endif
}

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
