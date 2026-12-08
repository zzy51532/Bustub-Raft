//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_embedded_test.cpp
//
// Identification: test/replica/replica_embedded_test.cpp
//
// Phase 5 S6：嵌入式（in-process）ReplicaApp 端到端测试。
//
// 覆盖场景（全部经 ReplicaBuilder 装配，不再手工 new ReplicaServer/逐 setter 装配）：
//   1. KV 状态机 + InMemoryRaftTransport：
//      Build（不 bind 端口、不起后台线程）→ Start → 选主/提交 no-op → Propose → Query
//      （严格 ReadIndex）→ Stop 幂等 → 端口释放；
//   2. 重启恢复：真实 WalFile 落盘，关停后用同一目录重建 App；RecoverFromWal 之后
//      重新选主并把 KV 状态机追回到关停前的状态；
//   3. SQL 状态机 + SqlReplicaService：
//      HandleSql(CREATE/INSERT/SELECT) 与 ReplicaApp::Run() 的 one-shot 写/读两条路径，
//      证明嵌入式 SQL 模式的装配（handler / consensus 端口）是可用的。
//
// 测试边界：
//   - config.peers 里的 3 个端口只为满足集群配置：出站 RPC 全部走 InMemoryRaftTransport
//     的假 peer（vote/append 成功），因此不需要真实 socket 集群；
//   - 入站监听仍是真实 loopback socket（Start 会 bind），所以用 PickFreePort 探测可用端口；
//   - 依赖对象声明在 App 之前（借用方 App 先析构，满足 C15-6 / R-TH-07）；
//   - 每个用例使用独立端口段与独立临时目录，可重复运行。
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

#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_builder.h"
#include "bustub_replica/sql_command.h"
#include "bustub_replica/sql_replica_service.h"
#include "bustub_replica/sql_state_machine.h"
#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/raft_messages.h"
#include "replication/raft_transport.h"
#include "replication/raft_types.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"

namespace bustub::replica {

namespace {

// ── 通用测试工具 ────────────────────────────────────────────────────────────

/** 轮询等待（20ms 粒度；与既有复制测试一致）。 */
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

/** 端口探测（与 replica_app_test 同一手法）：临时 ReplicaServer 试 bind 后立刻释放。 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    replication::ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/** 临时目录（先清空，保证用例跨次运行可重复）。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_replica_embedded_test" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir);
  return dir.string();
}

/**
 * 防挂起看门狗（与 replica_app_test / s4_lifecycle_regression_test 同款）：
 * Start/Stop 的 join 不返回时 abort，让 CI 判红而不是把整个流水线卡死。
 */
class HangWatchdog {
 public:
  HangWatchdog(std::chrono::milliseconds timeout, std::string what) : what_(std::move(what)) {
    thread_ = std::thread([this, timeout]() {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (!done_.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() >= deadline) {
          std::fprintf(stderr, "\n[replica_embedded_test] watchdog timeout: %s\n", what_.c_str());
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

// ── 测试替身 ────────────────────────────────────────────────────────────────

/** 内存 WalStorage：不落盘；server 借用它并创建 WalWriter（组提交线程由 RecoverFromWal 启动）。 */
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

/**
 * InMemoryRaftTransport + "永远投赞成票/成功复制"的假 peer。
 *
 * 用于单节点嵌入式 App：config.peers 仍是 3 个（选举 quorum=2），但所有出站 RPC
 * 直接在本进程内成功应答，因此既不需要 socket 集群，又保留了 Raft 的多数派语义。
 */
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
    transport_.snapshot_handler = [](int /*peer*/, const replication::SnapshotChunkRequest & /*request*/,
                                     replication::SnapshotChunkReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->success = true;
      reply->installed = true;
      return true;
    };
  }

  auto Transport() -> replication::InMemoryRaftTransport * { return &transport_; }

 private:
  replication::InMemoryRaftTransport transport_;
};

/**
 * 后绑定的一致性端口：SqlReplicaService 需要 ReplicaServer*（Propose/Query/Term），
 * 而 ReplicaServer 要等 Builder::Build() 成功后才存在；Build 期间只登记 SQL handler
 * 不会调用它，所以 Build 之后再 Bind 即可。
 */
class LateBoundConsensus final : public SqlConsensusPort {
 public:
  void Bind(replication::ReplicaServer *server) { server_ = server; }

  auto Propose(const std::string &payload, lsn_t lsn) -> replication::ProposeReply override {
    return server_->Propose(payload, lsn);
  }
  auto Query() -> replication::QueryReply override {
    replication::QueryRequest request;  // key 为空：只做 ReadIndex 探针
    return server_->Query(request);
  }
  auto Term() -> int override { return server_->Term(); }
  auto LeaderId() -> int override { return server_->LeaderId(); }
  auto LastApplied() -> int override { return server_->LastApplied(); }
  auto IsLeader() -> bool override { return server_->GetRole() == replication::Role::LEADER; }

 private:
  replication::ReplicaServer *server_{nullptr};
};

/** 嵌入式配置：3 个 peer（self=0），时序参数取小值让用例在一两秒内完成。 */
auto MakeConfig(int port, const std::vector<int> &ports, const std::string &state_machine)
    -> replication::ReplicaConfig {
  replication::ReplicaConfig config;
  config.node_id = 0;
  config.port = port;
  config.peers = ports;
  config.state_machine = state_machine;
  config.election_timeout_ms = 200;
  config.heartbeat_ms = 50;
  return config;
}

/** 等 leader 就绪且本任期的 leader no-op 已提交（之后才允许 ReadIndex 读/写）。 */
auto WaitLeaderReady(ReplicaApp *app, int timeout_ms) -> bool {
  return WaitUntil(
      [app] {
        return app->Server().GetRole() == replication::Role::LEADER && app->Server().CurrentTermCommitted();
      },
      timeout_ms);
}

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 1. KV 嵌入式 App：Build → Start → Propose → Query → Stop
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaEmbeddedTest, KvAppBuildStartProposeQueryStop) {
  const int port = PickFreePort(34100);
  ASSERT_GT(port, 0);
  const std::vector<int> ports{port, port + 1, port + 2};

  HangWatchdog watchdog(std::chrono::seconds(120), "KV 嵌入式 App 生命周期");

  replication::KvStateMachine state_machine;
  MemoryWalStorage storage;
  FakeQuorumPeers peers;

  ReplicaBuilder builder;
  builder.WithConfig(MakeConfig(port, ports, "kv"))
      .WithStateMachine(&state_machine)
      .WithStorageEngine(&storage)
      .WithTransport(peers.Transport());

  std::string error;
  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_EQ(app->State(), ReplicaAppState::kReady);
  EXPECT_TRUE(app->HasServer());

  // Build 只装配：端口还没被占用（对比 Start 之后）。
  {
    replication::ReplicaServer probe{0, port};
    EXPECT_TRUE(probe.Start()) << "Builder::Build 不应提前 bind 端口";
    probe.Shutdown();
  }

  // 与 main.cpp A10 同序：先 RecoverFromWal（启动组提交 IO 线程），再 Start。
  ASSERT_TRUE(app->Server().RecoverFromWal(&error)) << error;
  ASSERT_TRUE(app->Start(&error)) << error;
  EXPECT_EQ(app->State(), ReplicaAppState::kRunning);
  ASSERT_TRUE(WaitLeaderReady(app.get(), 5000)) << "5s 内没有选出 leader / 提交本任期 no-op";

  const auto first = app->Server().Propose("k1=v1", 1);
  ASSERT_TRUE(first.success) << "term=" << first.term << " leader=" << first.leader_id;
  const auto second = app->Server().Propose("k2=v2", 2);
  ASSERT_TRUE(second.success) << "term=" << second.term << " leader=" << second.leader_id;
  ASSERT_TRUE(WaitUntil(
      [&app] { return app->Server().LastApplied() == app->Server().CommitIndex(); }, 5000))
      << "state machine 没有追平 commit_index";

  // 严格 ReadIndex 读：leader 首先向多数派确认仍持有领导权，再等状态机追平读点。
  replication::QueryRequest query;
  query.term = app->Server().Term();
  query.key = "k1";
  const auto reply = app->Server().Query(query);
  ASSERT_TRUE(reply.success) << "term=" << reply.term << " leader=" << reply.leader_id;
  EXPECT_TRUE(reply.found);
  EXPECT_EQ(reply.value, "v1");
  EXPECT_EQ(state_machine.Get("k1"), "v1");
  EXPECT_EQ(state_machine.Get("k2"), "v2");

  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
  EXPECT_FALSE(app->HasServer());
  app->Stop();  // 幂等：第二次调用安全返回
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);

  // Stop 之后端口释放（accept/worker/Raft/WalWriter 线程都已 join）。
  {
    replication::ReplicaServer probe{0, port};
    EXPECT_TRUE(probe.Start()) << "Stop 没有释放数据端口（后台线程仍存活）";
    probe.Shutdown();
  }
  watchdog.Disarm();
}

// ────────────────────────────────────────────────────────────────────────────
// 2. KV 嵌入式 App：真实 WAL 落盘 + 关停后用同一目录重建（重启恢复）
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaEmbeddedTest, KvAppRecoversFromWalAfterRestart) {
  const auto dir = TempDir("kv_restart");
  const auto wal_path = (std::filesystem::path(dir) / "wal.log").string();
  const int port = PickFreePort(34200);
  ASSERT_GT(port, 0);
  const std::vector<int> ports{port, port + 1, port + 2};

  HangWatchdog watchdog(std::chrono::seconds(120), "KV 嵌入式 App 重启恢复");

  int applied_before_stop = 0;
  {
    replication::WalFile wal{wal_path};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    replication::KvStateMachine state_machine;
    FakeQuorumPeers peers;

    ReplicaBuilder builder;
    builder.WithConfig(MakeConfig(port, ports, "kv"))
        .WithStateMachine(&state_machine)
        .WithStorageEngine(&wal)
        .WithTransport(peers.Transport());
    auto app = builder.Build(&error);
    ASSERT_NE(app, nullptr) << error;
    ASSERT_TRUE(app->Server().RecoverFromWal(&error)) << error;
    ASSERT_TRUE(app->Start(&error)) << error;
    ASSERT_TRUE(WaitLeaderReady(app.get(), 5000));

    ASSERT_TRUE(app->Server().Propose("a=1", 1).success);
    ASSERT_TRUE(app->Server().Propose("b=2", 2).success);
    ASSERT_TRUE(app->Server().Propose("c=3", 3).success);
    ASSERT_TRUE(WaitUntil([&app] { return app->Server().LastApplied() == app->Server().CommitIndex(); }, 5000));
    applied_before_stop = app->Server().LastApplied();
    ASSERT_GE(applied_before_stop, 3);
    EXPECT_EQ(state_machine.Get("c"), "3");
    app->Stop();
  }

  // 重建：同一 WAL 目录 + 新的状态机/App（模拟进程重启）。
  {
    replication::WalFile wal{wal_path};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    replication::KvStateMachine state_machine;
    FakeQuorumPeers peers;

    ReplicaBuilder builder;
    builder.WithConfig(MakeConfig(port, ports, "kv"))
        .WithStateMachine(&state_machine)
        .WithStorageEngine(&wal)
        .WithTransport(peers.Transport());
    auto app = builder.Build(&error);
    ASSERT_NE(app, nullptr) << error;
    ASSERT_TRUE(app->Server().RecoverFromWal(&error)) << error;
    EXPECT_GE(app->Server().LogSize(), applied_before_stop) << "重启后 WAL 条目没有装回内存日志";

    ASSERT_TRUE(app->Start(&error)) << error;
    ASSERT_TRUE(WaitLeaderReady(app.get(), 5000));
    ASSERT_TRUE(WaitUntil([&app, applied_before_stop] { return app->Server().LastApplied() >= applied_before_stop; },
                          8000))
        << "重启后状态机没有追回关停前的下标";
    EXPECT_EQ(state_machine.Get("a"), "1");
    EXPECT_EQ(state_machine.Get("b"), "2");
    EXPECT_EQ(state_machine.Get("c"), "3");
    app->Stop();
  }
  watchdog.Disarm();
}

// ────────────────────────────────────────────────────────────────────────────
// 3. SQL 嵌入式 App：HandleSql（RPC handler 路径）+ Run（one-shot 运行模式路径）
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaEmbeddedTest, SqlAppHandlesSqlAndRunOneShot) {
  const auto dir = TempDir("sql_embedded");
  const auto db_path = (std::filesystem::path(dir) / "node.db").string();
  const auto wal_path = (std::filesystem::path(dir) / "wal.log").string();
  const int port = PickFreePort(34300);
  ASSERT_GT(port, 0);
  const std::vector<int> ports{port, port + 1, port + 2};

  HangWatchdog watchdog(std::chrono::seconds(120), "SQL 嵌入式 App Start/HandleSql/Run/Stop");

  replication::WalFile wal{wal_path};
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;
  SqlCommandStateMachine state_machine(db_path, 0);
  FakeQuorumPeers peers;
  LateBoundConsensus consensus;
  std::unique_ptr<SqlReplicaService> sql_service;  // Build 之后创建（需要 ReplicaServer）

  auto config = MakeConfig(port, ports, "sql");
  config.db_path = db_path;  // ValidateConfig：state_machine == "sql" 时 db_path 必填

  ReplicaBuilder builder;
  builder.WithConfig(config)
      .WithStateMachine(&state_machine)
      .WithStorageEngine(&wal)
      .WithTransport(peers.Transport())
      .WithSqlHandler([&sql_service](const replication::SqlRequest &request) {
        return sql_service->Handle(request);
      });

  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  // Builder 的 SQL 分支识别状态机，供 txn monitor / Run() 使用。
  EXPECT_EQ(app->Deps().sql_state_machine, &state_machine);

  sql_service = std::make_unique<SqlReplicaService>(&state_machine, &consensus, SqlReplicaOptions{0});
  consensus.Bind(&app->Server());
  ASSERT_TRUE(app->Server().RecoverFromWal(&error)) << error;
  ASSERT_TRUE(app->Start(&error)) << error;
  ASSERT_TRUE(WaitLeaderReady(app.get(), 5000));

  // 路径 A：ReplicaApp::Run() 的 one-shot 写（leader Propose → 提交 → 本地执行）。
  ReplicaRunOptions create_options;
  create_options.sql = "CREATE TABLE t(v int);";
  create_options.wait_ms = 5000;
  EXPECT_EQ(app->Run(create_options), 0);

  // 路径 B：server 的 SQL RPC handler（等价于 bustub-sql-client 的线上请求路径）。
  replication::SqlRequest insert;
  insert.request_id = 100;
  insert.sql = "INSERT INTO t VALUES (7);";
  const auto insert_reply = app->Server().HandleSql(insert);
  ASSERT_TRUE(insert_reply.success) << insert_reply.error;

  replication::SqlRequest select;
  select.request_id = 101;
  select.sql = "SELECT * FROM t;";
  const auto select_reply = app->Server().HandleSql(select);
  ASSERT_TRUE(select_reply.success) << select_reply.error;
  EXPECT_NE(select_reply.output.find("7"), std::string::npos) << select_reply.output;

  // 只读 SQL 也可以走 Run() 的 one-shot 读。
  ReplicaRunOptions read_options;
  read_options.sql = "SELECT * FROM t;";
  read_options.wait_ms = 5000;
  EXPECT_EQ(app->Run(read_options), 0);

  app->Stop();
  EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
  watchdog.Disarm();
}

}  // namespace bustub::replica
