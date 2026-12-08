//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_app_test.cpp
//
// Identification: test/replica/replica_app_test.cpp
//
// Phase 5 S4：ReplicaApp 生命周期契约测试（doc22 §5 / §8.1）。
//
// 覆盖：
//   1. Build 后状态 READY、不 bind 端口、不启动线程（App 拥有复用同端口的两个实例）；
//   2. Start 五步顺序的可观测结果：RUNNING + 自有 registry 在 Start 第 4 步注册且只注册一次；
//   3. 二次 Start 拒绝（kRunning / kStopped / kFailed 都不允许）、Stop 幂等、Stop 后端口释放；
//   4. Start 失败回滚：①端口占用（S1 失败）②HTTP 占用（S3 失败，逆序关掉已启动的 Raft/server）；
//   5. 析构自动 Shutdown：运行中的 App 直接离开作用域不挂起（看门狗）、未 Start 的 App 不占端口；
//   6. Run() 的前置条件：非 RUNNING / 非 SQL 状态机都返回 2；SQL 模式 one-shot 写语句返回 0
//      并在 Stop 时 join txn monitor。
//   7. S6（P7 P0-1）：WithStartRaft(false) 的被动副本（外部 leader + 只收 AppendEntries）
//      Start 后不选举，保持 replicationd 无 --peers 时的历史语义。
//
// 测试边界：所有 App 都由 ReplicaBuilder 构造，依赖对象声明在 App 之前（借用生命周期约定）；
// 每个用例用独立端口段，避免与既有 socket 测试互相抢端口。
//
// 平台差异（S7 补）：Windows 的 SO_REUSEADDR 允许两个监听 socket 重复 bind 同一地址（后 bind 者接管），
// 因此"先用 ReplicaServer/HttpServer 占住端口、再让 App bind 失败"在 Windows 上不成立；_WIN32 分支改用
// SO_EXCLUSIVEADDRUSE 的原生 socket 独占端口（ExclusivePortBlocker），失败语义与 Linux 等价。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>

#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "bustub_replica/archive_coordinator.h"
#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_builder.h"
#include "bustub_replica/replica_readiness.h"
#include "bustub_replica/sql_state_machine.h"
#include "gtest/gtest.h"
#include "replication/http_server.h"
#include "replication/metrics.h"
#include "replication/raft_transport.h"
#include "replication/readiness.h"
#include "replication/replica_probe.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"

namespace bustub::replica {

namespace {

// ── 测试替身：只满足装配契约，不模拟 Raft/SQL 语义 ──────────────────────────

/** 计数状态机：Build/Start/Stop 只需要能挂上（Apply 语义由 Raft 测试覆盖）。 */
class CountingStateMachine final : public replication::StateMachine {
 public:
  void Apply(const replication::WalEntry & /*entry*/) override { applied_++; }
  auto Serialize(std::vector<char> * /*state*/) -> bool override { return true; }
  auto Restore(const char * /*data*/, std::size_t /*size*/) -> bool override { return true; }
  void Reset() override { applied_ = 0; }
  auto Applied() const -> int { return applied_; }

 private:
  int applied_{0};
};

/** 内存 WalStorage：不落盘；server 只借用并创建 WalWriter（不启动 IO 线程）。 */
class MemoryWalStorage final : public replication::WalStorage {
 public:
  auto Append(const replication::WalEntry & /*entry*/, std::string * /*error*/) -> bool override { return true; }
  auto AppendBatch(const std::vector<replication::WalEntry> & /*entries*/, std::string * /*error*/) -> bool override {
    return true;
  }
  auto Recover(std::vector<replication::WalEntry> *entries, std::string * /*error*/) -> bool override {
    if (entries != nullptr) {
      entries->clear();
    }
    return true;
  }
  auto RewindTo(std::size_t /*records*/, std::string * /*error*/) -> bool override { return true; }
  auto Reset(std::string * /*error*/) -> bool override { return true; }
  auto SizeBytes() const -> std::uint64_t override { return 0; }
  auto RecordCount() const -> std::size_t override { return 0; }
  auto FsyncCount() const -> std::uint64_t override { return 0; }
};

/** 空 transport：单节点不需要任何出站 RPC；只证明端口类型可装配。 */
class NullRaftTransport final : public replication::RaftTransport {
 public:
  auto SendAppendEntries(int /*peer*/, const replication::AppendEntriesRequest & /*request*/,
                         replication::AppendEntriesReply * /*reply*/) -> bool override {
    return true;
  }
  auto RequestVote(int /*peer*/, const replication::RequestVoteRequest & /*request*/,
                   replication::RequestVoteReply * /*reply*/) -> bool override {
    return true;
  }
  auto InstallSnapshotChunk(int /*peer*/, const replication::SnapshotChunkRequest & /*request*/,
                            replication::SnapshotChunkReply * /*reply*/) -> bool override {
    return true;
  }
  auto InstallSnapshot(int /*peer*/, const replication::SnapshotRequest & /*request*/,
                       replication::SnapshotReply * /*reply*/) -> bool override {
    return true;
  }
  void SetNetworkFaults(int /*peer*/, const replication::NetworkFaults & /*faults*/) override {}
  void ClearNetworkFaults() override {}
  auto DroppedCount() const -> std::uint64_t override { return 0; }
};

// ── 公共夹具 ────────────────────────────────────────────────────────────────

/**
 * 端口探测（与既有测试同一手法）：用一个临时 ReplicaServer 试 bind，拿到刚释放、确定可用的端口。
 * 注意：探测对象析构时会 Shutdown，端口随即释放。
 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    replication::ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/** 临时目录（先清空，保证 SQL 用例跨次运行可重复）。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_replica_app_test" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir);
  return dir.string();
}

/** 把绝对目录路径转成 file URI（Windows 盘符 → file:///C:/...；POSIX → file:///tmp/...）。 */
auto PathToFileUri(const std::string &path) -> std::string {
  const auto generic = std::filesystem::path(path).generic_string();
  if (generic.size() >= 2 && generic[1] == ':') {
    return "file:///" + generic;
  }
  return "file://" + generic;
}

/** 轮询等待（20ms 一次，有限时长）；P0-5 /readyz 用例用。 */
auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return predicate();
}

/**
 * 极简 HTTP GET（跨平台；与 metrics_test/s4_lifecycle 的 POSIX 版本语义一致）：
 * 返回响应体（header 之后）；失败返回空串，status 输出 HTTP 状态码。
 */
auto HttpGet(int port, const std::string &path, int *status) -> std::string {
  const std::string request = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  std::string response;
  char buffer[4096];
#if defined(_WIN32)
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
    return "";
  }
  const SOCKET fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd == INVALID_SOCKET) {
    WSACleanup();
    return "";
  }
  DWORD timeout_ms = 3000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<u_short>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    ::closesocket(fd);
    WSACleanup();
    return "";
  }
  (void)::send(fd, request.data(), static_cast<int>(request.size()), 0);
  while (true) {
    const int n = ::recv(fd, buffer, sizeof(buffer), 0);
    if (n <= 0) {
      break;
    }
    response.append(buffer, static_cast<std::size_t>(n));
  }
  ::closesocket(fd);
  WSACleanup();
#else
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return "";
  }
  timeval timeout{3, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    ::close(fd);
    return "";
  }
  (void)::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
  while (true) {
    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
    if (n <= 0) {
      break;
    }
    response.append(buffer, static_cast<std::size_t>(n));
  }
  ::close(fd);
#endif
  if (status != nullptr) {
    *status = 0;
    const auto space = response.find(' ');
    if (space != std::string::npos && response.rfind("HTTP/", 0) == 0) {
      *status = std::atoi(response.c_str() + space + 1);
    }
  }
  const auto header_end = response.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return "";
  }
  return response.substr(header_end + 4);
}

/**
 * P0-5：owned-runtime SQL 配置（WAL/快照/hard state 全部由 Builder 创建；
 * `metrics_port > 0` 时由 App 启动 HTTP，其中 `/readyz` 走生产装配的统一判定）。
 */
auto MakeOwnedSqlConfig(const std::string &root, int port, int metrics_port) -> replication::ReplicaConfig {
  const auto node_dir = (std::filesystem::path(root) / "node0").string();
  replication::ReplicaConfig config;
  config.node_id = 0;
  config.port = port;
  config.metrics_port = metrics_port;
  config.state_machine = "sql";
  config.db_path = (std::filesystem::path(node_dir) / "bustub.db").string();
  config.data_dir = (std::filesystem::path(node_dir) / "raft").string();
  config.snapshot_dir = (std::filesystem::path(node_dir) / "snap").string();
  config.hard_state_path = (std::filesystem::path(node_dir) / "hard_state.bin").string();
  config.election_timeout_ms = 200;
  config.heartbeat_ms = 40;
  return config;
}

/**
 * 防挂起看门狗（与 s4_lifecycle_regression_test 同款）：Stop/析构 join 不返回时 abort，
 * 让 ctest/超时机制判红，而不是把整个 CI 卡死。
 */
class HangWatchdog {
 public:
  HangWatchdog(std::chrono::milliseconds timeout, std::string what) : what_(std::move(what)) {
    thread_ = std::thread([this, timeout]() {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (!done_.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() >= deadline) {
          std::fprintf(stderr, "\n[replica_app_test] watchdog timeout: %s\n", what_.c_str());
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

#if defined(_WIN32)
/**
 * Windows 专用端口独占占位器（S7 平台适配）。
 *
 * 平台语义差异：Linux 下监听 socket 设了 SO_REUSEADDR（tcp_transport.cpp / http_server.cpp），第二个
 * bind 同端口仍会 EADDRINUSE；Windows 的 SO_REUSEADDR 却允许两个 socket 重复 bind 同一地址（后 bind
 * 者"接管"端口），所以用 ReplicaServer/HttpServer 做 blocker 构造不出"端口被占用"。这里用
 * SO_EXCLUSIVEADDRUSE 的原生 socket 独占 127.0.0.1:port：此后应用侧带 SO_REUSEADDR 的 bind 会失败
 * （实测 WSAGetLastError()=WSAEACCES），与 Linux 上 blocker 的效果一致。
 */
class ExclusivePortBlocker {
 public:
  explicit ExclusivePortBlocker(int port) : port_(port) {}
  ~ExclusivePortBlocker() { Close(); }
  ExclusivePortBlocker(const ExclusivePortBlocker &) = delete;
  auto operator=(const ExclusivePortBlocker &) -> ExclusivePortBlocker & = delete;

  auto Start() -> bool {
    if (socket_ != INVALID_SOCKET) {
      return true;
    }
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
      error_ = "WSAStartup failed";
      return false;
    }
    socket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_ == INVALID_SOCKET) {
      error_ = "socket() failed: " + std::to_string(WSAGetLastError());
      return false;
    }
    BOOL exclusive = TRUE;
    if (setsockopt(socket_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&exclusive),
                   sizeof(exclusive)) != 0) {
      error_ = "setsockopt(SO_EXCLUSIVEADDRUSE) failed: " + std::to_string(WSAGetLastError());
      Close();
      return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port_));
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    if (bind(socket_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
      error_ = "bind(127.0.0.1:" + std::to_string(port_) + ") failed: " + std::to_string(WSAGetLastError());
      Close();
      return false;
    }
    if (listen(socket_, 4) != 0) {
      error_ = "listen() failed: " + std::to_string(WSAGetLastError());
      Close();
      return false;
    }
    return true;
  }

  auto Error() const -> const std::string & { return error_; }

  void Close() {
    if (socket_ != INVALID_SOCKET) {
      closesocket(socket_);
      socket_ = INVALID_SOCKET;
    }
  }

 private:
  int port_;
  SOCKET socket_{INVALID_SOCKET};
  std::string error_;
};
#endif  // defined(_WIN32)

/** 最小合法单节点配置（kv 状态机、无持久化）。 */
auto MakeConfig(int port, int metrics_port = 0) -> replication::ReplicaConfig {
  replication::ReplicaConfig config;
  config.node_id = 0;
  config.port = port;
  config.metrics_port = metrics_port;
  config.state_machine = "kv";
  return config;
}

/** 统计 Prometheus 文本里某个 metric 的样本行数（`name{...}` 只应出现一次 = 未重复注册）。 */
auto CountSamples(const std::string &rendered, const std::string &name) -> int {
  const std::string needle = name + "{";
  int count = 0;
  for (auto position = rendered.find(needle); position != std::string::npos;
       position = rendered.find(needle, position + 1)) {
    count++;
  }
  return count;
}

/**
 * 依赖脚手架：状态机/WAL/transport 声明在 builder_ 之前，App 在测试函数里更晚声明 → 借用方
 * （App）先析构，满足 C15-6 / R-TH-07。
 */
class AppHarness {
 public:
  explicit AppHarness(replication::ReplicaConfig config) : config_(std::move(config)) {
    builder_.WithConfig(config_)
        .WithStateMachine(&state_machine_)
        .WithStorageEngine(&storage_)
        .WithTransport(&transport_);
  }
  AppHarness(const AppHarness &) = delete;
  auto operator=(const AppHarness &) -> AppHarness & = delete;

  auto Builder() -> ReplicaBuilder & { return builder_; }
  auto Config() -> replication::ReplicaConfig & { return config_; }
  auto StateMachine() -> CountingStateMachine & { return state_machine_; }

 private:
  replication::ReplicaConfig config_;
  CountingStateMachine state_machine_;
  MemoryWalStorage storage_;
  NullRaftTransport transport_;
  ReplicaBuilder builder_;
};

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 1. Build：READY、无网络副作用、App 自建 registry（S4 所有权）
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, BuildLeavesAppReadyWithoutStarting) {
  const int port = PickFreePort(28300);
  ASSERT_GT(port, 0);

  AppHarness harness(MakeConfig(port));
  std::string error = "sentinel";
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_TRUE(error.empty()) << error;

  EXPECT_EQ(app->State(), ReplicaAppState::kReady);
  EXPECT_STREQ(app->StateName(), "READY");
  EXPECT_FALSE(app->Running());
  EXPECT_TRUE(app->HasServer());
  EXPECT_EQ(app->Server().Port(), port);
  EXPECT_EQ(app->Server().Id(), 0);

  // S4 所有权：没有 WithMetrics 时 App 拥有 registry（Build 创建并移交），Start 前尚未注册。
  EXPECT_NE(app->Metrics(), nullptr);
  EXPECT_EQ(app->Deps().metrics, app->Metrics());
  EXPECT_TRUE(app->Metrics()->Render().empty()) << "SetMetrics 必须在 Start 第 4 步才发生";

  // Build 不 bind：同一端口可以再 Build 一个 App。
  AppHarness second(MakeConfig(port));
  std::string second_error;
  auto second_app = second.Builder().Build(&second_error);
  ASSERT_NE(second_app, nullptr) << second_error;
  EXPECT_EQ(second_app->State(), ReplicaAppState::kReady);
}

// ────────────────────────────────────────────────────────────────────────────
// 2. Start：RUNNING + 自有 registry 注册一次 + 二次 Start 拒绝
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, StartRunsAndRegistersOwnedMetricsExactlyOnce) {
  const int port = PickFreePort(28350);
  ASSERT_GT(port, 0);

  AppHarness harness(MakeConfig(port));
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_TRUE(app->Metrics()->Render().empty());

  HangWatchdog watchdog(std::chrono::seconds(30), "ReplicaApp::Start");
  ASSERT_TRUE(app->Start(&error)) << error;
  watchdog.Disarm();

  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);
  EXPECT_STREQ(app->StateName(), "RUNNING");
  EXPECT_TRUE(app->Running());

  // S4：SetMetrics 在 Start 第 4 步（HTTP 之后）只调用一次；同一 metric 只能有一个样本行。
  const auto rendered = app->Metrics()->Render();
  EXPECT_EQ(CountSamples(rendered, "raft_term"), 1) << rendered;
  EXPECT_EQ(CountSamples(rendered, "raft_commit_index"), 1) << rendered;
  EXPECT_EQ(CountSamples(rendered, "tcp_connections"), 1) << rendered;
  EXPECT_NE(rendered.find("node=\"0\""), std::string::npos) << rendered;

  // 二次 Start：状态不变、返回 false、原因里带当前状态。
  std::string second_error;
  EXPECT_FALSE(app->Start(&second_error));
  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);
  EXPECT_NE(second_error.find("RUNNING"), std::string::npos) << second_error;

  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
}

// ────────────────────────────────────────────────────────────────────────────
// 3. Stop：幂等、server 释放、不可重启
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, StopIsIdempotentReleasesServerAndBlocksRestart) {
  const int port = PickFreePort(28400);
  ASSERT_GT(port, 0);

  AppHarness harness(MakeConfig(port));
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_TRUE(app->Start(&error)) << error;

  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
  EXPECT_FALSE(app->Running());
  // Stop 顺序 T5：server 被 reset；registry 仍在（声明顺序保证 registry 晚于 server 析构）。
  EXPECT_FALSE(app->HasServer());
  EXPECT_NE(app->Metrics(), nullptr);

  // 重复 Stop（含 Shutdown 别名）安全。
  app->Stop();
  app->Shutdown();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);

  // Stop 释放了数据端口：新的 ReplicaServer 可以立刻 bind。
  {
    replication::ReplicaServer probe{0, port};
    EXPECT_TRUE(probe.Start()) << "Stop 后端口仍被占用（server 未 Shutdown）";
    probe.Shutdown();
  }

  // 终态不可重启。
  std::string restart_error;
  EXPECT_FALSE(app->Start(&restart_error));
  EXPECT_NE(restart_error.find("STOPPED"), std::string::npos) << restart_error;
}

// ────────────────────────────────────────────────────────────────────────────
// 4. Start 失败回滚：S1 端口占用（server.Start 失败）
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, StartFailureOnBoundPortRollsBackToFailed) {
  const int port = PickFreePort(28450);
  ASSERT_GT(port, 0);

#if defined(_WIN32)
  // Windows 的 SO_REUSEADDR 允许重复 bind（见 ExclusivePortBlocker 注释）：用独占 socket 占住端口，
  // 让 S1 的 bind 真正失败，保持"端口占用 → 回滚到 kFailed"的用例语义。
  ExclusivePortBlocker blocker(port);
  ASSERT_TRUE(blocker.Start()) << blocker.Error();
#else
  replication::ReplicaServer blocker{0, port};
  ASSERT_TRUE(blocker.Start());
#endif

  AppHarness harness(MakeConfig(port));
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;

  HangWatchdog watchdog(std::chrono::seconds(15), "Start failure rollback");
  EXPECT_FALSE(app->Start(&error));
  watchdog.Disarm();

  EXPECT_EQ(app->State(), ReplicaAppState::kFailed);
  EXPECT_STREQ(app->StateName(), "FAILED");
  EXPECT_NE(error.find("bind port"), std::string::npos) << error;

  // 回滚后不可重试；Stop 在 kFailed 上幂等（把终态收口为 kStopped）。
  std::string retry_error;
  EXPECT_FALSE(app->Start(&retry_error));
  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
  app->Stop();

#if defined(_WIN32)
  blocker.Close();
#else
  blocker.Shutdown();
#endif
}

// ────────────────────────────────────────────────────────────────────────────
// 5. Start 失败回滚：S3 HTTP 启动失败（逆序关闭已启动的 Raft/server）
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, HttpStartFailureRollsBackStartedServer) {
  const int port = PickFreePort(28500);
  const int metrics_port = PickFreePort(28550);
  ASSERT_GT(port, 0);
  ASSERT_GT(metrics_port, 0);
  ASSERT_NE(port, metrics_port);

  // 占住 metrics 端口，让 App 的 HttpServer::Start 失败。
#if defined(_WIN32)
  // 同 StartFailureOnBoundPortRollsBackToFailed：Windows 的 SO_REUSEADDR 会让 HttpServer blocker 与应用侧
  // 重复 bind 成功，这里用独占 socket 占住 metrics 端口，让 S3 的 HttpServer::Start 真正失败。
  ExclusivePortBlocker blocker(metrics_port);
  ASSERT_TRUE(blocker.Start()) << blocker.Error();
#else
  replication::HttpServer blocker(metrics_port);
  blocker.Route("/healthz", []() { return replication::HttpResponse{200, "ok\n"}; });
  std::string blocker_error;
  ASSERT_TRUE(blocker.Start(&blocker_error)) << blocker_error;
#endif

  // App 侧 HTTP 只登记不 Start（Build 契约）；它在 App 之前声明 → 借用生命周期成立。
  replication::HttpServer http(metrics_port);
  AppHarness harness(MakeConfig(port, metrics_port));
  harness.Builder().WithHttp(&http);

  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;

  HangWatchdog watchdog(std::chrono::seconds(20), "HTTP failure rollback");
  EXPECT_FALSE(app->Start(&error));
  watchdog.Disarm();

  EXPECT_EQ(app->State(), ReplicaAppState::kFailed);
  EXPECT_NE(error.find("http"), std::string::npos) << error;

  // 关键证据：S1/S2 已启动的 server 必须被逆序回滚关闭 → 数据端口立刻可重新 bind。
  {
    replication::ReplicaServer probe{0, port};
    EXPECT_TRUE(probe.Start()) << "HTTP 失败后 server（Raft/accept）没有被回滚关闭";
    probe.Shutdown();
  }

  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
#if defined(_WIN32)
  blocker.Close();
#else
  blocker.Stop();
#endif
}

// ────────────────────────────────────────────────────────────────────────────
// 6. 析构自动 Shutdown
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, DestructorStopsRunningAppWithoutHanging) {
  const int port = PickFreePort(28600);
  ASSERT_GT(port, 0);

  AppHarness harness(MakeConfig(port));
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_TRUE(app->Start(&error)) << error;
  ASSERT_TRUE(app->Running());

  {
    HangWatchdog watchdog(std::chrono::seconds(15), "~ReplicaApp（运行中直接析构）");
    app.reset();  // 析构自动 Shutdown（不显式调 Stop）
    watchdog.Disarm();
  }

  // 析构后端口释放（accept/worker/Raft/WalWriter 线程都已 join）。
  {
    replication::ReplicaServer probe{0, port};
    EXPECT_TRUE(probe.Start()) << "析构没有释放数据端口（后台线程仍存活）";
    probe.Shutdown();
  }
}

TEST(ReplicaAppTest, DestructorBeforeStartDoesNotBindPort) {
  const int port = PickFreePort(28650);
  ASSERT_GT(port, 0);

  {
    AppHarness harness(MakeConfig(port));
    std::string error;
    auto app = harness.Builder().Build(&error);
    ASSERT_NE(app, nullptr) << error;
    // 不 Start 直接析构：Build 不 bind，应无副作用。
  }

  replication::ReplicaServer probe{0, port};
  EXPECT_TRUE(probe.Start());
  probe.Shutdown();
}

TEST(ReplicaAppTest, StartWithRaftDisabledKeepsPassiveReplica) {
  // P7 P0-1 / S6：replicationd 无 --peers 时是"被动副本"（外部 BusTub leader 只发
  // AppendEntries）。配置会被规范化为单节点 {port}，若 App 无条件 StartRaft 就会自己
  // 选成 leader；WithStartRaft(false) 必须保持"不选举"的历史行为。
  const int port = PickFreePort(28670);
  ASSERT_GT(port, 0);

  AppHarness harness(MakeConfig(port));  // peers 空 → 规范化 {port}，默认会选成 leader
  harness.Builder().WithStartRaft(false);
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;

  HangWatchdog watchdog(std::chrono::seconds(30), "ReplicaApp::Start(passive)");
  ASSERT_TRUE(app->Start(&error)) << error;
  watchdog.Disarm();
  EXPECT_TRUE(app->Running());

  // 单节点 + Raft 循环在默认 300ms 选举超时内必成 leader；等两个超时仍应为 follower。
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  EXPECT_EQ(app->Server().LeaderId(), -1);
  EXPECT_EQ(app->Server().Term(), 0);
  EXPECT_EQ(app->Server().GetRole(), replication::Role::FOLLOWER);

  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
}

// ────────────────────────────────────────────────────────────────────────────
// 7. Run() 前置条件
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, RunRejectsWhenNotRunning) {
  const int port = PickFreePort(28700);
  ASSERT_GT(port, 0);

  AppHarness harness(MakeConfig(port));
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;

  ReplicaRunOptions options;
  options.sql = "SELECT 1;";
  EXPECT_EQ(app->Run(options), 2);
}

TEST(ReplicaAppTest, RunRejectsNonSqlStateMachine) {
  const int port = PickFreePort(28750);
  ASSERT_GT(port, 0);

  AppHarness harness(MakeConfig(port));
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_TRUE(app->Start(&error)) << error;

  ReplicaRunOptions options;
  options.sql = "SELECT 1;";
  EXPECT_EQ(app->Run(options), 2);

  app->Stop();
}

// ────────────────────────────────────────────────────────────────────────────
// 8. SQL 模式：txn monitor 启动/join + one-shot 写语句
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, SqlAppStartsTxnMonitorAndRunsOneShot) {
  const int port = PickFreePort(28800);
  ASSERT_GT(port, 0);

  auto config = MakeConfig(port);
  config.state_machine = "sql";
  const auto dir = TempDir("sql_app");
  config.db_path = (std::filesystem::path(dir) / "node.db").string();

  // 依赖声明在 App 之前（借用生命周期）。单节点要选出 leader 并提交 leader no-op，
  // 必须挂真实 WAL 并启动组提交线程：S3 Builder 只负责装配（B7-11），恢复入口
  // （B7-13 RecoverFromWal）S4 仍由调用方在 Start() 前执行（与 main.cpp 次序一致）。
  replication::WalFile wal_file((std::filesystem::path(dir) / "wal.log").string());
  std::string error;
  ASSERT_TRUE(wal_file.Open(&error)) << error;
  NullRaftTransport transport;
  SqlCommandStateMachine state_machine(config.db_path, 0);

  ReplicaBuilder builder;
  builder.WithConfig(config)
      .WithStateMachine(&state_machine)
      .WithStorageEngine(&wal_file)
      .WithTransport(&transport)
      .WithSqlHandler([](const replication::SqlRequest & /*request*/) {
        replication::SqlReply reply;
        reply.success = false;
        reply.not_leader = true;
        reply.leader_id = -1;
        return reply;
      });

  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  // S4：Builder 识别 SQL 状态机，App 的 txn monitor / Run 通过借用指针使用它。
  EXPECT_EQ(app->Deps().sql_state_machine, &state_machine);

  ASSERT_TRUE(app->Server().RecoverFromWal(&error)) << error;

  HangWatchdog watchdog(std::chrono::seconds(30), "SQL App Start/Stop（含 txn monitor join）");
  ASSERT_TRUE(app->Start(&error)) << error;
  EXPECT_TRUE(app->Running());
  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);

  // one-shot 写语句：等 leader → Propose → ExecuteLeaderSql，返回 0。
  ReplicaRunOptions options;
  options.sql = "CREATE TABLE t(v int);";
  options.wait_ms = 5000;
  EXPECT_EQ(app->Run(options), 0);

  app->Stop();  // T2：txn monitor join 必须在 server Shutdown 之前完成
  watchdog.Disarm();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
}

// ────────────────────────────────────────────────────────────────────────────
// 9. Phase 7 P1：归档调度器随 App 启停（object_store_uri 非空时）
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, ArchiveCoordinatorStartsAndStopsWithApp) {
  const int port = PickFreePort(28900);
  ASSERT_GT(port, 0);

  const auto root = TempDir("archive_coordinator_app");
  const auto data_dir = (std::filesystem::path(root) / "raft").string();
  const auto snapshot_dir = (std::filesystem::path(root) / "snap").string();
  std::error_code ignored;
  std::filesystem::create_directories(data_dir, ignored);
  std::filesystem::create_directories(snapshot_dir, ignored);

  auto config = MakeConfig(port);
  config.data_dir = data_dir;
  config.snapshot_dir = snapshot_dir;
  config.object_store_uri = PathToFileUri((std::filesystem::path(root) / "object-store").string());

  AppHarness harness(config);
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  // object_store_uri 非空 + 至少一个本地归档目录 → Build 创建归档服务 + 调度器（未启动）。
  ASSERT_TRUE(app->HasArchives());
  ASSERT_TRUE(app->HasCoordinator());
  EXPECT_TRUE(app->Coordinator()->Enabled());
  EXPECT_FALSE(app->Coordinator()->Running());
  EXPECT_STREQ(app->Coordinator()->StateName(), "NEW");

  ASSERT_TRUE(app->Start(&error)) << error;
  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);
  EXPECT_TRUE(app->Coordinator()->Running());
  EXPECT_STREQ(app->Coordinator()->StateName(), "RUNNING");
  auto status = app->Coordinator()->Status();
  EXPECT_TRUE(status.enabled);
  EXPECT_GT(status.queue_capacity, 0);
  EXPECT_EQ(status.queue_depth, 0);

  app->Stop();  // 顺序契约：coordinator.Stop(flush) 先于 server.Shutdown
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
  EXPECT_FALSE(app->HasServer());
  EXPECT_FALSE(app->Coordinator()->Running());
  EXPECT_STREQ(app->Coordinator()->StateName(), "STOPPED");
  // Stop(flush) 把状态持久化到 <data_dir>/archive_state.json。
  const auto state_path = std::filesystem::path(data_dir) / "archive_state.json";
  EXPECT_TRUE(std::filesystem::exists(state_path)) << state_path;
}

// ────────────────────────────────────────────────────────────────────────────
// P0-5：/readyz 统一语义（进程存活 + 未 FENCE + Raft 已启动 + 有 leader）
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaAppTest, ReadinessMatrixCoversAllFourConditions) {
  using replication::EvaluateReadiness;
  using replication::ReadinessInputs;
  using replication::ReadinessReason;

  const auto make = [](bool alive, bool fenced, bool raft_started, bool has_leader) {
    ReadinessInputs inputs;
    inputs.process_alive = alive;
    inputs.fenced = fenced;
    inputs.raft_started = raft_started;
    inputs.has_leader = has_leader;
    return inputs;
  };

  // 正常：四项全满足 → 200 ready。
  auto readiness = EvaluateReadiness(make(true, false, true, true));
  EXPECT_TRUE(readiness.ready);
  EXPECT_EQ(readiness.reason, ReadinessReason::kReady);
  EXPECT_EQ(readiness.HttpStatus(), 200);
  EXPECT_EQ(readiness.Body(), "ready\n");

  // 未选主：Raft 已启动但 LeaderId < 0 → 503 no leader。
  readiness = EvaluateReadiness(make(true, false, true, false));
  EXPECT_FALSE(readiness.ready);
  EXPECT_EQ(readiness.reason, ReadinessReason::kNoLeader);
  EXPECT_EQ(readiness.HttpStatus(), 503);
  EXPECT_EQ(readiness.Body(), "no leader\n");

  // Raft 未启动（Builder 已 Build 但未 Start / Start 未完成）→ 503 raft not started。
  readiness = EvaluateReadiness(make(true, false, false, true));
  EXPECT_FALSE(readiness.ready);
  EXPECT_EQ(readiness.reason, ReadinessReason::kRaftNotStarted);
  EXPECT_EQ(readiness.Body(), "raft not started\n");

  // FENCE 优先级高于"未启动/未选主"（数据安全终态必须先暴露）。
  readiness = EvaluateReadiness(make(true, true, false, false));
  EXPECT_FALSE(readiness.ready);
  EXPECT_EQ(readiness.reason, ReadinessReason::kFenced);
  EXPECT_EQ(readiness.Body(), "fenced\n");

  // 进程不活优先于一切。
  readiness = EvaluateReadiness(make(false, true, true, true));
  EXPECT_FALSE(readiness.ready);
  EXPECT_EQ(readiness.reason, ReadinessReason::kProcessNotAlive);
  EXPECT_EQ(readiness.Body(), "process not alive\n");
}

// P2-2a：friend 探针收敛到 replica_probe.{h,cpp} 后，探针仍能读到 Raft 的三个只读信号。
TEST(ReplicaAppTest, ReplicaProbeReportsLeaderAndStarted) {
  const int port = PickFreePort(29100);
  ASSERT_GT(port, 0);
  const auto root = TempDir("replica_probe");

  ReplicaBuilder builder;
  builder.WithConfig(MakeOwnedSqlConfig(root, port, 0)).WithOwnedRuntime();
  std::string error;
  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_TRUE(app->Start(&error)) << error;

  // 单节点在有限时间内选出 leader；探针只读，不改任何生命周期状态。
  ASSERT_TRUE(WaitUntil([&] { return app->Server().LeaderId() >= 0; }, 10000));
  const auto probe = replication::ProbeReplicaServer(app->Server());
  EXPECT_FALSE(probe.fenced) << "初始不应处于安装失败 fence";
  EXPECT_TRUE(probe.raft_started) << "StartRaft 成功后 RaftStarted 必须为 true";
  EXPECT_TRUE(probe.has_leader) << "单节点应已选出 leader";

  // 类入口与兼容自由函数同源（同一实现，结果逐项相等）。
  const auto via_class = replication::ReplicaProbe(app->Server()).Collect();
  EXPECT_EQ(via_class.fenced, probe.fenced);
  EXPECT_EQ(via_class.raft_started, probe.raft_started);
  EXPECT_EQ(via_class.has_leader, probe.has_leader);

  app->Stop();
}

TEST(ReplicaAppTest, ReadyzProductionRouteReportsReadyFencedNoLeaderAndNotStarted) {
  // ── 1) 正常：单节点 SQL App 选出 leader 后 /readyz = 200 ready ─────────────
  const int port = PickFreePort(28900);
  const int metrics_port = PickFreePort(28940);
  ASSERT_GT(port, 0);
  ASSERT_GT(metrics_port, 0);
  ASSERT_NE(port, metrics_port);
  const auto root = TempDir("readyz_normal");

  {
    ReplicaBuilder builder;
    builder.WithConfig(MakeOwnedSqlConfig(root, port, metrics_port)).WithOwnedRuntime();
    std::string error;
    auto app = builder.Build(&error);
    ASSERT_NE(app, nullptr) << error;
    ASSERT_NE(app->Http(), nullptr) << "metrics_port>0 时 Builder 必须创建并登记 HTTP";
    ASSERT_TRUE(app->Start(&error)) << error;

    int status = 0;
    std::string body;
    const auto became_ready = WaitUntil(
        [&] {
          body = HttpGet(metrics_port, "/readyz", &status);
          return status == 200;
        },
        10000);
    EXPECT_TRUE(became_ready) << "单节点应在有限时间内 ready；status=" << status << " body=" << body;
    EXPECT_EQ(status, 200);
    EXPECT_EQ(body, "ready\n");

    // 生产装配（App/Builder）与纯判定同源：同一时刻返回同一个结论。
    auto *sql_state_machine = app->Deps().sql_state_machine;
    ASSERT_NE(sql_state_machine, nullptr);
    auto readiness = EvaluateReadiness(*app, sql_state_machine);
    EXPECT_TRUE(readiness.ready);
    EXPECT_EQ(readiness.HttpStatus(), 200);

    // /healthz 只表示进程活着：ready 时应为 200。
    EXPECT_EQ(HttpGet(metrics_port, "/healthz", &status), "ok\n");
    EXPECT_EQ(status, 200);

    // ── 2) FENCE：SQL 状态机 Fenced() 后 /readyz 必须 503 fenced（即使仍有 leader）──
    sql_state_machine->Fence("p0-5 readyz test");
    EXPECT_EQ(HttpGet(metrics_port, "/readyz", &status), "fenced\n");
    EXPECT_EQ(status, 503);
    readiness = EvaluateReadiness(*app, sql_state_machine);
    EXPECT_FALSE(readiness.ready);
    EXPECT_EQ(readiness.reason, replication::ReadinessReason::kFenced);
    // /healthz 仍 200：进程活着不等于可服务。
    EXPECT_EQ(HttpGet(metrics_port, "/healthz", &status), "ok\n");
    EXPECT_EQ(status, 200);

    app->Stop();
    // Stop 之后 server 已 reset：进程活着但 Raft 服务不在 → raft not started。
    readiness = EvaluateReadiness(*app, sql_state_machine);
    EXPECT_FALSE(readiness.ready);
    EXPECT_EQ(readiness.reason, replication::ReadinessReason::kRaftNotStarted);
  }

  // ── 3) 未选主：被动副本（WithStartRaft(false)）Start 成功但不选举 ─────────────
  const int passive_port = PickFreePort(28980);
  const int passive_metrics_port = PickFreePort(29020);
  ASSERT_GT(passive_port, 0);
  ASSERT_GT(passive_metrics_port, 0);
  ASSERT_NE(passive_port, passive_metrics_port);
  const auto passive_root = TempDir("readyz_passive");

  {
    ReplicaBuilder builder;
    builder.WithConfig(MakeOwnedSqlConfig(passive_root, passive_port, passive_metrics_port));
    builder.WithOwnedRuntime().WithStartRaft(false);
    std::string error;
    auto app = builder.Build(&error);
    ASSERT_NE(app, nullptr) << error;
    ASSERT_TRUE(app->Start(&error)) << error;
    EXPECT_EQ(app->Server().LeaderId(), -1) << "被动副本不启动选举，不应自己当选 leader";

    int status = 0;
    const auto body = HttpGet(passive_metrics_port, "/readyz", &status);
    EXPECT_EQ(status, 503);
    EXPECT_EQ(body, "no leader\n");
    auto readiness = EvaluateReadiness(*app, app->Deps().sql_state_machine);
    EXPECT_FALSE(readiness.ready);
    EXPECT_EQ(readiness.reason, replication::ReadinessReason::kNoLeader);
    app->Stop();
  }

  // ── 4) Raft 未启动：Build 成功但还没 Start（kReady）→ raft not started ───────
  const int idle_port = PickFreePort(29060);
  ASSERT_GT(idle_port, 0);
  const auto idle_root = TempDir("readyz_idle");
  {
    ReplicaBuilder builder;
    builder.WithConfig(MakeOwnedSqlConfig(idle_root, idle_port, 0)).WithOwnedRuntime();
    std::string error;
    auto app = builder.Build(&error);
    ASSERT_NE(app, nullptr) << error;
    ASSERT_EQ(app->State(), ReplicaAppState::kReady);
    auto readiness = EvaluateReadiness(*app, app->Deps().sql_state_machine);
    EXPECT_FALSE(readiness.ready);
    EXPECT_EQ(readiness.reason, replication::ReadinessReason::kRaftNotStarted);
    EXPECT_EQ(readiness.HttpStatus(), 503);
  }
}

}  // namespace bustub::replica
