//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// prevote_test.cpp
//
// Identification: test/recovery/prevote_test.cpp
//
// 回归：ReplicaServer 的选举必须先跑 PreVote 轮次。
//
// 背景：之前 StartElection 直接 term+1、落盘、再发 RequestVote（request.pre_vote=false），
// 于是"拿不到多数派的节点"也会每轮把 term 抬高，分区恢复后可能用高 term 打断健康集群。
// 修复后选举分两阶段：
//   1) PreVote：带"想抬到"的 term 去探口风，不改对端 term/votedFor，不落盘；
//   2) 拿到多数派预投票后，才抬任期、投自己、落盘、发正式 RequestVote。
//
// 两个用例：
//   - FailedPreVoteDoesNotBumpTerm：对端全死，预投票失败，term 必须保持 0（旧实现会 +1）；
//   - PreVoteRoundPrecedesRealVote：起一个假 peer 记录收到的投票报文，断言顺序是
//     pre_vote=true → pre_vote=false，且最终当选。
//
// POSIX-only：假 peer 用 raw socket 实现，避免引入平台差异。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/tcp_transport.h"
// P4b：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 本文件不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

namespace {

constexpr uint32_t kFrameMagic = 0x314C5242;  // 'B''R''L''1' 小端
constexpr uint8_t kFrameVersion = 3;
constexpr uint8_t kMsgRequestVote = 6;
constexpr uint8_t kMsgRequestVoteReply = 7;
constexpr std::size_t kFrameHeaderBytes = 12;

auto PutU32(char *out, uint32_t value) -> void {
  for (int shift = 0; shift < 32; shift += 8) {
    *out++ = static_cast<char>((value >> shift) & 0xFFU);
  }
}

auto GetU32(const char *in) -> uint32_t {
  uint32_t value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    value |= static_cast<uint32_t>(static_cast<uint8_t>(*in++)) << shift;
  }
  return value;
}

auto ReadExact(int fd, char *buffer, std::size_t size) -> bool {
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::recv(fd, buffer + done, size - done, 0);
    if (n <= 0) {
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

auto WriteExact(int fd, const char *buffer, std::size_t size) -> bool {
  std::size_t done = 0;
  while (done < size) {
    const ssize_t n = ::send(fd, buffer + done, size - done, 0);
    if (n <= 0) {
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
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
 * 最小假 peer：只说 RequestVote 协议。
 * 每收到一个 kRequestVote 帧就记下 pre_vote 标志，回一个 granted=true、term=0 的回复。
 */
class FakeVotePeer {
 public:
  int port{0};

  auto Start() -> bool {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return false;
    }
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
        ::listen(listen_fd_, 4) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    thread_ = std::thread([this] { Loop(); });
    return true;
  }

  void Stop() {
    stop_ = true;
    if (thread_.joinable()) {
      thread_.join();
    }
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

  auto Flags() -> std::vector<bool> {
    std::scoped_lock lock(mutex_);
    return flags_;
  }

 private:
  void Loop() {
    int connection = -1;
    while (!stop_ && connection < 0) {
      pollfd poller{listen_fd_, POLLIN, 0};
      if (::poll(&poller, 1, 100) > 0) {
        connection = ::accept(listen_fd_, nullptr, nullptr);
      }
    }
    while (!stop_ && connection >= 0) {
      char header[kFrameHeaderBytes];
      if (!ReadExact(connection, header, sizeof(header))) {
        break;
      }
      if (GetU32(header) != kFrameMagic || static_cast<uint8_t>(header[4]) != kFrameVersion) {
        break;
      }
      const auto type = static_cast<uint8_t>(header[5]);
      const auto body_length = static_cast<std::size_t>(GetU32(header + 8));
      std::vector<char> body(body_length);
      if (body_length > 0 && !ReadExact(connection, body.data(), body_length)) {
        break;
      }
      if (type != kMsgRequestVote || body.size() < 17) {
        break;  // 心跳等：测试已拿到足够信息，直接断开
      }
      {
        std::scoped_lock lock(mutex_);
        flags_.push_back(body[16] != 0);  // term4 | candidate4 | last_index4 | last_term4 | pre_vote1
        if (flags_.size() >= 2) {
          stop_ = true;  // 两轮（PreVote + 正式投票）都记到就收工
        }
      }
      char reply_header[kFrameHeaderBytes];
      PutU32(reply_header, kFrameMagic);
      reply_header[4] = static_cast<char>(kFrameVersion);
      reply_header[5] = static_cast<char>(kMsgRequestVoteReply);
      reply_header[6] = 0;
      reply_header[7] = 0;
      PutU32(reply_header + 8, 5);
      char reply_body[5];
      PutU32(reply_body, 0);  // 假 peer 的 term 恒为 0
      reply_body[4] = 1;      // granted = true
      if (!WriteExact(connection, reply_header, sizeof(reply_header)) ||
          !WriteExact(connection, reply_body, sizeof(reply_body))) {
        break;
      }
    }
    if (connection >= 0) {
      ::close(connection);
    }
  }

  int listen_fd_{-1};
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  std::vector<bool> flags_;
};

}  // namespace

TEST(PreVoteTest, FailedPreVoteDoesNotBumpTerm) {
  const int own_port = PickFreePort(25401);
  ASSERT_GT(own_port, 0);
  const int dead_a = PickFreePort(own_port + 20);
  const int dead_b = PickFreePort(own_port + 40);
  ASSERT_GT(dead_a, 0);
  ASSERT_GT(dead_b, 0);

  std::vector<int> ports{own_port, dead_a, dead_b};
  TcpTransport transport{ports};
  // P4b：ReplicaTestEnv 装配（peers/超时参数/transport 全部走 Config + WithTransport）。
  ReplicaTestEnv env{0, own_port};
  env.Config().peers = ports;
  env.Config().election_timeout_ms = 80;
  env.Config().heartbeat_ms = 20;
  env.WithTransport(&transport);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &candidate = env.Server();
  ASSERT_TRUE(candidate.Start());
  candidate.StartRaft();

  // 对端全死：每轮 PreVote 都拿不到多数派。旧实现会每轮 term+1；
  // 新实现预投票失败就不抬任期，所以 1.2s 后 term 必须仍是 0。
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  EXPECT_EQ(candidate.Term(), 0) << "预投票失败不应抬任期（旧实现每轮 +1）";
  EXPECT_NE(candidate.GetRole(), Role::LEADER);

  candidate.StopRaft();
  candidate.Stop();
}

TEST(PreVoteTest, PreVoteRoundPrecedesRealVote) {
  const int own_port = PickFreePort(25501);
  ASSERT_GT(own_port, 0);
  FakeVotePeer peer;
  peer.port = PickFreePort(own_port + 20);
  ASSERT_GT(peer.port, 0);
  ASSERT_TRUE(peer.Start());

  std::vector<int> ports{own_port, peer.port};
  TcpTransport transport{ports};
  // P4b：ReplicaTestEnv 装配（peers/超时参数/transport 全部走 Config + WithTransport）。
  ReplicaTestEnv env{0, own_port};
  env.Config().peers = ports;
  env.Config().election_timeout_ms = 80;
  env.Config().heartbeat_ms = 20;
  env.WithTransport(&transport);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &candidate = env.Server();
  ASSERT_TRUE(candidate.Start());
  candidate.StartRaft();

  ASSERT_TRUE(WaitUntil([&candidate] { return candidate.GetRole() == Role::LEADER; }, 5000))
      << "两阶段选举没有选出 leader";
  EXPECT_EQ(candidate.Term(), 1) << "PreVote 通过后才抬到 term=1";

  const auto flags = peer.Flags();
  ASSERT_GE(flags.size(), 2U) << "没收到完整的 PreVote + 正式投票两轮请求";
  EXPECT_TRUE(flags[0]) << "第一轮必须是 pre_vote=true";
  EXPECT_FALSE(flags[1]) << "PreVote 通过后第二轮才发 pre_vote=false";

  candidate.StopRaft();
  candidate.Stop();
  peer.Stop();
}

}  // namespace bustub::replication

#endif  // !defined(_WIN32)
