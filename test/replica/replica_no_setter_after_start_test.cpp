//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_no_setter_after_start_test.cpp
//
// Identification: test/replica/replica_no_setter_after_start_test.cpp
//
// Phase 5 S6：ReplicaApp 启动后"配置冻结"契约测试（doc22 §8.1 / C15-8）。
//
// 背景：ReplicaServer 的 20 个装配 setter 保留为兼容 API（61 API 冻结），
// 运行期调用只允许"兼容 + 告警"，不允许改运行状态（doc22 §6.4）。本文件从
// ReplicaApp（Phase 5 composition root）的角度验证这条契约：
//
//   1. Start 成功后调用 SetStateMachine / SetTransport / SetSnapshotStore /
//      SetClusterPorts：不抛异常、各打一条 setter_after_start 告警（op=<setter> +
//      reason=config_frozen_after_start）；App 仍是 RUNNING、server 仍持有监听端口、
//      角色不变，并且仍能提交/线性一致读；
//   2. 二次 Start 仍按"已经在跑"拒绝，且拒绝后状态仍是 RUNNING（不会被 setter 弄成
//      FAILED/STOPPED）；
//   3. Start 之前调用同样的 4 个 setter 是合法装配顺序：不告警、Start 仍能成功。
//
// 用例依赖与嵌入式测试相同：InMemoryRaftTransport 的假 peer 负责多数派应答，
// 入站监听是真实 loopback socket（Start 会 bind），所以用 PickFreePort 探测端口。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_builder.h"
#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/raft_types.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_storage.h"

namespace bustub::replica {

namespace {

// ── 通用测试工具 ────────────────────────────────────────────────────────────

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

auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    replication::ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/** 当前阶段（只给 watchdog 超时诊断用，正常路径不输出）。 */
std::atomic<const char *> g_stage{"init"};

void Stage(const char *stage) { g_stage.store(stage, std::memory_order_relaxed); }

class HangWatchdog {
 public:
  HangWatchdog(std::chrono::milliseconds timeout, std::string what) : what_(std::move(what)) {
    thread_ = std::thread([this, timeout]() {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (!done_.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() >= deadline) {
          std::fprintf(stderr, "\n[replica_no_setter_after_start_test] watchdog timeout: %s (stage=%s)\n",
                       what_.c_str(), g_stage.load(std::memory_order_relaxed));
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
 * 捕获 Logger 输出（与 s4_lifecycle_regression_test 同款）。
 * Logger::Event 持自己的 sink_latch_ 调 sink，所以 sink 里不得再调 Logger。
 */
class LogCapture {
 public:
  LogCapture() {
    replication::Logger::SetSink([this](const std::string &line) {
      std::scoped_lock lock(mutex_);
      lines_.push_back(line);
    });
  }
  ~LogCapture() { replication::Logger::SetSink({}); }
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

// ── 测试替身 ────────────────────────────────────────────────────────────────

/** 内存 WalStorage：不落盘；server 借用并创建 WalWriter（由 RecoverFromWal 启动）。 */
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

/** InMemoryRaftTransport + 永远成功应答的假 peer（单节点 App 也能选主/提交）。 */
class FakeQuorumPeers {
 public:
  FakeQuorumPeers() {
    transport_.vote_handler = [](int /*peer*/, const replication::RequestVoteRequest &request,
                                 replication::RequestVoteReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->granted = true;
      return true;
    };
    transport_.append_handler = [](int /*peer*/, const replication::AppendEntriesRequest &request,
                                   replication::AppendEntriesReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->success = true;
      reply->match_index = request.prev_log_index + static_cast<int>(request.entries.size());
      return true;
    };
  }

  auto Transport() -> replication::InMemoryRaftTransport * { return &transport_; }

 private:
  replication::InMemoryRaftTransport transport_;
};

auto MakeConfig(int port, const std::vector<int> &ports) -> replication::ReplicaConfig {
  replication::ReplicaConfig config;
  config.node_id = 0;
  config.port = port;
  config.peers = ports;
  config.state_machine = "kv";
  config.election_timeout_ms = 200;
  config.heartbeat_ms = 50;
  return config;
}

}  // namespace

// ── P4a：本文件**不迁移**到 ReplicaBuilder ──────────────────────────────────
// 两个用例的断言对象就是"ReplicaServer 20 个配置 setter 的兼容语义"：
//   1) Start 之后调用 Set* 只告警、不改运行状态（C15-8 配置冻结 / A-25）；
//   2) Start 之前调用 Set* 是合法装配顺序、不告警。
// Builder 的固定装配序列发生在 Build（Start 之前）且每个 setter 只调用一次，无法表达
// "运行期再次调用 setter"的兼容行为；因此保留旧 setter 路径（签名/行为未变），并局部
// 关闭 deprecation 警告，保证 -Werror=deprecated-declarations 下仍可编译。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

// ────────────────────────────────────────────────────────────────────────────
// 1. Start 之后调用 4 个装配 setter：只告警，不改运行状态
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaNoSetterAfterStartTest, RuntimeSettersWarnWithoutChangingRunningState) {
  const int port = PickFreePort(35100);
  ASSERT_GT(port, 0);
  const std::vector<int> ports{port, port + 1, port + 2};

  HangWatchdog watchdog(std::chrono::seconds(120), "运行期 setter + App 停机");

  replication::KvStateMachine state_machine;
  MemoryWalStorage storage;
  FakeQuorumPeers peers;

  ReplicaBuilder builder;
  builder.WithConfig(MakeConfig(port, ports))
      .WithStateMachine(&state_machine)
      .WithStorageEngine(&storage)
      .WithTransport(peers.Transport());

  std::string error;
  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  Stage("build done");
  ASSERT_TRUE(app->Server().RecoverFromWal(&error)) << error;
  Stage("recover done");
  ASSERT_TRUE(app->Start(&error)) << error;
  Stage("start done");
  ASSERT_TRUE(WaitUntil(
      [&app] {
        return app->Server().GetRole() == replication::Role::LEADER && app->Server().CurrentTermCommitted();
      },
      5000));
  Stage("leader ready");

  const auto state_before = app->State();
  const auto role_before = app->Server().GetRole();
  ASSERT_EQ(state_before, ReplicaAppState::kRunning);
  ASSERT_EQ(role_before, replication::Role::LEADER);

  LogCapture capture;
  // 4 个 setter 的返回类型都是 void：这里断言"不抛异常"（兼容语义 = 不拒绝、不 assert）。
  EXPECT_NO_THROW({
    app->Server().SetStateMachine(&state_machine);
    Stage("set state machine done");
    app->Server().SetTransport(peers.Transport());
    Stage("set transport done");
    app->Server().SetSnapshotStore(nullptr);
    Stage("set snapshot store done");
    app->Server().SetClusterPorts(ports);
    Stage("set cluster ports done");
  });

  // 每个 setter 各一条 setter_after_start 告警（C15-8：运行期 setter 只告警、不改行为）。
  EXPECT_EQ(capture.Count("setter_after_start"), std::size_t{4}) << capture.Text();
  EXPECT_GE(capture.Count("op=SetStateMachine"), std::size_t{1}) << capture.Text();
  EXPECT_GE(capture.Count("op=SetTransport"), std::size_t{1}) << capture.Text();
  EXPECT_GE(capture.Count("op=SetSnapshotStore"), std::size_t{1}) << capture.Text();
  EXPECT_GE(capture.Count("op=SetClusterPorts"), std::size_t{1}) << capture.Text();
  EXPECT_EQ(capture.Count("reason=config_frozen_after_start"), std::size_t{4}) << capture.Text();

  // 运行状态不变：App 仍 RUNNING、server 仍在、端口/角色不变。
  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);
  EXPECT_TRUE(app->Running());
  EXPECT_FALSE(app->IsTerminal());
  EXPECT_TRUE(app->HasServer());
  EXPECT_EQ(app->Server().Port(), port);
  EXPECT_EQ(app->Server().GetRole(), replication::Role::LEADER);

  // 二次 Start 仍按"已在运行"拒绝；拒绝后状态仍是 RUNNING（没有被 setter 改成 FAILED）。
  EXPECT_FALSE(app->Start(&error)) << "运行中的 App 二次 Start 必须被拒绝";
  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);
  EXPECT_NE(error.find("RUNNING"), std::string::npos) << error;

  // 仍能提交与线性一致读：证明 setter 没有让 server 失效。
  EXPECT_TRUE(WaitUntil([&app] { return app->Server().CurrentTermCommitted(); }, 3000));
  Stage("before propose");
  const auto propose_reply = app->Server().Propose("after_setters=ok", 1);
  Stage("after propose");
  EXPECT_TRUE(propose_reply.success) << "term=" << propose_reply.term;
  ASSERT_TRUE(WaitUntil(
      [&app] { return app->Server().LastApplied() == app->Server().CommitIndex(); }, 5000));
  Stage("applied");
  replication::QueryRequest query;
  query.term = app->Server().Term();
  query.key = "after_setters";
  const auto query_reply = app->Server().Query(query);
  Stage("after query");
  EXPECT_TRUE(query_reply.success) << "运行期 setter 之后 ReadIndex 仍应成功";
  EXPECT_EQ(query_reply.value, "ok");

  // 入站监听仍在服务（另起一个 TcpTransport 客户端做状态查询，验证 listener 没被 setter 关掉）。
  {
    replication::TcpTransport client{ports};
    int log_size = -1;
    int commit_index = -1;
    EXPECT_TRUE(client.QueryStatus(0, &log_size, &commit_index)) << "运行期 setter 不应影响入站 RPC";
  }
  Stage("after status query");

  app->Stop();
  Stage("after stop");
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
  watchdog.Disarm();
}

// ────────────────────────────────────────────────────────────────────────────
// 2. Start 之前的 setter 是正常装配：不告警，且 Start 仍成功
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaNoSetterAfterStartTest, SettersBeforeStartDoNotWarn) {
  const int port = PickFreePort(35200);
  ASSERT_GT(port, 0);
  const std::vector<int> ports{port, port + 1, port + 2};

  HangWatchdog watchdog(std::chrono::seconds(120), "Start 前 setter + App 生命周期");

  replication::KvStateMachine state_machine;
  MemoryWalStorage storage;
  FakeQuorumPeers peers;

  ReplicaBuilder builder;
  builder.WithConfig(MakeConfig(port, ports))
      .WithStateMachine(&state_machine)
      .WithStorageEngine(&storage)
      .WithTransport(peers.Transport());

  std::string error;
  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_EQ(app->State(), ReplicaAppState::kReady);

  LogCapture capture;
  app->Server().SetStateMachine(&state_machine);
  app->Server().SetTransport(peers.Transport());
  app->Server().SetSnapshotStore(nullptr);
  app->Server().SetClusterPorts(ports);
  EXPECT_EQ(capture.Count("setter_after_start"), std::size_t{0})
      << "Start 之前的 setter 属于正常装配顺序，不应告警：" << capture.Text();

  ASSERT_TRUE(app->Server().RecoverFromWal(&error)) << error;
  ASSERT_TRUE(app->Start(&error)) << error;
  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);
  ASSERT_TRUE(WaitUntil(
      [&app] { return app->Server().GetRole() == replication::Role::LEADER; }, 5000));
  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
  watchdog.Disarm();
}

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

}  // namespace bustub::replica
