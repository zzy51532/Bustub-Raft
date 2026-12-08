//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_builder.cpp
//
// Identification: src/bustub_replica/replica_builder.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "bustub_replica/replica_builder.h"

#include <cstddef>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bustub_replica/sql_state_machine.h"
#include "replication/http_server.h"
#include "replication/metrics.h"
#include "replication/raft_transport.h"
#include "replication/startup.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_storage.h"

namespace bustub::replica {

namespace {

/**
 * B0：拷贝/规范化配置（doc22 §4.3 B0 / §3.5 派生规则）。
 *
 *   - `peers` 为空 → 单节点 `{port}`；
 *   - `peers[node_id] == 0` → 自己那一项填 `port`。
 *
 * 只做与"装配语义"有关的派生；路径默认值属于工具层（options.cpp），Builder 不做隐式默认。
 */
void NormalizeConfig(replication::ReplicaConfig *config) {
  if (config->peers.empty()) {
    // port 非法时留给 ValidateConfig 报更准确的错（避免再派生出一个 peers[0] 非法）。
    if (config->port > 0 && config->port <= 65535) {
      config->peers.push_back(config->port);
    }
    return;
  }
  if (config->node_id >= 0 && config->node_id < static_cast<int>(config->peers.size()) &&
      config->peers[static_cast<std::size_t>(config->node_id)] == 0) {
    config->peers[static_cast<std::size_t>(config->node_id)] = config->port;
  }
}

/** 把最多 3 条校验错误拼成一行，避免超长错误串淹没日志。 */
auto JoinErrors(const std::vector<std::string> &errors) -> std::string {
  std::string joined;
  const std::size_t shown = errors.size() < 3 ? errors.size() : 3;
  for (std::size_t index = 0; index < shown; index++) {
    if (index != 0) {
      joined += "; ";
    }
    joined += errors[index];
  }
  if (errors.size() > shown) {
    joined += "; ... (+" + std::to_string(errors.size() - shown) + " more)";
  }
  return joined;
}

}  // namespace

auto ReplicaBuilder::Config() -> replication::ReplicaConfig & {
  has_config_ = true;  // 通过可变视图配置字段，等价于"显式给了配置"
  return config_;
}

auto ReplicaBuilder::WithConfig(replication::ReplicaConfig config) -> ReplicaBuilder & {
  config_ = std::move(config);
  has_config_ = true;
  return *this;
}

auto ReplicaBuilder::WithStateMachine(replication::StateMachine *state_machine) -> ReplicaBuilder & {
  deps_.state_machine = state_machine;
  return *this;
}

auto ReplicaBuilder::WithStorageEngine(replication::WalStorage *storage_engine) -> ReplicaBuilder & {
  deps_.storage_engine = storage_engine;
  return *this;
}

auto ReplicaBuilder::WithTransport(replication::RaftTransport *transport) -> ReplicaBuilder & {
  deps_.transport = transport;
  return *this;
}

auto ReplicaBuilder::WithMetrics(replication::MetricsRegistry *metrics) -> ReplicaBuilder & {
  deps_.metrics = metrics;
  return *this;
}

auto ReplicaBuilder::WithHttp(replication::HttpServer *http) -> ReplicaBuilder & {
  deps_.http = http;
  return *this;
}

auto ReplicaBuilder::WithSqlHandler(SqlHandler handler) -> ReplicaBuilder & {
  deps_.sql_handler = std::move(handler);
  return *this;
}

auto ReplicaBuilder::Fail(std::string *error, ReplicaBuildFailure failure, const std::string &message)
    -> std::unique_ptr<ReplicaApp> {
  failure_ = failure;
  if (error != nullptr) {
    *error = message;
  }
  return nullptr;
}

auto ReplicaBuilder::ValidateInputs(const replication::ReplicaConfig &config, std::string *error) -> bool {
  // B1：唯一配置校验入口（与 replicationd --check-config 同源，doc22 §3.4/§8.1）。
  const auto check = replication::ValidateConfig(config);
  if (!check.Ok()) {
    Fail(error, ReplicaBuildFailure::kConfigInvalid, "config invalid: " + JoinErrors(check.errors));
    return false;
  }

  // 必填依赖：Builder 不创建组件，缺一个就无法把 server 装成"可启动"状态。
  if (deps_.state_machine == nullptr) {
    Fail(error, ReplicaBuildFailure::kStateMachineMissing,
         "state machine is required: call WithStateMachine() before Build()");
    return false;
  }
  if (deps_.storage_engine == nullptr) {
    Fail(error, ReplicaBuildFailure::kStorageEngineMissing,
         "storage engine is required: call WithStorageEngine() before Build()");
    return false;
  }
  if (deps_.transport == nullptr) {
    Fail(error, ReplicaBuildFailure::kTransportMissing,
         "transport is required: call WithTransport() before Build()");
    return false;
  }
  // 条件必填：配置声明了 SQL 状态机，却没有 SQL RPC handler → 起来也不能服务 SQL。
  if (config.state_machine == "sql" && !deps_.sql_handler) {
    Fail(error, ReplicaBuildFailure::kSqlHandlerMissing,
         "state_machine 'sql' requires a SQL handler: call WithSqlHandler() before Build()");
    return false;
  }
  // 条件必填：要暴露 metrics 端口，却没有 HTTP 对象 → /metrics /healthz /readyz 全缺失。
  if (config.metrics_port > 0 && deps_.http == nullptr) {
    Fail(error, ReplicaBuildFailure::kHttpMissing,
         "metrics_port > 0 requires an HttpServer: call WithHttp() before Build()");
    return false;
  }
  return true;
}

auto ReplicaBuilder::Validate(std::string *error) -> bool {
  if (error != nullptr) {
    error->clear();
  }
  failure_ = ReplicaBuildFailure::kNone;
  if (!has_config_) {
    if (error != nullptr) {
      *error = "config is not set: call WithConfig() before Validate()/Build()";
    }
    failure_ = ReplicaBuildFailure::kConfigMissing;
    return false;
  }
  auto config = config_;
  NormalizeConfig(&config);
  return ValidateInputs(config, error);
}

auto ReplicaBuilder::Build(std::string *error) -> std::unique_ptr<ReplicaApp> {
  if (error != nullptr) {
    error->clear();
  }
  failure_ = ReplicaBuildFailure::kNone;

  if (built_) {
    return Fail(error, ReplicaBuildFailure::kAlreadyBuilt,
                "builder is one-shot: Build() already succeeded; create a new ReplicaBuilder");
  }
  if (!has_config_) {
    return Fail(error, ReplicaBuildFailure::kConfigMissing,
                "config is not set: call WithConfig() before Build()");
  }

  // B0 + B1：规范化副本 + 校验；失败时还没有创建任何组件/线程/socket。
  auto config = config_;
  NormalizeConfig(&config);
  if (!ValidateInputs(config, error)) {
    return nullptr;
  }

  // B2（S4）：metrics registry。调用方显式 WithMetrics() 时是"借用 + Build 内注册"的
  // 兼容路径；否则由 Build 创建并随 App 一起移交所有权，App 在 Start 第 4 步才
  // SetMetrics（doc22 §5.2 S4；声明顺序保证 registry 晚于 server 析构，C15-9）。
  std::unique_ptr<replication::MetricsRegistry> owned_metrics;
  if (deps_.metrics == nullptr) {
    owned_metrics = std::make_unique<replication::MetricsRegistry>();
  }

  // B6：ReplicaServer 构造（doc22 §1.2.1：构造只装配回调，不启动线程）。用局部 unique_ptr：
  // 后续任何异常/早退都由 ~ReplicaServer → Shutdown() 清理，不会留下半初始化对象。
  std::unique_ptr<replication::ReplicaServer> server;
  try {
    server = std::make_unique<replication::ReplicaServer>(config.node_id, config.port);
  } catch (const std::exception &exception) {
    return Fail(error, ReplicaBuildFailure::kServerCreateFailed,
                std::string("ReplicaServer construction failed: ") + exception.what());
  }

  // ── B7：固定 setter 序列（顺序即不变量，doc22 §4.3 B7）─────────────────────
  // 1) 网络/背压/认证：必须在 Start() 前生效。
  server->SetBindAddress(config.bind_address);                                 // B7-1
  server->SetMaxConnections(static_cast<std::size_t>(config.max_connections));  // B7-2
  server->SetAuthToken(config.auth_token);                                      // B7-3
  server->SetFaultInjectionEnabled(config.fault_injection_enabled);             // B7-4
  // 2) 时序/lease：先设时序再开 lease，保证 R-INV-14 的准入校验用的是最终参数
  //    （相反顺序下，先按默认 election_timeout=300ms 拒绝过的 lease 不会因为后设
  //    更大的选举超时而自动恢复，属于静默丢配置）。
  server->SetHeartbeatMs(config.heartbeat_ms);              // B7-17（提前到 lease 之前）
  server->SetElectionTimeoutMs(config.election_timeout_ms);  // B7-17（提前到 lease 之前）
  server->SetLeaseDurationMs(config.lease_duration_ms);      // B7-6
  server->SetMaxClockDriftMs(config.max_clock_drift_ms);     // B7-7
  server->SetLeaseReadEnabled(config.lease_read);            // B7-5（最后开关：用最终时序参数校验）
  // 3) 状态机/持久化：必须在恢复与 Start() 前挂上；SetWalStorage 只创建 WalWriter（不启动线程）。
  server->SetStateMachine(deps_.state_machine);   // B7-8
  server->SetWalStorage(deps_.storage_engine);    // B7-11
  // 4) 集群/出站 RPC：per-peer 容器与 transport 必须在 StartRaft() 前就绪。
  server->SetClusterPorts(config.peers);   // B7-15
  server->SetTransport(deps_.transport);  // B7-16
  // 5) 其余装配参数。
  server->SetSnapshotChunkBudget(config.snapshot_chunk_budget);  // B7-18
  // 6) 可选观测/服务端 handler：SetMetrics 在 SetClusterPorts/SetTransport 之后、锁外注册
  //    （B1/C15-9：per-peer / RPC 指标才齐），SQL handler 必须在 Start() 前设置（B7-19）。
  if (deps_.metrics != nullptr) {
    server->SetMetrics(deps_.metrics);
  }
  if (deps_.sql_handler) {
    server->SetSqlHandler(deps_.sql_handler);
  }

  // S4：识别 SQL 状态机（借用指针），供 App 的 txn monitor 与 Run() 使用；不改变所有权。
  deps_.sql_state_machine = nullptr;
  if (config.state_machine == "sql") {
    deps_.sql_state_machine = dynamic_cast<SqlCommandStateMachine *>(deps_.state_machine);
  }

  // B10：移交给 App；到这一步所有可失败步骤已经完成，App 构造不抛（只 move 成员）。
  // `MarkReady()` 是 Builder 的最后一步：App 状态 kNew → kReady（Build 成功的可 Start 状态）。
  auto app = std::unique_ptr<ReplicaApp>(
      new ReplicaApp(std::move(config), deps_, std::move(server), std::move(owned_metrics)));
  app->MarkReady();
  built_ = true;
  return app;
}

}  // namespace bustub::replica
