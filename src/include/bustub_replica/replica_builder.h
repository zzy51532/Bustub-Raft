//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_builder.h
//
// Identification: src/include/bustub_replica/replica_builder.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <memory>
#include <string>

#include "bustub_replica/replica_app.h"
#include "replication/config.h"

namespace bustub::replication {
class HardState;
class HttpServer;
class MetricsRegistry;
class ObjectStore;
class RaftTransport;
class ReplicaServer;
class SnapshotFile;
class SnapshotStore;
class StateMachine;
class WalStorage;
}  // namespace bustub::replication

namespace bustub::replica {

class ReplicaArchiveService;

/** `Build()` 失败分类（Build 不抛异常；便于测试断言与日志分档，doc22 §4.1）。 */
enum class ReplicaBuildFailure {
  kNone = 0,
  kConfigMissing,         ///< 没有调用 WithConfig()
  kConfigInvalid,         ///< ValidateConfig 拒绝（doc22 §3.4）
  kStateMachineMissing,   ///< 缺少状态机
  kStorageEngineMissing,  ///< 缺少 WAL 落盘后端（WalStorage）
  kTransportMissing,      ///< 缺少 RaftTransport
  kSqlHandlerMissing,     ///< state_machine == "sql" 但没有 SQL handler
  kHttpMissing,           ///< metrics_port > 0 但没有 HttpServer
  kServerCreateFailed,    ///< ReplicaServer 构造抛异常（仅资源不足等异常路径）
  kAlreadyBuilt,          ///< 一次性 Build 已经成功过
  // ── WithOwnedRuntime（生产/工具路径）的失败分类 ────────────────────────
  kOwnedRuntimeUnsupported,   ///< owned 模式只支持 state_machine == "sql"
  kStateMachineCreateFailed,  ///< SQL 状态机构造抛异常
  kWal,                       ///< 分段 WAL 打开失败
  kSnapshot,                  ///< 快照存储初始化失败
  kHardState,                 ///< 硬状态加载失败
  kRecovery,                  ///< RecoverFromWal / LoadHardState 失败
  kTransport,                 ///< TcpTransport / FaultyRaftTransport 构造失败
  kSqlService,                ///< SqlReplicaService / SQL handler 装配失败
  kHttp,                      ///< HttpServer 构造失败
  // ── 对象存储归档（只在 object_store_uri 非空时可能触发）─────────────────
  kObjectStore,  ///< ObjectStore 创建失败（URI 非法 / s3 在本 build 显式 unsupported）
};

/**
 * ReplicaBuilder —— 唯一装配入口（doc22 §4）。
 *
 * 装配顺序固定：①必填依赖检查 ②`ValidateConfig` 校验 ③固定 setter 序列（doc22 §4.3）
 * ④移交最小 `ReplicaApp`；`WithOwnedRuntime()` 时再按 config 创建全部运行时组件并统一做
 * `RecoverFromWal` / `LoadHardState`。
 * WHY: 固定顺序 + "Build 成功才返回非空"让所有失败点都在 Build 内收口——工具层不再有
 * 需要手工 `Shutdown` 的早退路径，也不会出现 setter 乱序造成的半装配对象。依赖借用：
 * 调用方保证它们活过 `ReplicaApp`（C15-6 / R-TH-07）；未调用 `WithMetrics()` 时 registry
 * 由 Build 创建并移交 App（显式 `WithMetrics()` 仍是"借用 + Build 内注册"的兼容路径）。
 *
 * 失败语义：失败返回 `nullptr` + 非空 `error`，`LastFailure()` 给出分类；`ReplicaServer`
 * 是局部 `unique_ptr`，失败路径由析构 `Shutdown()` 清理；成功后构建器进入 one-shot 终态。
 */
class ReplicaBuilder {
 public:
  ReplicaBuilder() = default;

  // 一次性构建器：拷贝/移动会复制 `built_` 状态并造成"两个构建器各 Build 一次"的假象，
  // 因此显式禁止（流式调用返回引用，不需要移动语义即可链式使用）。
  ReplicaBuilder(const ReplicaBuilder &) = delete;
  auto operator=(const ReplicaBuilder &) -> ReplicaBuilder & = delete;
  ReplicaBuilder(ReplicaBuilder &&) = delete;
  auto operator=(ReplicaBuilder &&) -> ReplicaBuilder & = delete;

  /** 配置（doc22 §3 的 ReplicaConfig）：只拷贝不校验，Build()/Validate() 才校验。 */
  auto WithConfig(replication::ReplicaConfig config) -> ReplicaBuilder &;

  /** 必填：状态机（server 内 StateMachineHost 只借用，调用方保证活过 App）。 */
  auto WithStateMachine(replication::StateMachine *state_machine) -> ReplicaBuilder &;

  /** 必填：WAL 落盘后端（WalFile/WalLog 或测试内存实现）；server 只借用并创建 WalWriter。 */
  auto WithStorageEngine(replication::WalStorage *storage_engine) -> ReplicaBuilder &;

  /** 必填：出站 Raft RPC（TcpTransport / FaultyRaftTransport / 测试实现）。 */
  auto WithTransport(replication::RaftTransport *transport) -> ReplicaBuilder &;

  /**
   * 可选：外部指标注册表（借用）。
   *
   * 兼容路径：Build 末尾在锁外 `SetMetrics`（必须活过 App）。
   * 不调用本方法时 Build 创建 registry 并把所有权交给 App（Start 第 4 步注册，
   * registry 晚于 server 析构），见 `ReplicaAppDependencies::metrics`。
   */
  auto WithMetrics(replication::MetricsRegistry *metrics) -> ReplicaBuilder &;

  /** 可选：HTTP 服务（Build 只登记，不 Start；Start/Stop 由 App 委托）。 */
  auto WithHttp(replication::HttpServer *http) -> ReplicaBuilder &;

  /** 可选：SQL RPC handler；`state_machine == "sql"` 时是必填依赖。 */
  auto WithSqlHandler(SqlHandler handler) -> ReplicaBuilder &;

  // ── 持久化恢复输入 + 工具路径开关 ───────────────────────────────────────────
  //
  // 显式注入路径（WithStateMachine/WithStorageEngine/WithTransport/...）只装配运行时
  // 依赖，恢复由调用方在 Build 之后自己做（`app->Server().RecoverFromWal()`）；工具路径
  // （replicationd）要求"Build 成功即不存在需要手工 Shutdown 的中间态"，因此
  // `WithRecovery()` 把快照/hard state 的挂载与恢复也收进 Build：开启后所有可能失败的
  // 装配步骤都在 Build 内完成。
  // WHY: 早退路径只能靠调用方纪律保证；收进 Build 后"返回非空 = 完整托管"成为类型级保证。
  //
  // 借用契约不变：这些组件由调用方创建并保证活过 App（C15-6 / R-TH-07）。

  /** 可选：v2 快照存储（恢复输入；Builder 先挂上，再执行 RecoverFromWal）。 */
  auto WithSnapshotStore(replication::SnapshotStore *snapshot_store) -> ReplicaBuilder &;
  /** 可选：v1 单文件快照（恢复输入）。 */
  auto WithSnapshotFile(replication::SnapshotFile *snapshot_file) -> ReplicaBuilder &;
  /** 可选：Raft hard state（恢复输入；Builder 恢复时调用 LoadHardState）。 */
  auto WithHardState(replication::HardState *hard_state) -> ReplicaBuilder &;

  /**
   * Build 内执行恢复（挂快照/hard state → `RecoverFromWal` → `LoadHardState`）。
   *
   * 默认关闭 = 保持"Build 不恢复、调用方自行恢复"语义（嵌入式测试在 Build 之后自行
   * 调用 `RecoverFromWal()`）。开启后 Build 的失败分类使用 `kRecovery`，错误文案与
   * replicationd 的既有输出一致（`recover failed: ...` / `load hard state failed: ...`）。
   */
  auto WithRecovery(bool enabled = true) -> ReplicaBuilder &;

  /**
   * 是否执行 peers 规范化（默认 true）。
   *
   * 默认规则见 `NormalizeConfig`（空 peers → `{port}`；`peers[node_id]==0` → `port`）。
   * 工具层已经自己解析/规范化 peers 时置 false：例如 replicationd 的被动副本用空
   * peers 表示"不参与选举"，此时不能再合成 `{port}`（否则 `node_id > 0` 会被
   * `ValidateConfig` 判为越界）。
   */
  auto WithPeerNormalization(bool enabled = true) -> ReplicaBuilder &;

  /** `ReplicaApp::Start()` 是否启动 Raft 循环（默认 true；被动副本置 false）。 */
  auto WithStartRaft(bool enabled = true) -> ReplicaBuilder &;

  /**
   * 生产/工具路径：Build 按 config **创建并移交**全部运行时组件（SQL 状态机、分段 WAL、
   * 快照存储、硬状态、TCP/Faulty transport、HTTP、SQL 服务），所有权归 `ReplicaApp`
   * （doc22 §5.4）；Build 负责 WAL 恢复与硬状态加载（`RecoverFromWal`/`LoadHardState`
   * 路径，R-TH-07）。
   *
   * 只支持 `state_machine == "sql"`（bustub-replica 工具唯一模式）；其他类型与嵌入式/
   * 测试路径使用显式依赖注入。WHY: owned 模式与显式 `WithStateMachine` / `WithStorageEngine`
   * / `WithTransport` / `WithMetrics` / `WithHttp` / `WithSqlHandler` 互斥（返回
   * `kOwnedRuntimeUnsupported`），避免两套装配来源静默打架。
   */
  auto WithOwnedRuntime(bool enabled = true) -> ReplicaBuilder &;
  auto HasOwnedRuntime() const -> bool { return owned_runtime_; }

  /** 只读/可改配置视图；非 const 版本视作"已显式配置"（方便嵌入式调用方改字段）。 */
  auto Config() -> replication::ReplicaConfig &;
  auto Config() const -> const replication::ReplicaConfig & { return config_; }

  auto HasConfig() const -> bool { return has_config_; }
  auto HasBuilt() const -> bool { return built_; }
  auto LastFailure() const -> ReplicaBuildFailure { return failure_; }

  /**
   * 纯校验：规范化配置 → `ValidateConfig` → 必填依赖检查。
   *
   * 不构造 `ReplicaServer`、不建 socket；与 `Build()` 共用同一套规则（`--check-config`
   * 类场景可直接复用）。
   */
  auto Validate(std::string *error) -> bool;

  /** 唯一构造入口；返回空 = 失败（`error` 有原因、`LastFailure()` 有分类）。 */
  auto Build(std::string *error) -> std::unique_ptr<ReplicaApp>;

 private:
  auto ValidateInputs(const replication::ReplicaConfig &config, std::string *error) -> bool;
  /**
   * Phase 2B：构造 ReplicaServer 并经 friend 写入可选 SQL 入口的私有装配字段
   * （sql_ingress_port_/sql_ingress_workers_，默认关闭；Start() 时才 bind/listen）。
   * 构造抛异常时返回 nullptr 并写 error_message（调用方映射到 kServerCreateFailed）。
   */
  auto MakeReplicaServer(const replication::ReplicaConfig &config, std::string *error_message)
      -> std::unique_ptr<replication::ReplicaServer>;
  /** owned runtime 的装配顺序；失败返回 nullptr 并填 error/分类。 */
  auto BuildOwnedRuntime(replication::ReplicaConfig config, std::string *error) -> std::unique_ptr<ReplicaApp>;
  /** M1/M4：成员模式装配（把规范化后的 bootstrap/join 参数与 DynamicTcpTransport 注入 ReplicaServer）。 */
  auto SetupMembership(replication::ReplicaServer &server, const replication::ReplicaConfig &config, std::string *error)
      -> bool;
  /**
   * 按 `config.object_store_uri` 创建对象存储 + 归档服务。
   *
   * 空 URI = 不启用（两个输出都置空，返回 true）。非空 URI：`MakeObjectStore` 失败
   * （非法 URI / s3 unsupported）→ false + error，`LastFailure() == kObjectStore`。
   * 成功时 ObjectStore 的所有权经这两个输出交给 App，`ReplicaArchiveService` 只借用
   * ObjectStore（声明顺序保证 service 先析构）。
   */
  auto BuildArchiveComponents(const replication::ReplicaConfig &config,
                              std::unique_ptr<replication::ObjectStore> *object_store,
                              std::unique_ptr<ReplicaArchiveService> *archive_service, std::string *error) -> bool;
  auto Fail(std::string *error, ReplicaBuildFailure failure, const std::string &message) -> std::unique_ptr<ReplicaApp>;

  replication::ReplicaConfig config_;
  bool has_config_{false};
  ReplicaAppDependencies deps_;
  bool built_{false};
  bool owned_runtime_{false};
  /** Build 内是否执行 RecoverFromWal/LoadHardState（默认关，兼容既有调用方）。 */
  bool recovery_{false};
  /** 是否执行 peers 规范化（默认开）。 */
  bool normalize_peers_{true};
  ReplicaBuildFailure failure_{ReplicaBuildFailure::kNone};
};

}  // namespace bustub::replica
