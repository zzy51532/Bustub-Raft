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
class HttpServer;
class MetricsRegistry;
class RaftTransport;
class StateMachine;
class WalStorage;
}  // namespace bustub::replication

namespace bustub::replica {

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
};

/**
 * ReplicaBuilder —— Phase 5 唯一装配入口（doc22 §4）。
 *
 * 本步（S3 + S4）范围：
 *   - 流式 `With*` 只记录配置/依赖，**不触发 IO**；
 *   - `Build()` 做 ①必填依赖检查 ②`ValidateConfig` 校验 ③固定 setter 序列（doc22 §4.3 B7）
 *     ④移交最小 `ReplicaApp`；不创建 WAL/快照/transport/HTTP 组件，也不做 WAL 恢复
 *     （`RecoverFromWal`/`LoadHardState` 依赖快照/硬状态组件，S5 接入）；
 *   - 依赖借用：调用方保证它们活过 `ReplicaApp`（C15-6 / R-TH-07）。**例外**：未调用
 *     `WithMetrics()` 时由 Build 创建 `MetricsRegistry` 并移交 App 所有权（B2/S4），
 *     App 在 Start 第 4 步注册；显式 `WithMetrics()` 仍是"借用 + Build 内注册"的 S3 兼容路径；
 *   - S4：识别 SQL 状态机后由 App 的 Start 启动 txn monitor（`deps_.sql_state_machine`）。
 *
 * 失败语义：任何失败都返回 `nullptr` + 非空 `error`，`LastFailure()` 给出分类；
 * `ReplicaServer` 是 `Build()` 的局部 `unique_ptr`，失败路径由析构 `Shutdown()` 清理，
 * 不会留下半初始化对象。`Build()` 成功后构建器进入 one-shot 终态（重复 Build 拒绝）。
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
   * S3 兼容路径：Build 末尾在锁外 `SetMetrics`（B1/C15-9；必须活过 App）。
   * 不调用本方法时 Build 创建 registry 并把所有权交给 App（Start 第 4 步注册，
   * registry 晚于 server 析构），见 `ReplicaAppDependencies::metrics`。
   */
  auto WithMetrics(replication::MetricsRegistry *metrics) -> ReplicaBuilder &;

  /** 可选：HTTP 服务（Build 只登记，不 Start；Start/Stop 由 App 委托）。 */
  auto WithHttp(replication::HttpServer *http) -> ReplicaBuilder &;

  /** 可选：SQL RPC handler；`state_machine == "sql"` 时是必填依赖。 */
  auto WithSqlHandler(SqlHandler handler) -> ReplicaBuilder &;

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
  auto Fail(std::string *error, ReplicaBuildFailure failure, const std::string &message)
      -> std::unique_ptr<ReplicaApp>;

  replication::ReplicaConfig config_;
  bool has_config_{false};
  ReplicaAppDependencies deps_;
  bool built_{false};
  ReplicaBuildFailure failure_{ReplicaBuildFailure::kNone};
};

}  // namespace bustub::replica
