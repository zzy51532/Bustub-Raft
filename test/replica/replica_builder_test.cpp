//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_builder_test.cpp
//
// Phase 5 S3：ReplicaBuilder 的装配契约测试（doc22 §4 / §8.1）。
//
// 覆盖四类验收：
//   1. 缺失依赖：config / state machine / storage engine / transport / SQL handler / HTTP；
//   2. 成功构建：14 阶段装配（本步到 B10）、配置规范化、依赖移交、指标注册、SQL handler；
//   3. 配置非法：Build 必须被 ValidateConfig 拒绝，且不创建任何组件；
//   4. 重复 Build：一次性构建器（kAlreadyBuilt），失败后仍可补齐依赖重试。
//   5. S6（P7 P0-1）：WithRecovery() 把恢复收进 Build；WithPeerNormalization(false)
//      保留工具层的"空 peers = 被动副本"语义。
//
// 测试边界：Build 不 bind 端口、不启动 accept/Raft/HTTP 线程，所以本文件不建 socket、
// 不做网络 IO；唯一副作用是 TempDir 下 ValidateConfig 的目录探测（sql db_path 用例）。
//
//===----------------------------------------------------------------------===//

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_archive_service.h"
#include "bustub_replica/replica_builder.h"
#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/config.h"
#include "replication/http_server.h"
#include "replication/metrics.h"
#include "replication/raft_transport.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_storage.h"

namespace bustub::replica {

namespace {

/** 只记录 Apply 次数的状态机：Build 只需要能挂上，不依赖 Apply 语义。 */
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

/** 内存 WalStorage：不落盘、Recover 返回空日志；Build 只借用（不 Start WalWriter）。 */
class MemoryWalStorage final : public replication::WalStorage {
 public:
  auto Append(const replication::WalEntry & /*entry*/, std::string * /*error*/) -> bool override { return true; }

  auto AppendBatch(const std::vector<replication::WalEntry> & /*entries*/, std::string * /*error*/) -> bool override {
    return true;
  }

  auto Recover(std::vector<replication::WalEntry> *entries, std::string *error) -> bool override {
    recover_calls_++;
    if (fail_recover_) {
      if (error != nullptr) {
        *error = "injected recover failure";
      }
      return false;
    }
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

  /** S6：Build 是否执行了恢复（WithRecovery 的装配契约）。 */
  auto RecoverCalls() const -> int { return recover_calls_; }
  void SetFailRecover(bool fail) { fail_recover_ = fail; }

 private:
  int recover_calls_{0};
  bool fail_recover_{false};
};

/** 空 transport：Build 不调用任何 RPC；只证明端口类型可装配。 */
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

/** 最小合法单节点配置：无持久化（ValidateConfig 只给 warning）、state_machine=kv。 */
auto MakeValidConfig(int node_id = 0, int port = 28100) -> replication::ReplicaConfig {
  replication::ReplicaConfig config;
  config.node_id = node_id;
  config.port = port;
  config.state_machine = "kv";
  return config;
}

/** 多节点配置：测试 Build 对 peers[node_id]==0 的规范化（doc22 §4.3 B0）。 */
auto MakeMultiNodeConfig(int node_id, int self_port, std::vector<int> peers) -> replication::ReplicaConfig {
  auto config = MakeValidConfig(node_id, self_port);
  config.peers = std::move(peers);
  return config;
}

/** 测试用临时目录（sql db_path 的父目录必须可写）。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_replica_builder_test" / name;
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

/**
 * 全依赖脚手架：默认构造一套"合法配置 + 三个必填依赖 + metrics"。
 *
 * 依赖都声明在 builder_ 之前（App 只在测试函数作用域内先析构），满足借用生命周期
 * （C15-6/R-TH-07）。测试按需覆盖其中某一项来制造"缺失依赖"。
 */
class BuilderHarness {
 public:
  explicit BuilderHarness(replication::ReplicaConfig config = MakeValidConfig()) : config_(std::move(config)) {
    builder_.WithConfig(config_)
        .WithStateMachine(&state_machine_)
        .WithStorageEngine(&storage_)
        .WithTransport(&transport_)
        .WithMetrics(&metrics_);
  }

  BuilderHarness(const BuilderHarness &) = delete;
  auto operator=(const BuilderHarness &) -> BuilderHarness & = delete;

  auto Builder() -> ReplicaBuilder & { return builder_; }
  auto Config() -> replication::ReplicaConfig & { return config_; }
  auto Config() const -> const replication::ReplicaConfig & { return config_; }
  auto StateMachine() -> CountingStateMachine & { return state_machine_; }
  auto Storage() -> MemoryWalStorage & { return storage_; }
  auto Transport() -> NullRaftTransport & { return transport_; }
  auto Metrics() -> replication::MetricsRegistry & { return metrics_; }

 private:
  replication::ReplicaConfig config_;
  CountingStateMachine state_machine_;
  MemoryWalStorage storage_;
  NullRaftTransport transport_;
  replication::MetricsRegistry metrics_;
  ReplicaBuilder builder_;
};

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 1. 成功构建：完全装配 + 配置规范化 + 依赖移交 + 无网络副作用
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaBuilderTest, BuildsSingleNodeWithAllRequiredDependencies) {
  BuilderHarness harness;
  std::string error = "sentinel";

  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_TRUE(error.empty()) << error;
  EXPECT_TRUE(harness.Builder().HasBuilt());
  EXPECT_EQ(harness.Builder().LastFailure(), ReplicaBuildFailure::kNone);

  // B0：单节点 peers 为空 → {port}。
  ASSERT_EQ(app->Config().peers.size(), 1U);
  EXPECT_EQ(app->Config().peers[0], harness.Config().port);

  // ReplicaServer 的身份/端口来自配置。
  EXPECT_EQ(app->Server().Id(), harness.Config().node_id);
  EXPECT_EQ(app->Server().Port(), harness.Config().port);

  // 依赖是"移交视图"，与 Builder 收到的是同一批对象。
  EXPECT_EQ(app->Deps().state_machine, &harness.StateMachine());
  EXPECT_EQ(app->Deps().storage_engine, &harness.Storage());
  EXPECT_EQ(app->Deps().transport, &harness.Transport());
  EXPECT_EQ(app->Deps().metrics, &harness.Metrics());

  // Build 不 bind 端口 / 不启动 accept 线程：连接与请求计数都是 0。
  EXPECT_EQ(app->Server().ConnectionCount(), 0U);
  EXPECT_EQ(app->Server().RequestCount(), 0U);
}

TEST(ReplicaBuilderTest, BuildNormalizesSelfPeerEntry) {
  // peers[1] == 0（自己那一项留空）→ 用 port 填上；其余 peer 原样保留。
  BuilderHarness harness(MakeMultiNodeConfig(/*node_id=*/1, /*self_port=*/28101, /*peers=*/{28100, 0, 28102}));
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;

  const auto &peers = app->Config().peers;
  ASSERT_EQ(peers.size(), 3U);
  EXPECT_EQ(peers[0], 28100);
  EXPECT_EQ(peers[1], 28101);  // peers[node_id] 从 0 规范化为真实端口
  EXPECT_EQ(peers[2], 28102);
}

// ────────────────────────────────────────────────────────────────────────────
// 2. 缺失依赖：每缺一个必填/条件必填依赖都要 fail-fast，且不创建组件
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaBuilderTest, BuildFailsWhenConfigMissing) {
  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithStateMachine(&state_machine).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_FALSE(builder.HasBuilt());
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kConfigMissing);
  EXPECT_NE(error.find("config"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, BuildFailsWhenStateMachineMissing) {
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(MakeValidConfig()).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kStateMachineMissing);
  EXPECT_NE(error.find("state machine"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, BuildFailsWhenStorageEngineMissing) {
  CountingStateMachine state_machine;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(MakeValidConfig()).WithStateMachine(&state_machine).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kStorageEngineMissing);
  EXPECT_NE(error.find("storage engine"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, BuildFailsWhenTransportMissing) {
  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  ReplicaBuilder builder;
  builder.WithConfig(MakeValidConfig()).WithStateMachine(&state_machine).WithStorageEngine(&storage);

  std::string error;
  auto app = builder.Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kTransportMissing);
  EXPECT_NE(error.find("transport"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, BuildFailsWhenSqlModeHasNoHandler) {
  auto config = MakeValidConfig();
  config.state_machine = "sql";
  config.db_path = (std::filesystem::path(TempDir("sql")) / "node0.bustub.db").string();

  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(config).WithStateMachine(&state_machine).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kSqlHandlerMissing);
  EXPECT_NE(error.find("SQL handler"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, BuildFailsWhenMetricsPortHasNoHttpServer) {
  auto config = MakeValidConfig();
  config.metrics_port = 28110;  // != raft port，通过 ValidateConfig

  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(config).WithStateMachine(&state_machine).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kHttpMissing);
  EXPECT_NE(error.find("HttpServer"), std::string::npos) << error;
}

// ────────────────────────────────────────────────────────────────────────────
// 3. 配置非法：Build 与 Validate 共用 ValidateConfig（doc22 §3.4）
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaBuilderTest, BuildFailsWhenConfigInvalid) {
  auto expect_invalid = [](replication::ReplicaConfig config) {
    CountingStateMachine state_machine;
    MemoryWalStorage storage;
    NullRaftTransport transport;
    ReplicaBuilder builder;
    builder.WithConfig(std::move(config)).WithStateMachine(&state_machine).WithStorageEngine(&storage).WithTransport(
        &transport);

    std::string error;
    auto app = builder.Build(&error);
    EXPECT_EQ(app, nullptr);
    EXPECT_FALSE(builder.HasBuilt());
    EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kConfigInvalid);
    EXPECT_NE(error.find("config invalid"), std::string::npos) << error;
  };

  auto bad_port = MakeValidConfig();
  bad_port.port = 0;  // port must be in 1..65535
  expect_invalid(bad_port);

  auto bad_node_id = MakeValidConfig();
  bad_node_id.node_id = -1;  // node_id must be >= 0
  expect_invalid(bad_node_id);

  auto bad_bind = MakeValidConfig();
  bad_bind.bind_address = "not-an-ip";  // 只接受 IPv4 字面量
  expect_invalid(bad_bind);

  auto bad_object_store_uri = MakeValidConfig();
  bad_object_store_uri.object_store_uri = "file://relative/path";  // Phase 6：URI 只校验格式，非法仍拒绝
  expect_invalid(bad_object_store_uri);

  auto bad_archive_prefix = MakeValidConfig();
  bad_archive_prefix.object_store_uri = "file:///tmp/bustub-object-store";
  bad_archive_prefix.archive_prefix = "node-0/";  // 尾随 '/' 非法（key 前缀格式）
  expect_invalid(bad_archive_prefix);

  auto metrics_collision = MakeValidConfig();
  metrics_collision.metrics_port = metrics_collision.port;  // 监控不能占数据端口
  expect_invalid(metrics_collision);
}

// ────────────────────────────────────────────────────────────────────────────
// 3b. Phase 6 S5：ObjectStore 创建 + 注入 ReplicaApp（借用/所有权）
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaBuilderTest, BuildFailsWhenObjectStoreUriIsUnsupported) {
  auto config = MakeValidConfig();
  config.object_store_uri = "s3://bucket/prefix";  // 语法合法，但本 build 的工厂显式 unsupported

  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(config).WithStateMachine(&state_machine).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_FALSE(builder.HasBuilt());
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kObjectStore);
  EXPECT_NE(error.find("object store"), std::string::npos) << error;
  EXPECT_NE(error.find("unsupported"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, BuildCreatesObjectStoreAndArchiveServiceForFileUri) {
  auto config = MakeValidConfig();
  config.snapshot_dir = TempDir("object-store-snapshot");
  config.object_store_uri = PathToFileUri(TempDir("object-store-root"));
  config.archive_prefix = "cluster-a/node-0";

  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(config).WithStateMachine(&state_machine).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  ASSERT_TRUE(app->HasArchives());
  const auto *archives = app->Archives();
  ASSERT_NE(archives, nullptr);
  EXPECT_TRUE(archives->Enabled());
  EXPECT_STREQ(archives->ObjectStoreKind(), "local");
  EXPECT_EQ(archives->Options().snapshot_dir, config.snapshot_dir);
  EXPECT_TRUE(archives->Options().wal_archive_dir.empty());  // 未配置 --archive-dir
  EXPECT_EQ(archives->ArchivedSnapshotPrefix(5), "cluster-a/node-0/snapshots/snap-5");
  EXPECT_EQ(archives->WalKeyPrefix(), "cluster-a/node-0/wal");

  // ArchiveNow 可以显式触发且不改数据面：空快照目录 = "没有新内容"（成功）。
  EXPECT_TRUE(app->ArchiveNow(&error)) << error;
  std::vector<replication::SnapshotArchiveInfo> snapshots;
  ASSERT_TRUE(archives->ListSnapshots(&snapshots, &error)) << error;
  EXPECT_TRUE(snapshots.empty());
}

TEST(ReplicaBuilderTest, BuildWithoutObjectStoreUriHasNoArchiveService) {
  BuilderHarness harness;
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_FALSE(app->HasArchives());
  EXPECT_EQ(app->Archives(), nullptr);
  EXPECT_FALSE(app->ArchiveNow(&error));
  EXPECT_NE(error.find("not configured"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, ValidateSharesBuildRulesAndDoesNotConstructServer) {
  BuilderHarness harness;
  std::string error;
  EXPECT_TRUE(harness.Builder().Validate(&error)) << error;
  EXPECT_TRUE(harness.Builder().HasConfig());
  EXPECT_FALSE(harness.Builder().HasBuilt());

  ReplicaBuilder bare;
  EXPECT_FALSE(bare.Validate(&error));
  EXPECT_EQ(bare.LastFailure(), ReplicaBuildFailure::kConfigMissing);
  EXPECT_NE(error.find("config"), std::string::npos) << error;

  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder no_deps;
  no_deps.WithConfig(MakeValidConfig());
  EXPECT_FALSE(no_deps.Validate(&error));
  EXPECT_EQ(no_deps.LastFailure(), ReplicaBuildFailure::kStateMachineMissing);
}

TEST(ReplicaBuilderTest, MutableConfigViewCountsAsConfigured) {
  ReplicaBuilder builder;
  builder.Config().node_id = 0;
  builder.Config().port = 28120;
  builder.Config().state_machine = "kv";
  EXPECT_TRUE(builder.HasConfig());

  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  builder.WithStateMachine(&state_machine).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_EQ(app->Config().port, 28120);
}

// ────────────────────────────────────────────────────────────────────────────
// 4. 重复 Build：一次性构建器；失败后允许补齐依赖重试（不留半初始化）
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaBuilderTest, DuplicateBuildIsRejected) {
  BuilderHarness harness;
  std::string first_error;
  auto first = harness.Builder().Build(&first_error);
  ASSERT_NE(first, nullptr) << first_error;

  std::string second_error;
  auto second = harness.Builder().Build(&second_error);
  EXPECT_EQ(second, nullptr);
  EXPECT_TRUE(harness.Builder().HasBuilt());
  EXPECT_EQ(harness.Builder().LastFailure(), ReplicaBuildFailure::kAlreadyBuilt);
  EXPECT_NE(second_error.find("one-shot"), std::string::npos) << second_error;

  // 第一个 App 不受第二次 Build 影响。
  EXPECT_EQ(first->Server().Port(), harness.Config().port);
}

TEST(ReplicaBuilderTest, FailedBuildCanBeRetriedAfterFixingDependencies) {
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(MakeValidConfig()).WithStorageEngine(&storage).WithTransport(&transport);

  std::string error;
  auto failed = builder.Build(&error);
  EXPECT_EQ(failed, nullptr);
  EXPECT_FALSE(builder.HasBuilt());
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kStateMachineMissing);

  // 补齐依赖后同一个 builder 可以重试：失败路径没有把构建器卡死在半初始化状态。
  CountingStateMachine state_machine;
  builder.WithStateMachine(&state_machine);
  std::string retry_error;
  auto app = builder.Build(&retry_error);
  ASSERT_NE(app, nullptr) << retry_error;
  EXPECT_TRUE(builder.HasBuilt());
  EXPECT_EQ(builder.LastFailure(), ReplicaBuildFailure::kNone);
}

// ────────────────────────────────────────────────────────────────────────────
// 5. 固定 setter 序列的可观测证据：metrics / SQL handler / HTTP / 不 bind 端口
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaBuilderTest, FixedSetterSequenceRegistersMetrics) {
  BuilderHarness harness;
  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;

  // SetMetrics 在 SetClusterPorts/SetTransport 之后由 Build 调用（B1/C15-9）：
  // 注册成功后 registry 里应同时出现 Raft 指标、节点标签和已挂载的 WAL 指标。
  const auto rendered = harness.Metrics().Render();
  EXPECT_NE(rendered.find("raft_term"), std::string::npos);
  EXPECT_NE(rendered.find("raft_commit_index"), std::string::npos);
  EXPECT_NE(rendered.find("wal_bytes"), std::string::npos);
  EXPECT_NE(rendered.find("node=\"0\""), std::string::npos);
}

TEST(ReplicaBuilderTest, FixedSetterSequenceInstallsSqlHandler) {
  BuilderHarness harness;
  bool called = false;
  harness.Builder().WithSqlHandler([&called](const replication::SqlRequest &request) {
    called = true;
    replication::SqlReply reply;
    reply.success = true;
    reply.output = "handled:" + request.sql;
    return reply;
  });

  std::string error;
  auto app = harness.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;

  // allow_follower_read=true 绕过 leader 检查，直接验证 handler 已被 SetSqlHandler 装上。
  replication::SqlRequest request;
  request.allow_follower_read = true;
  request.sql = "SELECT 1";
  const auto reply = app->Server().HandleSql(request);
  EXPECT_TRUE(called);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.output, "handled:SELECT 1");
}

TEST(ReplicaBuilderTest, HttpDependencyIsStoredButNotStarted) {
  auto config = MakeValidConfig();
  config.metrics_port = 28110;
  replication::HttpServer http(config.metrics_port);  // Build 不 Start：不会 bind/起线程

  CountingStateMachine state_machine;
  MemoryWalStorage storage;
  NullRaftTransport transport;
  ReplicaBuilder builder;
  builder.WithConfig(config)
      .WithStateMachine(&state_machine)
      .WithStorageEngine(&storage)
      .WithTransport(&transport)
      .WithHttp(&http);

  std::string error;
  auto app = builder.Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_EQ(app->Deps().http, &http);
}

TEST(ReplicaBuilderTest, BuildDoesNotBindDataPort) {
  // 同一个端口可以被两个 App 同时 Build 成功——Build 不 bind、不 listen。
  BuilderHarness first_harness(MakeValidConfig(/*node_id=*/0, /*port=*/28130));
  BuilderHarness second_harness(MakeValidConfig(/*node_id=*/0, /*port=*/28130));

  std::string first_error;
  std::string second_error;
  auto first = first_harness.Builder().Build(&first_error);
  auto second = second_harness.Builder().Build(&second_error);
  ASSERT_NE(first, nullptr) << first_error;
  ASSERT_NE(second, nullptr) << second_error;
  EXPECT_EQ(first->Server().ConnectionCount(), 0U);
  EXPECT_EQ(second->Server().ConnectionCount(), 0U);
  EXPECT_EQ(first->Server().RequestCount(), 0U);
  EXPECT_EQ(second->Server().RequestCount(), 0U);
}

// ────────────────────────────────────────────────────────────────────────────
// S6（P7 P0-1）：恢复收进 Build + 工具路径的两个装配开关
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaBuilderTest, BuildRunsRecoveryOnlyWhenEnabled) {
  // 默认（S3/S4 兼容）：Build 不恢复，调用方自己调 RecoverFromWal（既有嵌入式测试路径）。
  BuilderHarness plain;
  std::string error;
  auto app = plain.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_EQ(plain.Storage().RecoverCalls(), 0);

  // S6：WithRecovery() 后 Build 内执行恢复（replicationd / 工具路径的"唯一失败点"）。
  BuilderHarness recovering;
  recovering.Builder().WithRecovery();
  std::string recover_error;
  auto recovered = recovering.Builder().Build(&recover_error);
  ASSERT_NE(recovered, nullptr) << recover_error;
  EXPECT_EQ(recovering.Storage().RecoverCalls(), 1);
  EXPECT_EQ(recovering.Builder().LastFailure(), ReplicaBuildFailure::kNone);
}

TEST(ReplicaBuilderTest, BuildReportsRecoveryFailureAsKRecovery) {
  BuilderHarness failing;
  failing.Storage().SetFailRecover(true);
  failing.Builder().WithRecovery();

  std::string error;
  auto app = failing.Builder().Build(&error);
  EXPECT_EQ(app, nullptr);
  EXPECT_EQ(failing.Builder().LastFailure(), ReplicaBuildFailure::kRecovery);
  EXPECT_NE(error.find("recover failed"), std::string::npos) << error;
  EXPECT_NE(error.find("injected recover failure"), std::string::npos) << error;
}

TEST(ReplicaBuilderTest, PeerNormalizationCanBeDisabledForPassiveNode) {
  // 被动副本（外部 leader）：--id 可以 > 0 且 peers 为空（不参与选举）。
  // Builder 默认的 B0 规范化会把空 peers 补成 {port}，此时 node_id 越界；工具层自己
  // 解析 peers 时用 WithPeerNormalization(false) 保留空表语义。
  BuilderHarness passive(MakeValidConfig(/*node_id=*/3, /*port=*/28140));
  passive.Builder().WithPeerNormalization(false);
  std::string error;
  auto app = passive.Builder().Build(&error);
  ASSERT_NE(app, nullptr) << error;
  EXPECT_TRUE(app->Config().peers.empty());
  EXPECT_EQ(app->Server().Id(), 3);

  // 默认规范化下同一配置必须被 ValidateConfig 拒绝（node_id 不在 peers 里）。
  BuilderHarness normalized(MakeValidConfig(/*node_id=*/3, /*port=*/28141));
  std::string normalized_error;
  auto rejected = normalized.Builder().Build(&normalized_error);
  EXPECT_EQ(rejected, nullptr);
  EXPECT_EQ(normalized.Builder().LastFailure(), ReplicaBuildFailure::kConfigInvalid);
  EXPECT_NE(normalized_error.find("node_id is outside the peers list"), std::string::npos) << normalized_error;
}

}  // namespace bustub::replica
