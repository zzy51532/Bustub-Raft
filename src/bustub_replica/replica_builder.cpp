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

#include <algorithm>
#include <cstddef>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bustub_replica/replica_archive_service.h"
#include "bustub_replica/replica_readiness.h"
#include "bustub_replica/sql_state_machine.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/faulty_raft_transport.h"
#include "replication/hard_state.h"
#include "replication/http_server.h"
#include "replication/log.h"
#include "replication/metrics.h"
#include "replication/object_store.h"
#include "replication/raft_transport.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/startup.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_timeline.h"

// P4a：ReplicaServer 的 20 个装配 setter 已标 [[deprecated("use ReplicaBuilder/ReplicaApp")]]。
// 本文件是这些 setter 的**唯一合法调用方**（doc22 §4.3 B7 的固定装配序列），这些调用属于
// Builder 的实现细节而不是"待迁移代码"；因此在这个 TU 内局部关闭 deprecation 警告，
// 避免 -Werror=deprecated-declarations 把唯一装配入口判成编译错误。
// 注意：不要把这个 push 挪进头文件——否则所有调用点的废弃告警都会被一起吞掉。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif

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
  // M4：成员模式的拓扑由 --peers（显式 bootstrap）或 --join（空配置入群）决定，
  // 绝不能把空 peers 合成为 {port}：
  //   - join 节点必须在收到首个配置/快照前保持"没有任何成员配置"（不竞选、不接收复制）；
  //   - 无 peers 且无 join 的成员节点由 ConfigureMembership 生成 provisional 单节点
  //     bootstrap（explicit_bootstrap=false；磁盘有配置时以恢复结果为准）。
  if (config->membership_enabled) {
    if (config->join_endpoint.empty() && !config->peers.empty() && config->node_id >= 0 &&
        config->node_id < static_cast<int>(config->peers.size()) &&
        config->peers[static_cast<std::size_t>(config->node_id)] == 0) {
      config->peers[static_cast<std::size_t>(config->node_id)] = config->port;
    }
    return;
  }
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

// ────────────────────────────────────────────────────────────────────────────
// Phase 7 P2a：WAL 时间线 sidecar（纯旁路；不改 WAL 磁盘格式/wire）
//
// Builder 的职责只有三件：①按配置推导路径并打开（失败只告警）；②把配置注入
// `WalStorage`（`WalWriter` 构造时复用同一实例）；③注册 append/error 累计 gauge。
// 时间线写失败不会让 Build 失败，也不会改变任何 append 的返回值（见 WalWriter）。
// ────────────────────────────────────────────────────────────────────────────

/** 按配置创建并打开时间线；未启用/打开失败返回 nullptr（Build 继续）。 */
auto MakeWalTimeline(const replication::ReplicaConfig &config) -> std::shared_ptr<replication::WalTimeline> {
  const auto path = replication::ResolveWalTimelinePath(config);
  if (path.empty()) {
    return nullptr;
  }
  auto timeline = std::make_shared<replication::WalTimeline>(path, config.wal_timeline_fsync);
  std::string error;
  if (!timeline->Open(&error)) {
    replication::Logger::Event(replication::LogLevel::kWarn, "wal_timeline_open_failed",
                               {{"path", path}, {"error", error}});
    return nullptr;
  }
  return timeline;
}

/** 打包"路径 + fsync + 已打开实例"；空 path = 关闭（WalWriter 零开销）。 */
auto MakeWalTimelineOptions(const replication::ReplicaConfig &config,
                            std::shared_ptr<replication::WalTimeline> timeline) -> replication::WalTimelineOptions {
  replication::WalTimelineOptions options;
  options.path = replication::ResolveWalTimelinePath(config);
  options.fsync = config.wal_timeline_fsync;
  options.timeline = std::move(timeline);
  return options;
}

/** 注册时间线 gauge（只读累计计数）；未启用时不注册，/metrics 不出现这两个名字。 */
void RegisterWalTimelineMetrics(replication::MetricsRegistry *metrics, const std::string &node_label,
                                const std::shared_ptr<replication::WalTimeline> &timeline) {
  if (metrics == nullptr || timeline == nullptr) {
    return;
  }
  metrics->RegisterGauge("wal_timeline_append_total", node_label,
                         [timeline]() { return static_cast<double>(timeline->AppendCount()); });
  metrics->RegisterGauge("wal_timeline_error_total", node_label,
                         [timeline]() { return static_cast<double>(timeline->ErrorCount()); });
}

/**
 * M4：创建 owned runtime 的出站 transport。
 *
 * 静态模式保持 TcpTransport + FaultyRaftTransport 装饰器（默认 owned SQL runtime 行为不变）；
 * 成员模式用 DynamicTcpTransport（按 ReplicaId 解析可变 endpoint 表，Join/learner/voter/换机都走它）。
 */
void MakeOwnedTransport(const replication::ReplicaConfig &config,
                        std::unique_ptr<replication::TcpTransport> *tcp_transport,
                        std::unique_ptr<replication::FaultyRaftTransport> *faulty_transport,
                        std::unique_ptr<replication::DynamicTcpTransport> *dynamic_transport,
                        replication::RaftTransport **transport) {
  if (config.membership_enabled) {
    *dynamic_transport = std::make_unique<replication::DynamicTcpTransport>(config.node_id);
    if (!config.auth_token.empty()) {
      (*dynamic_transport)->SetAuthToken(config.auth_token);
    }
    *transport = dynamic_transport->get();
    return;
  }
  *tcp_transport = std::make_unique<replication::TcpTransport>(config.peers);
  if (!config.auth_token.empty()) {
    (*tcp_transport)->SetAuthToken(config.auth_token);
  }
  for (std::size_t peer = 0; peer < config.peer_hosts.size() && peer < config.peers.size(); peer++) {
    if (config.peers[peer] > 0 && !config.peer_hosts[peer].empty()) {
      (*tcp_transport)->SetPeerAddress(static_cast<int>(peer), config.peer_hosts[peer], config.peers[peer]);
    }
  }
  *faulty_transport =
      std::make_unique<replication::FaultyRaftTransport>(tcp_transport->get(), static_cast<int>(config.peers.size()));
  *transport = faulty_transport->get();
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

auto ReplicaBuilder::WithSnapshotStore(replication::SnapshotStore *snapshot_store) -> ReplicaBuilder & {
  deps_.snapshot_store = snapshot_store;
  return *this;
}

auto ReplicaBuilder::WithSnapshotFile(replication::SnapshotFile *snapshot_file) -> ReplicaBuilder & {
  deps_.snapshot_file = snapshot_file;
  return *this;
}

auto ReplicaBuilder::WithHardState(replication::HardState *hard_state) -> ReplicaBuilder & {
  deps_.hard_state = hard_state;
  return *this;
}

auto ReplicaBuilder::WithRecovery(bool enabled) -> ReplicaBuilder & {
  recovery_ = enabled;
  return *this;
}

auto ReplicaBuilder::WithPeerNormalization(bool enabled) -> ReplicaBuilder & {
  normalize_peers_ = enabled;
  return *this;
}

auto ReplicaBuilder::WithStartRaft(bool enabled) -> ReplicaBuilder & {
  deps_.start_raft = enabled;
  return *this;
}

auto ReplicaBuilder::WithOwnedRuntime(bool enabled) -> ReplicaBuilder & {
  owned_runtime_ = enabled;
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
    Fail(error, ReplicaBuildFailure::kTransportMissing, "transport is required: call WithTransport() before Build()");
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

// ────────────────────────────────────────────────────────────────────────────
// Phase 6 S5：可选对象存储归档组件（两条装配路径共用）
//
// 借用/所有权契约：
//   - `ObjectStore` 由 Builder 创建（MakeObjectStore 纯构造，不做 IO），所有权经
//     `ReplicaApp` 的 `owned_object_store_` 移交 App，App 析构时晚于归档服务析构；
//   - `ReplicaArchiveService` 只**借用**该 ObjectStore（裸指针），不会释放它；
//   - 本地快照/WAL 目录只以字符串记录在 `ReplicaArchiveOptions`，不持有
//     SnapshotStore / WalLog 指针（归档是只读旁路，不与数据面共享对象）。
// ────────────────────────────────────────────────────────────────────────────
auto ReplicaBuilder::BuildArchiveComponents(const replication::ReplicaConfig &config,
                                            std::unique_ptr<replication::ObjectStore> *object_store,
                                            std::unique_ptr<ReplicaArchiveService> *archive_service, std::string *error)
    -> bool {
  object_store->reset();
  archive_service->reset();
  if (config.object_store_uri.empty()) {
    return true;  // 未配置 = Phase 5 行为（不创建任何对象存储对象）
  }
  std::string store_error;
  auto store = replication::MakeObjectStore(config.object_store_uri, &store_error);
  if (store == nullptr) {
    failure_ = ReplicaBuildFailure::kObjectStore;
    if (error != nullptr) {
      *error = "object store: " + (store_error.empty()
                                       ? std::string("cannot create object store for URI ") + config.object_store_uri
                                       : store_error);
    }
    return false;
  }
  ReplicaArchiveOptions options;
  options.snapshot_dir = config.snapshot_dir;
  options.wal_archive_dir = config.archive_dir;
  // P0-2：把节点 WAL 目录里的时间线 sidecar 一并归档（ArchiveWal 严格校验后上传，
  // manifest 记录其指纹）；路径推导与 `WalWriter` 注入的时间线路径同一口径。
  options.wal_timeline_path = replication::ResolveWalTimelinePath(config);
  options.archive_prefix = config.archive_prefix;
  try {
    *archive_service = std::make_unique<ReplicaArchiveService>(std::move(options), store.get());
  } catch (const std::exception &exception) {
    failure_ = ReplicaBuildFailure::kObjectStore;
    if (error != nullptr) {
      *error = std::string("create archive service failed: ") + exception.what();
    }
    return false;
  } catch (...) {
    failure_ = ReplicaBuildFailure::kObjectStore;
    if (error != nullptr) {
      *error = "create archive service failed: unknown exception";
    }
    return false;
  }
  *object_store = std::move(store);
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
  if (normalize_peers_) {
    NormalizeConfig(&config);
  }
  if (owned_runtime_) {
    // S5：owned 模式只校验配置；依赖由 Build 创建，不存在"漏注入"问题。
    const auto check = replication::ValidateConfig(config);
    if (!check.Ok()) {
      if (error != nullptr) {
        *error = "config invalid: " + JoinErrors(check.errors);
      }
      failure_ = ReplicaBuildFailure::kConfigInvalid;
      return false;
    }
    if (config.state_machine != "sql") {
      if (error != nullptr) {
        *error = "owned runtime requires state_machine 'sql' (got '" + config.state_machine + "')";
      }
      failure_ = ReplicaBuildFailure::kOwnedRuntimeUnsupported;
      return false;
    }
    return true;
  }
  return ValidateInputs(config, error);
}

auto ReplicaBuilder::MakeReplicaServer(const replication::ReplicaConfig &config, std::string *error_message)
    -> std::unique_ptr<replication::ReplicaServer> {
  std::unique_ptr<replication::ReplicaServer> server;
  try {
    server = std::make_unique<replication::ReplicaServer>(config.node_id, config.port);
  } catch (const std::exception &exception) {
    if (error_message != nullptr) {
      *error_message = std::string("ReplicaServer construction failed: ") + exception.what();
    }
    return nullptr;
  }
  // Phase 2B：可选事件驱动 SQL 入口的私有装配字段（0 = 关闭）；Start() 时才 bind/listen。
  server->sql_ingress_port_ = config.sql_ingress_port;
  server->sql_ingress_workers_ = config.sql_ingress_workers;
  return server;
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
    return Fail(error, ReplicaBuildFailure::kConfigMissing, "config is not set: call WithConfig() before Build()");
  }

  // B0 + B1：规范化副本 + 校验；失败时还没有创建任何组件/线程/socket。
  auto config = config_;
  if (normalize_peers_) {
    NormalizeConfig(&config);
  }
  if (owned_runtime_) {
    // S5/M4：生产/工具路径——Build 创建并移交全部运行时组件（App 拥有）。成员模式
    // （--membership/--join）与静态模式共用同一 owned runtime，出站 transport 在
    // BuildOwnedRuntime 内选择 DynamicTcpTransport，SQL 服务/快照/Host 装配不变。
    return BuildOwnedRuntime(std::move(config), error);
  }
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
  std::string server_error;
  auto server = MakeReplicaServer(config, &server_error);
  if (server == nullptr) {
    return Fail(error, ReplicaBuildFailure::kServerCreateFailed, server_error);
  }

  // ── B7：固定 setter 序列（顺序即不变量，doc22 §4.3 B7）─────────────────────
  // 1) 网络/背压/认证：必须在 Start() 前生效。
  server->SetBindAddress(config.bind_address);                                  // B7-1
  server->SetMaxConnections(static_cast<std::size_t>(config.max_connections));  // B7-2
  server->SetAuthToken(config.auth_token);                                      // B7-3
  server->SetFaultInjectionEnabled(config.fault_injection_enabled);             // B7-4
  // 2) 时序/lease：先设时序再开 lease，保证 R-INV-14 的准入校验用的是最终参数
  //    （相反顺序下，先按默认 election_timeout=300ms 拒绝过的 lease 不会因为后设
  //    更大的选举超时而自动恢复，属于静默丢配置）。
  server->SetHeartbeatMs(config.heartbeat_ms);               // B7-17（提前到 lease 之前）
  server->SetElectionTimeoutMs(config.election_timeout_ms);  // B7-17（提前到 lease 之前）
  server->SetLeaseDurationMs(config.lease_duration_ms);      // B7-6
  server->SetMaxClockDriftMs(config.max_clock_drift_ms);     // B7-7
  server->SetLeaseReadEnabled(config.lease_read);            // B7-5（最后开关：用最终时序参数校验）
  // 3) 状态机/持久化：必须在恢复与 Start() 前挂上；SetWalStorage 只创建 WalWriter（不启动线程）。
  server->SetStateMachine(deps_.state_machine);  // B7-8
  // P2a：WAL 时间线 sidecar —— Builder 打开 + 注入储层，WalWriter 构造时复用同一实例；
  // 默认按 config.data_dir/wal_path 推导路径（空 = 关闭），打开失败只告警不阻塞 Build。
  const auto wal_timeline = MakeWalTimeline(config);
  deps_.storage_engine->SetTimelineOptions(MakeWalTimelineOptions(config, wal_timeline));
  server->SetWalStorage(deps_.storage_engine);  // B7-11
  // 3b) S6：持久化恢复输入 + 恢复（Set* → RecoverFromWal → LoadHardState → 集群/时序）。
  //     方向一 C4：RecoverFromWal 已固定「快照→WAL→term 校验→重放→HST1」顺序并 fail-fast；
  //     只有显式 WithRecovery() 才执行（默认保持 S3/S4 "调用方自己恢复"语义）。
  if (deps_.snapshot_store != nullptr) {
    server->SetSnapshotStore(deps_.snapshot_store);
  }
  if (deps_.snapshot_file != nullptr) {
    server->SetSnapshotFile(deps_.snapshot_file);
  }
  if (deps_.hard_state != nullptr) {
    server->SetHardState(deps_.hard_state);
  }
  if (config.membership_enabled && !SetupMembership(*server, config, error)) {
    return nullptr;
  }
  if (recovery_) {
    std::string recovery_error;
    if (!server->RecoverFromWal(&recovery_error)) {
      return Fail(error, ReplicaBuildFailure::kRecovery, "recover failed: " + recovery_error);
    }
    if (deps_.hard_state != nullptr && !server->LoadHardState(&recovery_error)) {
      return Fail(error, ReplicaBuildFailure::kRecovery, "load hard state failed: " + recovery_error);
    }
  }
  // 4) 集群/出站 RPC：per-peer 容器与 transport 必须在 StartRaft() 前就绪。
  server->SetClusterPorts(config.peers);  // B7-15
  server->SetTransport(deps_.transport);  // B7-16
  // 5) 其余装配参数。
  server->SetSnapshotChunkBudget(config.snapshot_chunk_budget);  // B7-18
  // 6) 可选观测/服务端 handler：SetMetrics 在 SetClusterPorts/SetTransport 之后、锁外注册
  //    （B1/C15-9：per-peer / RPC 指标才齐），SQL handler 必须在 Start() 前设置（B7-19）。
  if (deps_.metrics != nullptr) {
    server->SetMetrics(deps_.metrics);
  }
  // P2a：时间线 gauges。外部 registry 与 App 自有 registry 都注册在同一个 MetricsRegistry 上
  // （App 自有 registry 在 Start 第 4 步才 SetMetrics，但 RegisterGauge 不依赖 server）。
  RegisterWalTimelineMetrics(deps_.metrics != nullptr ? deps_.metrics : owned_metrics.get(),
                             "node=\"" + std::to_string(config.node_id) + "\"", wal_timeline);
  if (deps_.sql_handler) {
    server->SetSqlHandler(deps_.sql_handler);
  }

  // S4：识别 SQL 状态机（借用指针），供 App 的 txn monitor 与 Run() 使用；不改变所有权。
  deps_.sql_state_machine = nullptr;
  if (config.state_machine == "sql") {
    deps_.sql_state_machine = dynamic_cast<SqlCommandStateMachine *>(deps_.state_machine);
  }

  // Phase 6 S5：可选对象存储归档（空 URI = 不启用；失败分类 kObjectStore）。
  // ObjectStore 所有权随 App 移交；ReplicaArchiveService 只借用它。
  std::unique_ptr<replication::ObjectStore> object_store;
  std::unique_ptr<ReplicaArchiveService> archive_service;
  if (!BuildArchiveComponents(config, &object_store, &archive_service, error)) {
    return nullptr;
  }

  // B10：移交给 App；到这一步所有可失败步骤已经完成，App 构造不抛（只 move 成员）。
  // `MarkReady()` 是 Builder 的最后一步：App 状态 kNew → kReady（Build 成功的可 Start 状态）。
  auto app = std::unique_ptr<ReplicaApp>(new ReplicaApp(std::move(config), deps_, std::move(server),
                                                        std::move(owned_metrics), ReplicaOwnedRuntime{},
                                                        std::move(object_store), std::move(archive_service)));
  app->MarkReady();
  built_ = true;
  return app;
}

// ────────────────────────────────────────────────────────────────────────────
// S5：owned runtime（生产/工具路径）——按 doc22 §4.3 B2–B10 创建组件并移交 App。
//
// 与旧 tools/bustub-replica/main.cpp A6–A13 逐段对应；唯一差别是所有权从 main 的
// 局部变量搬到 App 的 ReplicaOwnedRuntime（R-TH-07：组件必须晚于 server 析构），
// 启动失败由局部 unique_ptr 逆序析构 + ~ReplicaServer→Shutdown 兜底。
// ────────────────────────────────────────────────────────────────────────────

auto ReplicaBuilder::BuildOwnedRuntime(replication::ReplicaConfig config, std::string *error)
    -> std::unique_ptr<ReplicaApp> {
  // B1：唯一配置校验入口（与 --check-config / replicationd 同源）。
  const auto check = replication::ValidateConfig(config);
  if (!check.Ok()) {
    return Fail(error, ReplicaBuildFailure::kConfigInvalid, "config invalid: " + JoinErrors(check.errors));
  }
  // 本步只实现 bustub-replica 工具需要的 SQL 模式；其他状态机走显式注入（S6）。
  if (config.state_machine != "sql") {
    return Fail(error, ReplicaBuildFailure::kOwnedRuntimeUnsupported,
                "owned runtime requires state_machine 'sql' (got '" + config.state_machine + "')");
  }
  // 两套装配来源不允许混用（否则无法判断谁拥有/谁注册）。
  if (deps_.state_machine != nullptr || deps_.storage_engine != nullptr || deps_.transport != nullptr ||
      deps_.metrics != nullptr || deps_.http != nullptr || deps_.sql_handler || deps_.snapshot_store != nullptr ||
      deps_.snapshot_file != nullptr || deps_.hard_state != nullptr) {
    return Fail(error, ReplicaBuildFailure::kOwnedRuntimeUnsupported,
                "WithOwnedRuntime() cannot be combined with explicit With*() dependencies");
  }

  // B2：指标注册表（App 拥有；Start 第 4 步 SetMetrics，与旧 main 的登记时机一致）。
  auto metrics = std::make_unique<replication::MetricsRegistry>();

  // B3：SQL 状态机（BusTub 实例；借用给 server 的 StateMachineHost 与应用层 Run）。
  std::unique_ptr<SqlCommandStateMachine> sql_state_machine;
  try {
    sql_state_machine = std::make_unique<SqlCommandStateMachine>(config.db_path, config.node_id);
  } catch (const std::exception &exception) {
    return Fail(error, ReplicaBuildFailure::kStateMachineCreateFailed,
                std::string("create sql state machine: ") + exception.what());
  } catch (...) {
    return Fail(error, ReplicaBuildFailure::kStateMachineCreateFailed, "create sql state machine: unknown exception");
  }
  auto *sql_state_machine_ptr = sql_state_machine.get();
  std::string component_error;

  // B4：持久化组件（WAL/快照/硬状态）。构造顺序与旧 main 一致：WAL Open 失败在任何
  // 线程启动之前；快速失败路径没有需要 Shutdown 的资源。
  auto wal_log = std::make_unique<replication::WalLog>(config.data_dir);
  if (!config.archive_dir.empty()) {
    wal_log->SetArchiveDir(config.archive_dir);
  }
  // P2a：WAL 时间线 sidecar（默认开启；路径由 data_dir 推导）。打开失败只告警：
  // 时间线是旁路，不允许把"WAL 都还没打开"的失败归因/升级成启动失败。
  const auto wal_timeline = MakeWalTimeline(config);
  wal_log->SetTimelineOptions(MakeWalTimelineOptions(config, wal_timeline));
  if (!wal_log->Open(&component_error)) {
    return Fail(error, ReplicaBuildFailure::kWal, "open raft wal: " + component_error);
  }
  auto snapshot_store = std::make_unique<replication::SnapshotStore>(config.snapshot_dir);
  snapshot_store->CleanupBroken();
  auto hard_state = std::make_unique<replication::HardState>(config.hard_state_path);
  if (!hard_state->Load(&component_error)) {
    return Fail(error, ReplicaBuildFailure::kHardState, "hard state: " + component_error);
  }

  // B5：出站 RPC（静态 = TcpTransport + Faulty 装饰器；成员模式 = DynamicTcpTransport）。
  std::unique_ptr<replication::TcpTransport> tcp_transport;
  std::unique_ptr<replication::FaultyRaftTransport> faulty_transport;
  std::unique_ptr<replication::DynamicTcpTransport> dynamic_transport;
  replication::RaftTransport *transport = nullptr;
  MakeOwnedTransport(config, &tcp_transport, &faulty_transport, &dynamic_transport, &transport);

  // B6：ReplicaServer（构造只装配回调，不启动线程；含 Phase 2B 可选 SQL ingress 私有字段）。
  std::string server_error;
  auto server = MakeReplicaServer(config, &server_error);
  if (server == nullptr) {
    return Fail(error, ReplicaBuildFailure::kServerCreateFailed, server_error);
  }

  // B7：固定 setter 序列（与显式注入路径同一顺序；持久化组件按旧 main 次序挂载）。
  server->SetBindAddress(config.bind_address);
  server->SetMaxConnections(static_cast<std::size_t>(config.max_connections));
  server->SetAuthToken(config.auth_token);
  server->SetFaultInjectionEnabled(config.fault_injection_enabled);
  server->SetHeartbeatMs(config.heartbeat_ms);
  server->SetElectionTimeoutMs(config.election_timeout_ms);
  server->SetLeaseDurationMs(config.lease_duration_ms);
  server->SetMaxClockDriftMs(config.max_clock_drift_ms);
  server->SetLeaseReadEnabled(config.lease_read);
  server->SetStateMachine(sql_state_machine_ptr);
  server->SetSnapshotStore(snapshot_store.get());
  server->SetWalStorage(wal_log.get());
  server->SetHardState(hard_state.get());
  // M4：成员模式在恢复前注入 bootstrap/join 与动态 transport（同显式注入路径的顺序）。
  deps_.transport = transport;
  if (config.membership_enabled && !SetupMembership(*server, config, error)) {
    return nullptr;  // SetupMembership 已填写 error 与 failure_（局部 unique_ptr 逆序清理）
  }
  // B7-13/B7-14：恢复（旧 main 次序：先 RecoverFromWal、再 LoadHardState；均在
  // SetClusterPorts/SetTransport 之前，与 items 重建 per-peer 容器前的恢复一致）。
  // 方向一 C4：`RecoverFromWal` 已按统一顺序完成「快照（CRC 校验/回退）→ WAL 尾部（torn
  // tail 截断、缺段/空洞 FENCE）→ 下标连续/term 不回退 → commit/applied=base → HST1」；
  // 失败即 kRecovery（FENCE，拒绝启动）。第二个 LoadHardState 是对同一份磁盘 HST1 的
  // 幂等重读（保持旧 main 的显式语义；不会改变已校验过的 term/vote）。
  if (!server->RecoverFromWal(&component_error)) {
    return Fail(error, ReplicaBuildFailure::kRecovery, "recover: " + component_error);
  }
  if (!server->LoadHardState(&component_error)) {
    return Fail(error, ReplicaBuildFailure::kRecovery, "load hard state: " + component_error);
  }
  server->SetClusterPorts(config.peers);
  server->SetTransport(transport);
  server->SetSnapshotChunkBudget(config.snapshot_chunk_budget);

  // B8：SQL 服务（旧 main A8：consensus 端口 → service → RegisterMetrics → gauges → handler）。
  auto sql_consensus = std::make_unique<ServerSqlConsensus>(server.get());
  auto sql_service = std::make_unique<SqlReplicaService>(sql_state_machine_ptr, sql_consensus.get(),
                                                         SqlReplicaOptions{config.node_id});
  auto *sql_service_ptr = sql_service.get();
  sql_service->RegisterMetrics(metrics.get(), config.node_id);
  const auto node_label = "node=\"" + std::to_string(config.node_id) + "\"";
  metrics->RegisterGauge("sql_fenced", node_label,
                         [sql_state_machine_ptr] { return sql_state_machine_ptr->Fenced() ? 1.0 : 0.0; });
  metrics->RegisterGauge("sql_apply_lag", node_label, [server_ptr = server.get()] {
    return static_cast<double>(std::max(0, server_ptr->CommitIndex() - server_ptr->LastApplied()));
  });
  // P2a：时间线 gauges（append/error 累计计数；未启用时 RegisterWalTimelineMetrics 为空操作）。
  RegisterWalTimelineMetrics(metrics.get(), node_label, wal_timeline);
  server->SetSqlHandler([sql_service_ptr](const replication::SqlRequest &request) -> replication::SqlReply {
    return sql_service_ptr->Handle(request);
  });

  // B9：HTTP（只创建对象 + 注册路由，不 Start；App::Start 第 3 步启动、Stop 第 3 步先停）。
  std::unique_ptr<replication::HttpServer> http;
  if (config.metrics_port > 0) {
    http = std::make_unique<replication::HttpServer>(config.metrics_port);
    http->SetBindAddress(config.metrics_bind);
    auto *metrics_ptr = metrics.get();
    http->Route("/metrics", [metrics_ptr] { return replication::HttpResponse{200, metrics_ptr->Render()}; });
    http->Route("/healthz", [] { return replication::HttpResponse{200, "ok\n"}; });
    // P0-5：/readyz 在 App 构造之后统一注册（见下方 `InstallReadinessRoute`），
    // 与 `tools/replicationd` 共用同一判定；这里不手写 Fenced()/LeaderId() 逻辑。
  }

  // Phase 6 S5：可选对象存储归档（空 URI = 不启用；失败分类 kObjectStore）。
  // 在 B10 移交前创建：失败时局部 unique_ptr 逆序析构，不留下半初始化资源。
  std::unique_ptr<replication::ObjectStore> object_store;
  std::unique_ptr<ReplicaArchiveService> archive_service;
  if (!BuildArchiveComponents(config, &object_store, &archive_service, error)) {
    return nullptr;
  }

  // B10：借用视图 + 所有权移交。deps_.metrics 保持空 = App 自有 registry（Start 注册）。
  deps_.state_machine = sql_state_machine_ptr;
  deps_.storage_engine = wal_log.get();
  deps_.transport = transport;
  deps_.metrics = nullptr;
  deps_.http = http.get();
  deps_.sql_state_machine = sql_state_machine_ptr;
  deps_.sql_handler = nullptr;  // handler 已装进 server（捕获 sql_service），这里无需再借

  ReplicaOwnedRuntime runtime;
  runtime.state_machine = std::move(sql_state_machine);
  runtime.storage_engine = std::move(wal_log);
  runtime.snapshot_store = std::move(snapshot_store);
  runtime.hard_state = std::move(hard_state);
  runtime.tcp_transport = std::move(tcp_transport);
  runtime.faulty_transport = std::move(faulty_transport);
  runtime.dynamic_transport = std::move(dynamic_transport);
  runtime.http = std::move(http);
  runtime.sql_consensus = std::move(sql_consensus);
  runtime.sql_service = std::move(sql_service);

  auto app = std::unique_ptr<ReplicaApp>(new ReplicaApp(std::move(config), deps_, std::move(server), std::move(metrics),
                                                        std::move(runtime), std::move(object_store),
                                                        std::move(archive_service)));
  // P0-5：/readyz 统一语义（进程存活 + 未 FENCE + Raft 已启动 + 有 leader），
  // 与 tools/replicationd 调用同一个 `InstallReadinessRoute`；必须在 App 构造后注册，
  // 因为路由回调要捕获 App 指针（App::Stop 先停 HTTP 再 reset server，C15-9 保证安全）。
  InstallReadinessRoute(app->Http(), app.get(), sql_state_machine_ptr);
  app->MarkReady();
  built_ = true;
  return app;
}

auto ReplicaBuilder::SetupMembership(replication::ReplicaServer &server, const replication::ReplicaConfig &config,
                                     std::string *error) -> bool {
  auto *dynamic_transport = dynamic_cast<replication::DynamicTcpTransport *>(deps_.transport);
  if (dynamic_transport == nullptr) {
    failure_ = ReplicaBuildFailure::kTransportMissing;
    if (error != nullptr) {
      *error = "membership mode requires WithTransport(DynamicTcpTransport)";
    }
    return false;
  }
  server.ConfigureMembership(config, dynamic_transport);
  return true;
}

}  // namespace bustub::replica

// P4a：与文件开头的 push 配对，恢复默认的 deprecation 警告状态。
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
