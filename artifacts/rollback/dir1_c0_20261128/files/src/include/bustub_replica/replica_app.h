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

#include "bustub_replica/sql_replica_service.h"
#include "replication/client_messages.h"
#include "replication/config.h"

namespace bustub::replication {
class FaultyRaftTransport;
class HardState;
class HttpServer;
class MetricsRegistry;
class ObjectStore;
class RaftTransport;
class ReplicaServer;
class SnapshotFile;
class SnapshotStore;
class StateMachine;
class TcpTransport;
class WalStorage;
}  // namespace bustub::replication

namespace bustub::replica {

class ReplicaArchiveService;
class ReplicaBuilder;
class SqlCommandStateMachine;
class SqlReplicaService;
class ArchiveCoordinator;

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
 * `txn_monitor_` 线程（SQL 模式），以及 S5 起 `ReplicaOwnedRuntime`（Builder 的
 * `WithOwnedRuntime()` 路径创建并移交的 WAL/快照/transport/HTTP/SQL 服务；
 * 此时上面这些借用指针指向 `owned_runtime_` 内部对象）。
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
  /**
   * 可选（S6）：v2 快照存储。与 `snapshot_file` 一样属于"恢复输入"：Builder 在
   * `RecoverFromWal()` 之前挂上，调用方保证活过 App（借用）。
   */
  replication::SnapshotStore *snapshot_store{nullptr};
  /** 可选（S6）：v1 单文件快照（旧格式恢复/安装路径；借用）。 */
  replication::SnapshotFile *snapshot_file{nullptr};
  /** 可选（S6）：Raft hard state（term/votedFor）；Builder 恢复时 `LoadHardState()`（借用）。 */
  replication::HardState *hard_state{nullptr};
  /**
   * S6：`Start()` 是否启动 Raft 循环（默认 true）。
   *
   * 被动副本模式（外部进程是 Raft leader，本进程只收 AppendEntries）置 false：
   * 不启动选举/心跳线程，与 `replicationd` 无 `--peers` 时的历史行为一致。
   */
  bool start_raft{true};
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
 * `SqlConsensusPort` 的生产实现：把 SQL 服务的共识调用转发给 `ReplicaServer`。
 *
 * 从旧 `tools/bustub-replica/main.cpp` 的 `ServerSqlConsensus` 逐字迁入（S5），语义不变：
 * 只做转发，不做任何同步/重试；生命周期必须短于 `ReplicaServer`（SQL handler 在 server
 * 存活期间调用它）。
 */
class ServerSqlConsensus final : public SqlConsensusPort {
 public:
  explicit ServerSqlConsensus(replication::ReplicaServer *server) : server_(server) {}

  auto Propose(const std::string &payload, lsn_t lsn) -> replication::ProposeReply override;
  auto Query() -> replication::QueryReply override;
  auto Term() -> int override;
  auto LeaderId() -> int override;
  auto LastApplied() -> int override;
  auto IsLeader() -> bool override;

 private:
  replication::ReplicaServer *server_;
};

/**
 * Builder 构建期创建、所有权移交 App 的运行时组件（S5 生产/工具路径）。
 *
 * 与 `ReplicaAppDependencies`（借用视图）互补：`deps_` 里的指针指向本结构持有的对象，
 * 由 App 保证这些对象晚于 `server_` 析构（R-TH-07 / C15-9）。
 *
 * 成员声明顺序 = 析构逆序契约（后声明先析构）：
 *   `state_machine` 最后析构；`sql_service` 最先析构（它借用 state_machine / sql_consensus）；
 *   `http` 在 `server_` 之后、`metrics` 之前析构（C15-9：HTTP 先于 registry）。
 */
struct ReplicaOwnedRuntime {
  ReplicaOwnedRuntime() = default;
  /** 析构定义在 replica_app.cpp（那里组件类型完整；避免头文件里的不完整类型展开）。 */
  ~ReplicaOwnedRuntime();
  ReplicaOwnedRuntime(const ReplicaOwnedRuntime &) = delete;
  auto operator=(const ReplicaOwnedRuntime &) -> ReplicaOwnedRuntime & = delete;
  ReplicaOwnedRuntime(ReplicaOwnedRuntime &&) noexcept;
  auto operator=(ReplicaOwnedRuntime &&) noexcept -> ReplicaOwnedRuntime &;

  std::unique_ptr<replication::StateMachine> state_machine;  ///< SQL 模式下是 SqlCommandStateMachine
  std::unique_ptr<replication::WalStorage> storage_engine;   ///< WalLog（分段 WAL 目录）
  std::unique_ptr<replication::SnapshotStore> snapshot_store;  ///< v2 快照目录
  std::unique_ptr<replication::HardState> hard_state;          ///< term/votedFor 持久化
  std::unique_ptr<replication::TcpTransport> tcp_transport;    ///< 真实出站 RPC
  std::unique_ptr<replication::FaultyRaftTransport> faulty_transport;  ///< 装饰器（server 实际看到的 transport）
  std::unique_ptr<replication::HttpServer> http;               ///< /metrics /healthz /readyz（metrics_port>0）
  std::unique_ptr<ServerSqlConsensus> sql_consensus;           ///< SQL 共识端口（只转发 server）
  std::unique_ptr<SqlReplicaService> sql_service;              ///< SQL RPC 语义（handler 捕获）
};

/**
 * ReplicaApp —— Phase 5 的 composition root（doc22 §5）。
 *
 * 生命周期（S4 实现）：
 *   - `Start()`：状态机一次性迁移；顺序固定为
 *     `server.Start() → server.StartRaft()（deps.start_raft=false 时跳过）→ http.Start()
 *      → server.SetMetrics() → txn monitor → archive coordinator`（与 main.cpp A12–A15
 *     一致；coordinator 是 Phase 7 P1 追加的最后一步，object_store_uri 为空时跳过）；
 *     任一步失败就**逆序回滚**已启动的部分（coordinator → txn monitor → HTTP →
 *     server.Shutdown），终态 `kFailed`。
 *   - `Stop()`：幂等；顺序固定为
 *     `coordinator.Stop(flush) → txn monitor join → http.Stop() → server.Shutdown()
 *      → server.reset()`（coordinator 先停，保证归档线程不再借用归档服务）；
 *     终态 `kStopped`，不可再 Start。
 *   - 析构：自动 `Stop()` + 已启动资源兜底清理（RAII）。
 *   - `Run()`：从 main.cpp A16 迁移的三种模式（one-shot / interactive / serve），
 *     非 SQL 状态机返回 2。
 *
 * 所有权的声明顺序（C15-9 / R-TH-07，从"最晚析构"到"最早析构"）：
 *   `config_` → `deps_` → `owned_metrics_` → `owned_runtime_` → `owned_object_store_`
 *   → `archive_service_` → `archive_coordinator_` → `server_` → `txn_monitor_`
 * 逆序析构即：`txn_monitor_` 最先（Stop 已 join）→ `server_` → `archive_coordinator_`
 * （借用 archive_service_，必须先于它析构；Stop 已先停）→ `archive_service_`
 * （借用 store，必须先于 store 析构）→ `owned_object_store_` → `owned_runtime_`
 * （S5 的 WAL/快照/transport/HTTP/SQL 服务，必须晚于 server）→ `owned_metrics_`
 * （registry 包住 server 与 runtime，修复 main.cpp 中 registry 先于 server 析构的缺陷）→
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

  // ── Phase 7 P2a：WAL 时间线 sidecar（配置视图；文件由 Builder/WalWriter 维护）────
  /**
   * 时间线文件的解析后路径；关闭或没有配置 WAL 持久化时为空串。
   *
   * App 只负责把"配置意图"变成可观测状态（Start 日志 + 只读访问器），不额外打开/写
   * 这个文件（实际追加在 `WalWriter` 的组提交 IO 线程里，失败只告警）。
   */
  auto WalTimelinePath() const -> const std::string & { return wal_timeline_path_; }
  auto WalTimelineEnabled() const -> bool { return !wal_timeline_path_.empty(); }

  /** 装配依赖视图（只读；App 自有的 registry 也通过 `metrics` 暴露）。 */
  auto Deps() const -> const ReplicaAppDependencies & { return deps_; }

  /** S5：App 自有的运行时组件（借用路径下全部为空）。 */
  auto OwnedRuntime() const -> const ReplicaOwnedRuntime & { return owned_runtime_; }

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

  // ── Phase 6 S5：对象存储归档（可选；不自动运行，不影响数据面）─────────────
  /** 是否有归档服务（= Build 时 `config.object_store_uri` 非空且 ObjectStore 创建成功）。 */
  auto HasArchives() const -> bool { return archive_service_ != nullptr; }

  /**
   * 归档服务只读视图（未配置对象存储时返回 nullptr）；归档动作统一走 `ArchiveNow()`。
   *
   * 所有权：`ObjectStore` 由 App 持有（`owned_object_store_`），归档服务只借用它；
   * 两者都不影响 `server_`/Raft/数据面。不要在 App 析构之后使用该指针。
   */
  auto Archives() const -> const ReplicaArchiveService * { return archive_service_.get(); }

  /**
   * 立即执行一轮归档（快照完整代 + 已封存 WAL 段；幂等）。
   *
   * 只做本地目录只读扫描 + 对象存储 I/O，不改 Raft 状态、不改 SnapshotStore/WalLog、
   * 不启动后台线程（Phase 6 的"旁路优先"原则）。未配置归档服务 = false + error。
   *
   * Phase 7 P1：这是**手动一次性**触发；后台周期归档由 `Coordinator()` 负责。
   */
  auto ArchiveNow(std::string *error) -> bool;

  // ── Phase 7 P1：归档调度器（可选；object_store_uri 非空且对象存储创建成功时创建）──
  /** 是否有归档调度器（没有配置对象存储时为空）。 */
  auto HasCoordinator() const -> bool { return archive_coordinator_ != nullptr; }

  /**
   * 归档调度器视图（未创建时返回 nullptr）；后台周期归档 / 状态持久化 / 状态查询都在那里。
   *
   * 所有权：coordinator 借用 `archive_service_`（App 拥有）；声明顺序保证 coordinator 先于
   * 归档服务/对象存储析构。生命周期由 `Start()`/`Stop()` 托管，调用方不要自己 Stop。
   */
  auto Coordinator() -> ArchiveCoordinator * { return archive_coordinator_.get(); }
  auto Coordinator() const -> const ArchiveCoordinator * { return archive_coordinator_.get(); }

 private:
  friend class ReplicaBuilder;

  /**
   * 仅供 Builder：移交装配结果 + 可选的自有 registry（nullptr = 使用外部 registry）。
   *
   * Phase 6 S5 追加两个**可选**参数（默认空 = 不启用归档）：
   * `owned_object_store` 所有权移交 App；`archive_service` 内部借用该 ObjectStore
   * （所以 App 声明顺序保证 service 先于 store 析构）。
   */
  ReplicaApp(replication::ReplicaConfig config, ReplicaAppDependencies dependencies,
             std::unique_ptr<replication::ReplicaServer> server,
             std::unique_ptr<replication::MetricsRegistry> owned_metrics,
             ReplicaOwnedRuntime owned_runtime = {},
             std::unique_ptr<replication::ObjectStore> owned_object_store = nullptr,
             std::unique_ptr<ReplicaArchiveService> archive_service = nullptr);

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
  /** Phase 7 P2a：与 Builder 同规则推导的时间线路径（空 = 关闭；仅配置视图）。 */
  std::string wal_timeline_path_;
  ReplicaAppDependencies deps_;  ///< 借用视图 + App 自有 registry 的裸指针视图
  std::unique_ptr<replication::MetricsRegistry> owned_metrics_;  ///< 先于 server_/runtime_ 声明 → 晚于它们析构
  ReplicaOwnedRuntime owned_runtime_;  ///< S5：Builder 创建的组件；晚于 server_ 析构（R-TH-07）
  /** Phase 6 S5：对象存储（Builder 创建、App 拥有；未配置 URI 时为空）。 */
  std::unique_ptr<replication::ObjectStore> owned_object_store_;
  /** Phase 6 S5：归档服务（借用 owned_object_store_；先于 store 声明 → 先于 store 析构）。 */
  std::unique_ptr<ReplicaArchiveService> archive_service_;
  /**
   * Phase 7 P1：归档调度器（借用 archive_service_；声明在 service 之后 → 先于 service 析构）。
   * 仅在 `config.object_store_uri` 非空且对象存储创建成功时创建；Start/Stop 托管其线程。
   */
  std::unique_ptr<ArchiveCoordinator> archive_coordinator_;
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
