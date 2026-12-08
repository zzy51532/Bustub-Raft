//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_test_env.h
//
// Identification: test/support/replica_test_env.h
//
// P4a：ReplicaServer 测试装配环境。
//
// 背景：`ReplicaServer` 的 20 个配置 setter 在 P4a 已标
// `[[deprecated("use ReplicaBuilder/ReplicaApp")]]`，但仍保留签名/行为以兼容旧代码。
//
// P4b：test/recovery 中仍使用这 20 个旧 setter 的 16 个文件已全部迁移到本环境
// （启动装配一律 `Config() + With*() + Build()`）；只剩 multi_node 的 1 个运行期 lease
// 准入用例（Builder 配置在 Build 时冻结）与 8 个 legacy ReplicatedWal 回归按
// "局部 pragma + 注明"保留。详见 docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md。
// 本头文件用 **ReplicaBuilder** 走一遍生产装配序列（doc22 §4.3 B7），把测试里的
// "手工 new ReplicaServer + 逐 Set* 装配"迁到唯一合法入口：
//
//   ReplicaTestEnv env{0, port};          // 身份（node_id）/ 监听端口
//   env.Config().peers = ports;           // 其余字段直接改 ReplicaConfig
//   env.Config().election_timeout_ms = 60;
//   env.WithStateMachine(&machine)        // 也支持 WithStorageEngine/WithTransport/...
//      .WithTransport(peers.Transport());
//   ASSERT_TRUE(env.Build()) << env.Error();
//   auto &server = env.Server();          // 等价于 Builder 装配好的 ReplicaServer
//
// 暴露三件套：`Server()`（装配结果）、`App()`（ReplicaApp composition root）、
// `Transport()`（Build 时实际注入的 RaftTransport）。
//
// 默认依赖（测试不关心时零样板）：
//   - `NullStateMachine`：吞掉所有已提交日志，`Serialize` 输出空状态；
//   - `NullWalStorage`：append/recover 全部成功、不落盘（语义等价于旧测试的"无 WAL"，
//     但 WalWriter 必须被启动，否则 Propose 会报 "wal writer is not running"）；
//   - `InMemoryRaftTransport`：默认 handler 对所有 RPC 回成功（单线程假 peer）。
//
// 因此本环境默认 `WithRecovery(true)`：Build 内按生产顺序执行
// `RecoverFromWal`（顺带启动 WalWriter）→ `LoadHardState`，这正是旧测试
// "Set* → RecoverFromWal → Start/StartRaft" 的 Builder 等价物。需要自己控制恢复
// 时机时用 `WithRecovery(false)`，Build 之后自行 `Server().RecoverFromWal()`。
//
// 生命周期：环境拥有 `ReplicaApp`（App 拥有 ReplicaServer）；析构时 App 的 `Stop()`
// 会 `Shutdown()` server，所以测试里可以继续单独调 `Server().Shutdown()`（幂等）。
// **借用契约不变**：通过 `With*` 传入的状态机 / WAL / transport / snapshot store
// 必须活过本环境（C15-6 / R-TH-07），与 ReplicaBuilder 的借用约定完全一致。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_builder.h"
#include "replication/config.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_storage.h"

namespace bustub::replica::test {

/**
 * 默认状态机：只用于"测试不关心 apply"的场景。
 *
 * 旧测试里大量 `ReplicaServer server{id, port}` 根本不挂状态机；Builder 要求
 * `WithStateMachine()` 必填，所以这里提供一个吞日志的替身，等价于"没有观察者"。
 */
class NullStateMachine final : public replication::StateMachine {
 public:
  void Apply(const replication::WalEntry & /*entry*/) override {}

  auto Serialize(std::vector<char> *state) -> bool override {
    if (state != nullptr) {
      state->clear();
    }
    return true;
  }

  auto Restore(const char * /*data*/, std::size_t /*size*/) -> bool override { return true; }

  void Reset() override {}
};

/**
 * 默认 WAL 后端：不落盘、永远成功。
 *
 * 注意：Builder 会为它创建 WalWriter，而 WalWriter 只有在 `RecoverFromWal`
 * （即本环境默认的 `WithRecovery(true)`）之后才会启动；不启动时 `AppendBatch`
 * 返回 false 会让 Propose 失败。所以"没有 WAL"的旧测试请保持默认 recovery。
 */
class NullWalStorage final : public replication::WalStorage {
 public:
  auto Append(const replication::WalEntry & /*entry*/, std::string * /*error*/) -> bool override { return true; }

  auto AppendBatch(const std::vector<replication::WalEntry> & /*entries*/,
                   std::string * /*error*/) -> bool override {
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
 * ReplicaServer 测试环境（P4a：用 ReplicaBuilder 装配，替代逐 Set* 调用）。
 *
 * 用法见文件头。环境不可拷贝/移动（Builder 是一次性对象）。
 */
class ReplicaTestEnv {
 public:
  /** 允许零参构造后逐字段填 `Config()`（典型用法：`ReplicaTestEnv env{0, port};`）。 */
  explicit ReplicaTestEnv(int node_id = 0, int port = 0) {
    config_.node_id = node_id;
    config_.port = port;
  }

  ReplicaTestEnv(const ReplicaTestEnv &) = delete;
  auto operator=(const ReplicaTestEnv &) -> ReplicaTestEnv & = delete;
  ReplicaTestEnv(ReplicaTestEnv &&) = delete;
  auto operator=(ReplicaTestEnv &&) -> ReplicaTestEnv & = delete;

  /** 可写配置视图（Build 之前修改；Build 时整体交给 Builder）。 */
  auto Config() -> replication::ReplicaConfig & { return config_; }
  auto Config() const -> const replication::ReplicaConfig & { return config_; }

  // ── Builder 依赖注入（不传 = 用本环境自带的内存替身）────────────────────
  auto WithStateMachine(replication::StateMachine *state_machine) -> ReplicaTestEnv & {
    state_machine_ = state_machine;
    return *this;
  }
  auto WithStorageEngine(replication::WalStorage *storage_engine) -> ReplicaTestEnv & {
    storage_engine_ = storage_engine;
    return *this;
  }
  auto WithTransport(replication::RaftTransport *transport) -> ReplicaTestEnv & {
    transport_ = transport;
    return *this;
  }
  auto WithSnapshotStore(replication::SnapshotStore *snapshot_store) -> ReplicaTestEnv & {
    snapshot_store_ = snapshot_store;
    return *this;
  }
  auto WithSnapshotFile(replication::SnapshotFile *snapshot_file) -> ReplicaTestEnv & {
    snapshot_file_ = snapshot_file;
    return *this;
  }
  auto WithHardState(replication::HardState *hard_state) -> ReplicaTestEnv & {
    hard_state_ = hard_state;
    return *this;
  }
  auto WithMetrics(replication::MetricsRegistry *metrics) -> ReplicaTestEnv & {
    metrics_ = metrics;
    return *this;
  }
  auto WithHttp(replication::HttpServer *http) -> ReplicaTestEnv & {
    http_ = http;
    return *this;
  }
  auto WithSqlHandler(SqlHandler handler) -> ReplicaTestEnv & {
    sql_handler_ = std::move(handler);
    return *this;
  }

  /** S6 语义：Build 内执行 RecoverFromWal/LoadHardState；默认 **开**（见文件头）。 */
  auto WithRecovery(bool enabled = true) -> ReplicaTestEnv & {
    recovery_ = enabled;
    return *this;
  }

  /** 是否做 peers 规范化（默认开，与 Builder 默认一致）。 */
  auto WithPeerNormalization(bool enabled = true) -> ReplicaTestEnv & {
    normalize_peers_ = enabled;
    return *this;
  }

  /** `ReplicaApp::Start()` 是否启动 Raft 循环（默认 true；本环境多数测试直接操作 server）。 */
  auto WithStartRaft(bool enabled = true) -> ReplicaTestEnv & {
    start_raft_ = enabled;
    return *this;
  }

  // ── 构建 ────────────────────────────────────────────────────────────────
  /**
   * 走 ReplicaBuilder 完成装配（`With* → Build`）。成功 = `App()/Server()` 可用。
   * 失败原因见 `Error()` / `Failure()`；重复调用返回 false（Builder 一次性）。
   */
  auto Build() -> bool {
    if (app_ != nullptr) {
      error_ = "ReplicaTestEnv::Build() called twice: 环境是一次性的，请新建 ReplicaTestEnv";
      return false;
    }
    builder_.WithConfig(config_);
    builder_.WithStateMachine(EffectiveStateMachine());
    builder_.WithStorageEngine(EffectiveStorageEngine());
    builder_.WithTransport(EffectiveTransport());
    builder_.WithRecovery(recovery_);
    builder_.WithPeerNormalization(normalize_peers_);
    builder_.WithStartRaft(start_raft_);
    if (snapshot_store_ != nullptr) {
      builder_.WithSnapshotStore(snapshot_store_);
    }
    if (snapshot_file_ != nullptr) {
      builder_.WithSnapshotFile(snapshot_file_);
    }
    if (hard_state_ != nullptr) {
      builder_.WithHardState(hard_state_);
    }
    if (metrics_ != nullptr) {
      builder_.WithMetrics(metrics_);
    }
    if (http_ != nullptr) {
      builder_.WithHttp(http_);
    }
    if (sql_handler_) {
      builder_.WithSqlHandler(sql_handler_);
    }
    error_.clear();
    app_ = builder_.Build(&error_);
    return app_ != nullptr;
  }

  auto Error() const -> const std::string & { return error_; }
  auto Failure() const -> ReplicaBuildFailure { return builder_.LastFailure(); }
  auto HasApp() const -> bool { return app_ != nullptr; }

  // ── 装配结果（Build 成功后可用）──────────────────────────────────────────
  auto App() -> ReplicaApp & { return *app_; }
  auto App() const -> const ReplicaApp & { return *app_; }
  auto Server() -> replication::ReplicaServer & { return app_->Server(); }
  auto Server() const -> const replication::ReplicaServer & { return app_->Server(); }

  /** Build 时实际注入的 transport（默认是内建 InMemoryRaftTransport）。 */
  auto Transport() -> replication::RaftTransport * { return EffectiveTransport(); }

  auto StateMachine() -> replication::StateMachine * { return EffectiveStateMachine(); }
  auto StorageEngine() -> replication::WalStorage * { return EffectiveStorageEngine(); }

 private:
  auto EffectiveStateMachine() -> replication::StateMachine * {
    return state_machine_ != nullptr ? state_machine_ : &default_state_machine_;
  }
  auto EffectiveStorageEngine() -> replication::WalStorage * {
    return storage_engine_ != nullptr ? storage_engine_ : &default_storage_engine_;
  }
  auto EffectiveTransport() -> replication::RaftTransport * {
    return transport_ != nullptr ? transport_ : &default_transport_;
  }

  replication::ReplicaConfig config_;
  replication::StateMachine *state_machine_{nullptr};
  replication::WalStorage *storage_engine_{nullptr};
  replication::RaftTransport *transport_{nullptr};
  replication::SnapshotStore *snapshot_store_{nullptr};
  replication::SnapshotFile *snapshot_file_{nullptr};
  replication::HardState *hard_state_{nullptr};
  replication::MetricsRegistry *metrics_{nullptr};
  replication::HttpServer *http_{nullptr};
  SqlHandler sql_handler_;
  bool recovery_{true};
  bool normalize_peers_{true};
  bool start_raft_{true};

  NullStateMachine default_state_machine_;
  NullWalStorage default_storage_engine_;
  replication::InMemoryRaftTransport default_transport_;

  ReplicaBuilder builder_;
  std::unique_ptr<ReplicaApp> app_;
  std::string error_;
};

}  // namespace bustub::replica::test
