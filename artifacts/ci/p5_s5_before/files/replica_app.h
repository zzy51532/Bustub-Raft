//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_app.h
//
// Identification: src/include/bustub_replica/replica_app.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT

#include "replication/client_messages.h"
#include "replication/config.h"

namespace bustub::replication {
class HttpServer;
class MetricsRegistry;
class RaftTransport;
class ReplicaServer;
class StateMachine;
class WalStorage;
}  // namespace bustub::replication

namespace bustub::replica {

class ReplicaBuilder;
class SqlCommandStateMachine;

/**
 * SQL RPC handler 签名：与 `replication::ReplicaServer::SqlHandler` 逐字一致。
 *
 * 单独定义是为了让 `replica_app.h` / `replica_builder.h` 不必把重量级的
 * `replication/tcp_transport.h`（Facade 全体 61 个公有 API）拉进上层编译单元。
 */
using SqlHandler = std::function<replication::SqlReply(const replication::SqlRequest &)>;

/**
 * ReplicaApp 生命周期状态（doc22 §5.1）。
 *
 * 外部可观测的 6 个状态是 `kReady / kStarting / kRunning / kStopping / kStopped / kFailed`：
 *
 *   kNew ──(Builder::Build 成功, MarkReady)──▶ kReady
 *   kReady ──Start()──▶ kStarting ──成功──▶ kRunning ──Stop()──▶ kStopping ──▶ kStopped
 *                                └──失败（回滚）──▶ kFailed（终态）
 *
 * `kNew` / `kBuilding` 是构造窗口内部态：App 对象由 Builder 在 Build 末尾创建（kNew），
 * 随后 Builder 把装配结果标记为 kReady；`kBuilding` 保留给"就地构造"实现（S5 之后），
 * 当前实现不会对外暴露。`kStopped` / `kFailed` 都是终态：**禁止再次 Start**。
 */
enum class ReplicaAppState : std::uint8_t {
  kNew = 0,       ///< 构造完成、尚未交给调用方（Builder 内部瞬时态）
  kBuilding = 1,  ///< 装配窗口（保留值；当前实现不对外暴露）
  kReady = 2,     ///< Build 成功、可以 Start
  kStarting = 3,  ///< Start 进行中（`Start()` 持 `lifecycle_latch_`，不可重入）
  kRunning = 4,   ///< Start 全部成功
  kStopping = 5,  ///< Stop 进行中
  kStopped = 6,   ///< Stop 完成 / 从未启动即 Stop（终态）
  kFailed = 7,    ///< Start 失败且已回滚（终态）
};

/** 状态名（日志/测试断言用；未知值返回 "UNKNOWN"）。 */
auto ReplicaAppStateName(ReplicaAppState state) -> const char *;

/** 终态判定：kStopped / kFailed 不可再 Start。 */
constexpr auto IsTerminalReplicaAppState(ReplicaAppState state) -> bool {
  return state == ReplicaAppState::kStopped || state == ReplicaAppState::kFailed;
}

/** `ReplicaApp::Run()` 的参数（对应 tools/bustub-replica/main.cpp 的三个运行模式）。 */
struct ReplicaRunOptions {
  /** 非空 = one-shot：只执行这一条语句后返回。 */
  std::string sql;
  /** `--interactive`：读 stdin 交互执行；同时使 `--serve` 不进入阻塞循环。 */
  bool interactive{false};
  /** `--serve`：stdin 结束后阻塞（直到外部 Stop）。 */
  bool serve{false};
  /** 等待选主的最长时间（毫秒）。 */
  int wait_ms{15000};
};

/**
 * ReplicaApp 的装配依赖（S3 契约 + S4 扩展）。
 *
 * **借用指针**（`state_machine` / `storage_engine` / `transport` / 外部 `metrics` /
 * `http` / `sql_handler` 捕获的对象）由调用方保证活过 ReplicaApp；App 只在
 * `server_` 存活期间使用它们（C15-6 / R-TH-07）。
 *
 * **App 自有**：`ReplicaServer`（必选，Build 移交）、`MetricsRegistry`（未显式提供
 * 外部 registry 时由 App 在构造期创建并拥有，见 `ReplicaApp::Metrics()`）、
 * `txn_monitor_` 线程（SQL 模式）。
 *
 * `metrics` 字段有两种来源：
 *   - 非空 = Builder 收到的外部 registry（Build 内已 `SetMetrics`，App 不拥有）；
 *   - 空 = Builder 未提供，App 构造时创建自有 registry（Start 第 4 步 `SetMetrics`）。
 */
struct ReplicaAppDependencies {
  /** 必填：已提交日志按序 Apply 到这里（server 内 StateMachineHost 只借用）。 */
  replication::StateMachine *state_machine{nullptr};
  /** 必填：WAL 落盘后端（WalFile/WalLog 或内存测试实现）；server 只借用并创建 WalWriter。 */
  replication::WalStorage *storage_engine{nullptr};
  /** 必填：出站 Raft RPC（TcpTransport/FaultyRaftTransport/测试实现）。 */
  replication::RaftTransport *transport{nullptr};
  /** 可选：外部指标注册表；非空 = 借用且 Build 已注册，空 = App 自建并拥有。 */
  replication::MetricsRegistry *metrics{nullptr};
  /** 可选：HTTP 服务；Build 只登记不 Start，Start/Stop 由 App 委托（借用）。 */
  replication::HttpServer *http{nullptr};
  /** 可选：SQL 状态机（SQL 模式）；txn monitor 与 Run() 使用（借用，可与 state_machine 同一对象）。 */
  SqlCommandStateMachine *sql_state_machine{nullptr};
  /** 可选：SQL RPC handler；`state_machine == "sql"` 时是必填依赖（值拷贝）。 */
  SqlHandler sql_handler;
};

/**
 * ReplicaApp —— Phase 5 的 composition root（doc22 §5）。
 *
 * 生命周期（S4 实现）：
 *   - `Start()`：状态机一次性迁移；顺序固定为
 *     `server.Start() → server.StartRaft() → http.Start() → server.SetMetrics()
 *      → txn monitor`（与 main.cpp A12–A15 一致）；任一步失败就**逆序回滚**
 *     已启动的部分（txn monitor → HTTP → server.Shutdown），终态 `kFailed`。
 *   - `Stop()`：幂等；顺序固定为
 *     `txn monitor join → http.Stop() → server.Shutdown() → server.reset()`；
 *     终态 `kStopped`，不可再 Start。
 *   - 析构：自动 `Stop()` + 已启动资源兜底清理（RAII）。
 *   - `Run()`：从 main.cpp A16 迁移的三种模式（one-shot / interactive / serve），
 *     非 SQL 状态机返回 2。
 *
 * 所有权的声明顺序（C15-9 / R-TH-07，从"最晚析构"到"最早析构"）：
 *   `config_` → `deps_` → `owned_metrics_` → `server_` → `txn_monitor_`
 * 逆序析构即：`txn_monitor_` 最先（Stop 已 join）→ `server_` → `owned_metrics_`
 * （registry 包住 server，修复 main.cpp 中 registry 先于 server 析构的缺陷）→
 * `deps_`（借用视图，无所有权）→ `config_`。
 */
class ReplicaApp {
 public:
  /** 析构兜底：`Stop()`（若尚未停止）+ 已启动资源清理；不抛异常。 */
  ~ReplicaApp();

  ReplicaApp(const ReplicaApp &) = delete;
  auto operator=(const ReplicaApp &) -> ReplicaApp & = delete;
  ReplicaApp(ReplicaApp &&) = delete;
  auto operator=(ReplicaApp &&) -> ReplicaApp & = delete;

  /**
   * 启动（只能成功一次）。
   *
   * 前置状态 `kReady`；其它状态（kRunning/kStopped/kFailed/…）一律拒绝并把原因写进
   * `error`（`error` 可为 nullptr）。顺序与失败回滚见类注释；成功返回 true 且状态
   * 为 `kRunning`；失败返回 false 且状态为 `kFailed`（已逆序回滚）。
   */
  auto Start(std::string *error) -> bool;

  /**
   * 运行模式（main.cpp A16 的语义迁移）。
   *
   * 要求状态 `kRunning` 且 `state_machine == "sql"`；否则返回 2 并打印原因。
   * one-shot 返回 0/1/2；interactive 返回最后一条语句的退出码；serve 阻塞到外部
   * `Stop()`（Phase 5 不新增进程信号处理，main 侧行为不变）后返回 0。
   *
   * 线程约束：`Run()` 在调用线程同步执行；除 serve 的 `Running()` 轮询外，不要与
   * `Stop()` 并发（Stop 会在最后 reset `server_`；main 的用法是 Run 阻塞、进程退出）。
   */
  auto Run(ReplicaRunOptions options) -> int;

  /** 幂等停机：重复调用、未启动就调用、析构前调用都安全（禁止在 App 线程内调用）。 */
  void Stop();

  /** `Stop()` 的兼容别名（S3 保留入口）。 */
  void Shutdown();

  // ── 只读访问器 ───────────────────────────────────────────────────────────
  auto State() const -> ReplicaAppState { return state_.load(std::memory_order_acquire); }
  auto StateName() const -> const char * { return ReplicaAppStateName(State()); }
  auto Running() const -> bool { return State() == ReplicaAppState::kRunning; }
  auto IsTerminal() const -> bool { return IsTerminalReplicaAppState(State()); }

  /** 规范化后的配置（`peers` 空 → `{port}`；`peers[node_id]==0` → `port`）。 */
  auto Config() const -> const replication::ReplicaConfig & { return config_; }

  /** 装配依赖视图（只读；App 自有的 registry 也通过 `metrics` 暴露）。 */
  auto Deps() const -> const ReplicaAppDependencies & { return deps_; }

  /**
   * 指标注册表：外部提供的 registry 或 App 自建并拥有的 registry（构造后恒非空）。
   *
   * 声明顺序保证 registry 晚于 server 析构（C15-9）。注意 `Stop()` 之后 registry 对象
   * 仍存活，但其中的 getter 借用 server/Raft 内部指针，**不得在 Stop 之后 Render**
   * （与 main.cpp 现状一致：HTTP 先停、registry 最后析构，运行期才采集）。
   */
  auto Metrics() -> replication::MetricsRegistry * { return deps_.metrics; }
  auto Metrics() const -> const replication::MetricsRegistry * { return deps_.metrics; }

  /** 可选 HTTP 服务（借用；未配置时为 nullptr）。 */
  auto Http() -> replication::HttpServer * { return deps_.http; }
  auto Http() const -> const replication::HttpServer * { return deps_.http; }

  /** `Stop()` 之后 server 已被 reset，`Server()` 只能在 `HasServer()` 为真时调用。 */
  auto HasServer() const -> bool { return server_ != nullptr; }

  /** 核心对象；Build 成功且未 Stop 之前恒非空。 */
  auto Server() -> replication::ReplicaServer & { return *server_; }
  auto Server() const -> const replication::ReplicaServer & { return *server_; }

 private:
  friend class ReplicaBuilder;

  /** 仅供 Builder：移交装配结果 + 可选的自有 registry（nullptr = 使用外部 registry）。 */
  ReplicaApp(replication::ReplicaConfig config, ReplicaAppDependencies dependencies,
             std::unique_ptr<replication::ReplicaServer> server,
             std::unique_ptr<replication::MetricsRegistry> owned_metrics);

  /** 仅供 Builder：`kNew` → `kReady`（Build 成功返回前最后一步）。 */
  void MarkReady();

  /** 启动第 5 步（SQL 模式）：创建 100ms 轮询的 txn monitor 线程；线程构造失败返回 false。 */
  auto StartTxnMonitor(std::string *error) -> bool;

  /** 停 txn monitor：置停止标志并 join；可重复调用（已 join 过的线程不重复 join）。 */
  void StopTxnMonitor();

  /** Start 失败时的逆序回滚：txn monitor → HTTP → server；不抛异常。 */
  void RollbackStart() noexcept;

  /** txn monitor 线程体（切主時 abort 旧事务；从 main.cpp 迁移）。 */
  void RunTxnMonitor();

  /** run_statement 的三个执行分支（从 main.cpp 迁移）。 */
  auto RunRead(const std::string &statement) -> int;
  auto RunWrite(const std::string &statement, std::uint64_t *next_request_id, bool is_leader) -> int;
  auto RunStatement(const std::string &statement, std::uint64_t *next_request_id, bool is_leader) -> int;

  /** 等待本节点选成 leader（最长 wait_ms）；Stop 提前发生时立即返回 false。 */
  auto WaitForLeader(int wait_ms) const -> bool;

  // ── 成员声明顺序 = 所有权/析构顺序契约（见类注释）─────────────────────
  replication::ReplicaConfig config_;
  ReplicaAppDependencies deps_;  ///< 借用视图 + App 自有 registry 的裸指针视图
  std::unique_ptr<replication::MetricsRegistry> owned_metrics_;  ///< 先于 server_ 声明 → 晚于它析构
  std::unique_ptr<replication::ReplicaServer> server_;           ///< 最先启动、最先停止
  std::thread txn_monitor_;                                      ///< 最后声明 → 最先析构（Stop 已 join）

  std::atomic<ReplicaAppState> state_{ReplicaAppState::kNew};
  std::atomic<bool> txn_monitor_stop_{false};
  std::atomic<bool> metrics_registered_{false};
  std::atomic<bool> http_started_{false};
  /** 串行化 Start/Stop（并发 Stop 在锁内判断状态后安全返回）。 */
  std::mutex lifecycle_latch_;
};

}  // namespace bustub::replica
