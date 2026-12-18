//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replicationd.cpp
//
// Identification: tools/replicationd/replicationd.cpp
//
// One Raft replica per process: owns its log and serves AppendEntries over TCP.
// Three of these (plus a BusTub leader) form the multi-process replicated WAL.
//
// P7 P0-1：装配迁到 `ReplicaBuilder` + `ReplicaApp`（Phase 5 S6 的工具路径）。
// 本文件不再手写 `ReplicaServer` 构造/12 个 setter，也不再有"server 构造之后
// 任何一条 return 跳过 Shutdown"的早退窗口：
//   - 所有可能失败的装配（WAL 打开、快照/hard state 恢复、server 构造、HTTP）都在
//     `ReplicaBuilder::Build()` 里，失败返回 nullptr（R-TH-07 的早退 UAF 收口）；
//   - 构建成功即由 `ReplicaApp` 托管 server 与全部运行时组件，App 析构自动 `Stop()`；
//   - 本文件的退出路径只剩：`Build` 失败（无 server）、`Start` 失败（App 已逆序回滚）、
//     正常停机（先停快照线程，再由 App 按 HTTP → server 顺序停机并打日志）。
//
// CLI / config key / `--check-config` / 退出码 / 日志文案保持与迁移前一致。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>   // NOLINT
#include <csignal>  // std::signal
#include <cstddef>
#include <cstdint>
#include <cstdio>   // std::printf
#include <cstdlib>  // std::atoi
#include <memory>
#include <sstream>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_builder.h"
#include "bustub_replica/replica_readiness.h"
#include "replication/config.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/hard_state.h"
#include "replication/http_server.h"
#include "replication/log.h"
#include "replication/metrics.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/startup.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/version.h"
#include "replication/wal_file.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"

namespace {

/** 信号处理里只能碰 sig_atomic_t；真正的清理在主循环里做。 */
volatile std::sig_atomic_t g_stop_requested = 0;

void HandleStopSignal(int /*signal*/) { g_stop_requested = 1; }

auto StopRequested() -> bool { return g_stop_requested != 0; }

void Usage() {
  std::printf(
      "usage: replicationd --config <path> | [--id <N> --port <P>] [options]\n"
      "  Runs one replica on 0.0.0.0:<P> (its own process).\n"
      "  --config <path>  key=value config (node_id/port/peers/wal/hard_state/snapshot/metrics_port)\n"
      "  --idle-ms <T>    exit after T ms without any log/commit change (0 = run until killed)\n"
      "  --wal <path>     persist the log here (fsync before every ACK)\n"
      "  --data-dir <d>   persist the log as segments: <d>/wal-<start>.log + <d>/CURRENT\n"
      "  --segment-bytes <n> rotate a WAL segment after n bytes (default 64 MiB)\n"
      "  --hard-state <p> persist Raft term/votedFor here (fsync before every granted vote)\n"
      "  --snapshot <p>   persist installed snapshots here (v1 单文件)\n"
      "  --snapshot-dir <d>  v2 快照目录：<d>/snap-<index>/{MANIFEST,state.bin}\n"
      "  --state-machine <t> log (默认，状态=日志前缀) | kv (payload = k=v / -k)\n"
      "  --snapshot-interval-ms <n>  每隔 n 毫秒打一次快照（0 = 关）\n"
      "  --peers <list>   symmetric mode: id:port,id:port,... (enables election/heartbeat)\n"
      "  --metrics-port <p> expose /metrics /healthz /readyz on this port (0 = off)\n"
      "  --metrics-bind <addr> metrics bind address (default 127.0.0.1; use 0.0.0.0 in containers)\n"
      "  --auth-token <s> shared-secret for RPC auth (all peers must match; empty = off)\n"
      "  --object-store-uri <uri>  object store URI (Phase 6; parsed/validated, archive service not run by "
      "replicationd)\n"
      "  --archive-prefix <p>     object store key prefix for archives (Phase 6; same as config key archive_prefix)\n"
      "  --allow-fault-rpc enable remote SetPeerFaults (default off; demo/test only)\n"
      "  --lease-read     enable leader-lease fast reads (requires bounded clock drift; default off)\n"
      "  --lease-duration-ms <ms> lease length (default 150; must leave margin under election timeout)\n"
      "  --max-clock-drift-ms <ms> assumed max clock drift (default 20)\n"
      "  --log-json       structured logs (one JSON object per line)\n"
      "  --log-level <l>  debug|info|warn|error (default: info)\n"
      "  --check-config   validate config/dirs and exit (0 = ok, 2 = invalid)\n"
      "  --version        print version and exit\n"
      "  --import-v1-snapshot <file>  convert a v1 single-file snapshot into a v2 generation\n"
      "  --membership     enable dynamic membership: learner join + joint consensus promote/remove/replace\n"
      "                   (default off; config: membership; without --peers/--join bootstraps single voter)\n"
      "  --join <host:port>  empty-disk learner: seed address used to send Join (implies --membership)\n"
      "  --advertise-host <h>  host advertised in membership endpoints / Join (default 127.0.0.1)\n");
}

/**
 * 内存模式（既没 `--data-dir` 也没 `--wal`）的 WalStorage 空实现。
 *
 * 迁移到 Builder 后 storage engine 是必填依赖（`ReplicaAppDependencies::storage_engine`），
 * 而历史行为是"不挂 WalStorage → `PersistLogLocked` 直接成功、不落盘"（测试/演示模式）。
 * 这个空实现保持等价语义：不写盘、恢复为空日志、fsync 计数恒 0；组提交线程仍由
 * `RecoverFromWal()` 正常启动，所以 ACK 路径不会因为"writer 未启动"而失败。
 */
class MemoryOnlyWalStorage final : public bustub::replication::WalStorage {
 public:
  auto Append(const bustub::replication::WalEntry & /*entry*/, std::string * /*error*/) -> bool override {
    return true;
  }

  auto AppendBatch(const std::vector<bustub::replication::WalEntry> & /*entries*/, std::string * /*error*/)
      -> bool override {
    return true;
  }

  auto Recover(std::vector<bustub::replication::WalEntry> *entries, std::string * /*error*/) -> bool override {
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

/** Build 失败 → 进程退出码：配置类 = 2（与 `--check-config` 一致），其余启动失败 = 1。 */
auto BuildExitCode(bustub::replica::ReplicaBuildFailure failure) -> int {
  switch (failure) {
    case bustub::replica::ReplicaBuildFailure::kConfigMissing:
    case bustub::replica::ReplicaBuildFailure::kConfigInvalid:
    case bustub::replica::ReplicaBuildFailure::kOwnedRuntimeUnsupported:
      return 2;
    default:
      return 1;
  }
}

}  // namespace

auto main(int argc, char **argv) -> int {
  // 先读配置文件，再用命令行覆盖。
  bustub::replication::ReplicaConfig config;
  for (int i = 1; i < argc; i++) {
    if (std::string{argv[i]} == "--config" && i + 1 < argc) {
      std::string config_error;
      if (!config.LoadFromFile(argv[i + 1], &config_error)) {
        std::fprintf(stderr, "replicationd: %s\n", config_error.c_str());
        return 2;
      }
    }
  }

  int id = config.node_id >= 0 ? config.node_id : 0;
  int port = config.port;
  int idle_ms = 0;
  int metrics_port = config.metrics_port;
  std::string wal_path = config.wal_path;
  std::string data_dir = config.data_dir;
  int segment_bytes = config.wal_segment_bytes;
  std::string hard_state_path = config.hard_state_path;
  std::string snapshot_path = config.snapshot_path;
  std::string snapshot_dir = config.snapshot_dir;
  std::string state_machine_kind = config.state_machine;
  int snapshot_interval_ms = config.snapshot_interval_ms;
  std::string peers;
  std::string bind_address{"127.0.0.1"};
  std::string metrics_bind{"127.0.0.1"};
  std::string auth_token;
  // Phase 6 S5：对象存储配置（与配置文件同名 key；可在命令行覆盖）。
  std::string object_store_uri = config.object_store_uri;
  std::string archive_prefix = config.archive_prefix;
  bool allow_fault_rpc = false;
  bool lease_read = false;
  int lease_duration_ms = 150;
  int max_clock_drift_ms = 20;
  std::string import_snapshot_path;
  bool membership_enabled = config.membership_enabled;
  std::string join_endpoint = config.join_endpoint;
  std::string advertise_host = config.advertise_host.empty() ? "127.0.0.1" : config.advertise_host;
  bool log_json = false;
  bustub::replication::LogLevel log_level = bustub::replication::LogLevel::kInfo;
  bool check_config_only = false;

  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    const auto next_int = [&](int fallback) { return (i + 1 < argc) ? std::atoi(argv[++i]) : fallback; };
    if (arg == "--config") {
      ++i;  // 前面已经扫描并加载过，这里只跳过它的参数
    } else if (arg == "--id") {
      id = next_int(id);
    } else if (arg == "--port") {
      port = next_int(port);
    } else if (arg == "--idle-ms") {
      idle_ms = next_int(idle_ms);
    } else if (arg == "--wal") {
      wal_path = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--data-dir") {
      data_dir = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--segment-bytes") {
      segment_bytes = next_int(segment_bytes);
    } else if (arg == "--hard-state") {
      hard_state_path = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--snapshot") {
      snapshot_path = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--snapshot-dir") {
      snapshot_dir = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--state-machine") {
      state_machine_kind = (i + 1 < argc) ? argv[++i] : "log";
    } else if (arg == "--snapshot-interval-ms") {
      snapshot_interval_ms = next_int(snapshot_interval_ms);
    } else if (arg == "--peers") {
      peers = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--bind") {
      bind_address = (i + 1 < argc) ? argv[++i] : "127.0.0.1";
    } else if (arg == "--metrics-port") {
      metrics_port = next_int(metrics_port);
    } else if (arg == "--metrics-bind") {
      metrics_bind = (i + 1 < argc) ? argv[++i] : "127.0.0.1";
    } else if (arg == "--auth-token") {
      auth_token = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--object-store-uri") {
      object_store_uri = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--archive-prefix") {
      archive_prefix = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--allow-fault-rpc") {
      allow_fault_rpc = true;
    } else if (arg == "--lease-read") {
      lease_read = true;
    } else if (arg == "--lease-duration-ms") {
      lease_duration_ms = next_int(lease_duration_ms);
    } else if (arg == "--max-clock-drift-ms") {
      max_clock_drift_ms = next_int(max_clock_drift_ms);
    } else if (arg == "--import-v1-snapshot") {
      import_snapshot_path = (i + 1 < argc) ? argv[++i] : "";
    } else if (arg == "--membership") {
      membership_enabled = true;
    } else if (arg == "--join") {
      join_endpoint = (i + 1 < argc) ? argv[++i] : "";
      membership_enabled = true;
    } else if (arg == "--advertise-host") {
      advertise_host = (i + 1 < argc) ? argv[++i] : "127.0.0.1";
    } else if (arg == "--log-json") {
      log_json = true;
    } else if (arg == "--log-level") {
      const char *value = (i + 1 < argc) ? argv[++i] : nullptr;
      bustub::replication::LogLevel parsed{};
      if (value == nullptr || !bustub::replication::Logger::ParseLevel(value, &parsed)) {
        std::fprintf(stderr, "replicationd: invalid --log-level (want debug|info|warn|error)\n");
        return 2;
      }
      log_level = parsed;
    } else if (arg == "--check-config") {
      check_config_only = true;
    } else if (arg == "--version") {
      std::printf("replicationd %s (protocol v%d)\n", bustub::replication::kReplicationVersion,
                  bustub::replication::kProtocolVersion);
      return 0;
    } else if (arg == "--help" || arg == "-h") {
      Usage();
      return 0;
    } else {
      std::fprintf(stderr, "replicationd: unknown argument: %s\n", arg.c_str());
      Usage();
      return 2;
    }
  }

  // 迁移模式不需要端口/服务，只要文件与目录。
  if (port <= 0 && import_snapshot_path.empty()) {
    Usage();
    return 2;
  }

  // 解析 --peers：id:port 或 id:host:port（host 可以是 IP 或 DNS 名），逗号分隔。
  std::vector<int> cluster_ports = config.peers;
  std::vector<std::string> peer_hosts(cluster_ports.size(), "127.0.0.1");
  for (std::size_t index = 0; index < config.peer_hosts.size() && index < peer_hosts.size(); index++) {
    if (!config.peer_hosts[index].empty()) {
      peer_hosts[index] = config.peer_hosts[index];
    }
  }
  if (!peers.empty()) {
    cluster_ports.clear();
    peer_hosts.clear();
    std::stringstream stream{peers};
    std::string item;
    while (std::getline(stream, item, ',')) {
      std::vector<std::string> parts;
      std::stringstream item_stream{item};
      std::string part;
      while (std::getline(item_stream, part, ':')) {
        parts.push_back(part);
      }
      if (parts.size() < 2) {
        continue;
      }
      const int peer_id = std::atoi(parts[0].c_str());
      // id:port → 回环；id:host:port → 指定地址。
      const std::string host = parts.size() >= 3 ? parts[1] : "127.0.0.1";
      const int peer_port = std::atoi(parts.back().c_str());
      if (peer_id < 0) {
        continue;
      }
      if (peer_id >= static_cast<int>(cluster_ports.size())) {
        cluster_ports.resize(static_cast<std::size_t>(peer_id + 1), 0);
        peer_hosts.resize(static_cast<std::size_t>(peer_id + 1), "127.0.0.1");
      }
      cluster_ports[static_cast<std::size_t>(peer_id)] = peer_port;
      peer_hosts[static_cast<std::size_t>(peer_id)] = host;
    }
    if (id >= static_cast<int>(cluster_ports.size())) {
      cluster_ports.resize(static_cast<std::size_t>(id + 1), 0);
      peer_hosts.resize(static_cast<std::size_t>(id + 1), "127.0.0.1");
    }
    cluster_ports[static_cast<std::size_t>(id)] = port;
    peer_hosts[static_cast<std::size_t>(id)] = advertise_host;
  }

  // ---- 一次性迁移：v1 单文件快照（内容=日志前缀）→ v2 世代目录 ----
  if (!import_snapshot_path.empty()) {
    if (snapshot_dir.empty()) {
      std::fprintf(stderr, "replicationd: --import-v1-snapshot requires --snapshot-dir\n");
      return 2;
    }
    bustub::replication::SnapshotFile v1{import_snapshot_path};
    int index = 0;
    int term = 0;
    std::vector<bustub::replication::WalEntry> entries;
    std::string error;
    if (!v1.Read(&index, &term, &entries, &error)) {
      std::fprintf(stderr, "replicationd: cannot read v1 snapshot: %s\n", error.c_str());
      return 1;
    }
    if (static_cast<int>(entries.size()) != index) {
      std::fprintf(stderr, "replicationd: v1 snapshot is inconsistent (%zu entries, last_index=%d)\n", entries.size(),
                   index);
      return 1;
    }
    // v1 存的就是日志前缀，用 LogPrefixStateMachine 重放成状态，再按 v2 落盘。
    bustub::replication::LogPrefixStateMachine machine;
    for (const auto &entry : entries) {
      machine.Apply(entry);
    }
    std::vector<char> state;
    if (!machine.Serialize(&state)) {
      std::fprintf(stderr, "replicationd: cannot serialize imported state\n");
      return 1;
    }
    bustub::replication::SnapshotStore store{snapshot_dir};
    if (!store.Save(index, term, state, &error)) {
      std::fprintf(stderr, "replicationd: cannot write v2 snapshot: %s\n", error.c_str());
      return 1;
    }
    std::printf("replicationd: imported v1 snapshot (%d entries) -> %s/snap-%d\n", index, snapshot_dir.c_str(), index);
    return 0;
  }

  // ---- 启动校验：配置/目录/端口问题在对外服务之前暴露 ----
  bustub::replication::ReplicaConfig effective = config;
  effective.node_id = id;
  effective.port = port;
  effective.peers = cluster_ports;
  effective.wal_path = wal_path;
  effective.data_dir = data_dir;
  effective.wal_segment_bytes = segment_bytes;
  effective.hard_state_path = hard_state_path;
  effective.snapshot_path = snapshot_path;
  effective.snapshot_dir = snapshot_dir;
  effective.state_machine = state_machine_kind;
  effective.snapshot_interval_ms = snapshot_interval_ms;
  effective.metrics_port = metrics_port;
  effective.object_store_uri = object_store_uri;
  effective.archive_prefix = archive_prefix;
  effective.membership_enabled = membership_enabled;
  effective.join_endpoint = join_endpoint;
  effective.advertise_host = advertise_host;
  effective.peer_hosts = peer_hosts;

  const auto check = bustub::replication::ValidateConfig(effective);
  for (const auto &warning : check.warnings) {
    std::fprintf(stderr, "replicationd: warning: %s\n", warning.c_str());
  }
  if (!check.Ok()) {
    for (const auto &issue : check.errors) {
      std::fprintf(stderr, "replicationd: %s\n", issue.c_str());
    }
    return 2;
  }
  // Phase 6 S5：object_store_uri/archive_prefix 在本工具里只做解析 + 格式校验；
  // replicationd 不运行归档服务（归档由 bustub-replica 的 --object-store-uri 提供），
  // 因此显式提示，避免"配置了对象存储但静默不归档"（Phase 5 的禁止静默忽略原则）。
  if (!effective.object_store_uri.empty()) {
    std::fprintf(stderr,
                 "replicationd: warning: object_store_uri is parsed and validated but replicationd does not run the "
                 "archive service (use bustub-replica --object-store-uri/--archive-prefix for archiving)\n");
  }
  if (lease_read) {
    const int rtt_margin_ms = 20;
    if (lease_duration_ms <= 0 || max_clock_drift_ms < 0 ||
        lease_duration_ms + max_clock_drift_ms + rtt_margin_ms >= effective.election_timeout_ms) {
      std::fprintf(
          stderr,
          "replicationd: unsafe lease config: lease(%d) + drift(%d) + margin(%d) must be < election_timeout(%d)\n",
          lease_duration_ms, max_clock_drift_ms, rtt_margin_ms, effective.election_timeout_ms);
      return 2;
    }
  }
  if (check_config_only) {
    std::printf("replicationd: config ok (node=%d port=%d peers=%zu%s%s%s)\n", id, port, cluster_ports.size(),
                data_dir.empty() ? " memory-only" : " wal=segmented", snapshot_dir.empty() ? "" : " snapshot=v2",
                membership_enabled ? " membership=on" : "");
    return 0;
  }
  // 防御（ValidateConfig 已拒绝该组合）：--snapshot-interval-ms 必须有 --snapshot-dir，
  // 否则自动快照线程无处落盘。放在装配之前，保持"配置错误 = 退出码 2。
  if (snapshot_interval_ms > 0 && snapshot_dir.empty()) {
    std::fprintf(stderr, "replicationd: --snapshot-interval-ms requires --snapshot-dir\n");
    return 2;
  }

  bustub::replication::Logger::Configure(log_json, id, log_level);
  std::signal(SIGINT, HandleStopSignal);
  std::signal(SIGTERM, HandleStopSignal);

  // ---- 装配前的一次性组件（生命周期都长于 ReplicaApp：借用契约 C15-6/R-TH-07）----
  // 顺序与迁移前一致：状态机/快照 → WAL → v1 快照粒度 → hard state → transport → HTTP。
  std::unique_ptr<bustub::replication::StateMachine> state_machine;
  if (state_machine_kind == "kv") {
    state_machine = std::make_unique<bustub::replication::KvStateMachine>();
  } else if (state_machine_kind == "log") {
    state_machine = std::make_unique<bustub::replication::LogPrefixStateMachine>();
  } else {
    std::fprintf(stderr, "replicationd: unknown --state-machine: %s\n", state_machine_kind.c_str());
    return 2;
  }

  std::unique_ptr<bustub::replication::SnapshotStore> snapshot_store;
  if (!snapshot_dir.empty()) {
    snapshot_store = std::make_unique<bustub::replication::SnapshotStore>(snapshot_dir);
    const auto broken = snapshot_store->CleanupBroken();
    if (broken > 0) {
      bustub::replication::Logger::Event(bustub::replication::LogLevel::kWarn, "snapshot_cleanup",
                                         {{"removed", std::to_string(broken)}});
    }
  }

  std::string error;
  std::unique_ptr<bustub::replication::WalStorage> wal_storage;
  // data_dir 优先：产品化形态是分段 WAL；--wal 保留给单文件/测试场景；
  // 两者都没有 = 内存模式（空实现保持"不落盘但可 ACK"的历史语义）。
  if (!data_dir.empty()) {
    auto wal_log = std::make_unique<bustub::replication::WalLog>(data_dir);
    if (segment_bytes > 0) {
      wal_log->SetSegmentLimits(static_cast<std::uint64_t>(segment_bytes), 1000000);
    }
    if (!wal_log->Open(&error)) {
      std::fprintf(stderr, "replicationd: %s\n", error.c_str());
      return 1;
    }
    wal_storage = std::move(wal_log);
  } else if (!wal_path.empty()) {
    auto wal_file = std::make_unique<bustub::replication::WalFile>(wal_path);
    if (!wal_file->Open(&error)) {
      std::fprintf(stderr, "replicationd: %s\n", error.c_str());
      return 1;
    }
    wal_storage = std::move(wal_file);
  } else {
    wal_storage = std::make_unique<MemoryOnlyWalStorage>();
  }

  std::unique_ptr<bustub::replication::SnapshotFile> snapshot_file;
  if (!snapshot_path.empty()) {
    // v1 单文件快照：必须在恢复之前挂上，否则恢复时看不到它。
    snapshot_file = std::make_unique<bustub::replication::SnapshotFile>(snapshot_path);
  }
  std::unique_ptr<bustub::replication::HardState> hard_state;
  if (!hard_state_path.empty()) {
    hard_state = std::make_unique<bustub::replication::HardState>(hard_state_path);
    // 兼容：迁移前是"先 Load 一次并原样打印错误"，Builder 的恢复路径随后还会
    // LoadHardState（旧实现同样是两次 Load）。保留这次预检让损坏的 hard state
    // 在装配前以完全相同的文案失败，而不是被包成 "load hard state failed: ..."。
    if (!hard_state->Load(&error)) {
      std::fprintf(stderr, "replicationd: %s\n", error.c_str());
      return 1;
    }
  }

  std::unique_ptr<bustub::replication::DynamicTcpTransport> dynamic_transport;
  std::unique_ptr<bustub::replication::TcpTransport> static_transport;
  bustub::replication::RaftTransport *transport = nullptr;
  if (membership_enabled) {
    dynamic_transport = std::make_unique<bustub::replication::DynamicTcpTransport>(id);
    if (!auth_token.empty()) {
      dynamic_transport->SetAuthToken(auth_token);
    }
    transport = dynamic_transport.get();
  } else {
    static_transport = std::make_unique<bustub::replication::TcpTransport>(cluster_ports);
    if (!auth_token.empty()) {
      static_transport->SetAuthToken(auth_token);
    }
    for (std::size_t peer = 0; peer < cluster_ports.size(); peer++) {
      if (cluster_ports[peer] > 0) {
        const std::string host = peer < peer_hosts.size() ? peer_hosts[peer] : "127.0.0.1";
        static_transport->SetPeerAddress(static_cast<int>(peer), host, cluster_ports[peer]);
      }
    }
    transport = static_transport.get();
  }

  std::unique_ptr<bustub::replication::HttpServer> http_server;
  if (metrics_port > 0) {
    http_server = std::make_unique<bustub::replication::HttpServer>(metrics_port);
    http_server->SetBindAddress(metrics_bind);
  }

  // ---- 运行时配置：CLI 覆盖配置文件，命令行专属字段（bind/auth/租约/故障注入）
  // 以 CLI 变量为准（迁移前这些字段由各 setter 直接接收 CLI 值，配置文件的同名 key
  // 在运行时并不生效；保持这一行为，避免修 P0-1 时顺带改变启动语义）。
  bustub::replication::ReplicaConfig runtime_config = effective;
  runtime_config.bind_address = bind_address;
  runtime_config.auth_token = auth_token;
  runtime_config.fault_injection_enabled = allow_fault_rpc;
  runtime_config.lease_read = lease_read;
  runtime_config.lease_duration_ms = lease_duration_ms;
  runtime_config.max_clock_drift_ms = max_clock_drift_ms;
  runtime_config.peers = cluster_ports;
  runtime_config.peer_hosts = peer_hosts;
  runtime_config.metrics_bind = metrics_bind;
  runtime_config.metrics_port = metrics_port;
  // replicationd 不运行归档服务：不要在 Build 里创建 ObjectStore（否则 s3 等
  // "语法合法但本 build unsupported"的 URI 会让本工具启动失败，与迁移前行为不符）。
  runtime_config.object_store_uri.clear();
  runtime_config.archive_prefix.clear();

  // ---- 唯一装配入口：Builder 构造 ReplicaServer + 托管全部依赖（含恢复）----
  // 语义映射（迁移前的手写 setter → 配置字段）：
  //   SetBindAddress/SetAuthToken/SetFaultInjectionEnabled/SetLease* → runtime_config
  //   SetStateMachine/SetSnapshotStore/SetSnapshotFile/SetWalStorage/SetHardState → With*()
  //   SetClusterPorts/SetTransport/SetHeartbeatMs/SetElectionTimeoutMs → runtime_config/With*()
  //   RecoverFromWal/LoadHardState → WithRecovery()（Build 内按 C15-8 顺序执行）
  //   Start()/StartRaft()/SetMetrics()/HTTP.Start() → ReplicaApp::Start()
  // 无 --peers 时保持被动副本语义：不合成单节点 peers、不启动选举循环。
  bustub::replica::ReplicaBuilder builder;
  builder.WithConfig(runtime_config)
      .WithStateMachine(state_machine.get())
      .WithStorageEngine(wal_storage.get())
      .WithTransport(transport)
      .WithRecovery()
      .WithPeerNormalization(false)
      .WithStartRaft(membership_enabled || !cluster_ports.empty());
  if (snapshot_store != nullptr) {
    builder.WithSnapshotStore(snapshot_store.get());
  }
  if (snapshot_file != nullptr) {
    builder.WithSnapshotFile(snapshot_file.get());
  }
  if (hard_state != nullptr) {
    builder.WithHardState(hard_state.get());
  }
  if (http_server != nullptr) {
    builder.WithHttp(http_server.get());
  }
  auto app = builder.Build(&error);
  if (app == nullptr) {
    std::fprintf(stderr, "replicationd: %s\n", error.c_str());
    return BuildExitCode(builder.LastFailure());
  }

  // HTTP 路由在 App::Start 之前注册（Build 只登记 HTTP 对象、不 Start）。
  // 捕获对象由 App 托管：App::Stop 先停 HTTP 再 Shutdown/reset server，registry 晚于
  // server 析构（C15-9），因此路由回调在生命周期内始终指向存活对象。
  if (http_server != nullptr) {
    auto *metrics = app->Metrics();
    http_server->Route("/metrics", [metrics]() { return bustub::replication::HttpResponse{200, metrics->Render()}; });
    http_server->Route("/healthz", []() { return bustub::replication::HttpResponse{200, "ok\n"}; });
    // P0-5：/readyz 统一语义（进程存活 + 未 FENCE + Raft 已启动 + 有 leader），
    // 与 ReplicaBuilder 的 owned-runtime 路径调用同一个 `InstallReadinessRoute`。
    // replicationd 只运行 kv/log 状态机（没有 SQL 状态机），SQL FENCE 源传 nullptr；
    // Raft 安装快照失败 fence 由 ProbeReplicaServer 从 RaftNode 读取。
    bustub::replica::InstallReadinessRoute(http_server.get(), app.get(), nullptr);
  }

  // ---- 启动：失败由 App 逆序回滚（HTTP → server），析构再兜底 Stop ----
  if (!app->Start(&error)) {
    // 保持迁移前的失败文案：端口占用打印 "replica <id> failed to bind 127.0.0.1:<port>"，
    // HTTP 启动失败打印底层原因；其余按 App 的错误串打印。
    const std::string bind_prefix = "replica app: cannot bind port ";
    const std::string http_prefix = "replica app: cannot start http server: ";
    if (error.rfind(bind_prefix, 0) == 0) {
      std::fprintf(stderr, "replicationd: replica %d failed to bind 127.0.0.1:%d\n", id, port);
    } else if (error.rfind(http_prefix, 0) == 0) {
      std::fprintf(stderr, "replicationd: %s\n", error.substr(http_prefix.size()).c_str());
    } else {
      std::fprintf(stderr, "replicationd: %s\n", error.c_str());
    }
    return 1;
  }
  // App::Start 内部的启动顺序是 server.Start → (StartRaft) → HTTP.Start → SetMetrics，
  // 与迁移前一致的可观测事件只剩这两条（SetMetrics 由 App 在 HTTP 起来后完成）。
  if (metrics_port > 0) {
    bustub::replication::Logger::Event(bustub::replication::LogLevel::kInfo, "metrics_listening",
                                       {{"port", std::to_string(metrics_port)}});
  }
  bustub::replication::Logger::Event(
      bustub::replication::LogLevel::kInfo, "listening",
      {{"port", std::to_string(port)},
       {"log", std::to_string(app->Server().LogSize())},
       {"term", std::to_string(app->Server().Term())},
       {"mode", membership_enabled ? "membership" : (cluster_ports.empty() ? "single" : "symmetric")},
       {"wal", data_dir.empty() ? (wal_path.empty() ? "memory" : "single-file") : "segmented"},
       {"snapshot", snapshot_dir.empty() ? "off" : "v2"},
       {"state_machine", state_machine_kind},
       {"bind", bind_address},
       {"lease_read", lease_read ? "on" : "off"},
       {"version", bustub::replication::kReplicationVersion}});

  // 自动快照：状态机序列化 + 落盘 + 回收 WAL，一条链都在 TakeSnapshot 里。
  std::atomic<bool> snapshot_stop{false};
  std::thread snapshot_thread;
  if (snapshot_interval_ms > 0 && snapshot_store != nullptr) {
    auto *server = &app->Server();
    snapshot_thread = std::thread([&snapshot_stop, snapshot_interval_ms, server]() {
      while (!snapshot_stop.load()) {
        for (int slept = 0; slept < snapshot_interval_ms && !snapshot_stop.load(); slept += 50) {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (snapshot_stop.load()) {
          break;
        }
        const int index = server->TakeSnapshot();
        if (index > 0) {
          bustub::replication::Logger::Event(bustub::replication::LogLevel::kInfo, "snapshot",
                                             {{"index", std::to_string(index)}});
        }
      }
    });
  }
  const auto stop_snapshot = [&]() {
    snapshot_stop = true;
    if (snapshot_thread.joinable()) {
      snapshot_thread.join();
    }
  };

  // 统一停机路径：停快照线程 → App::Stop（HTTP → server.Shutdown → server.reset）→ 退出 0。
  // 顺序很重要：先停掉会写日志的线程，再由 App 收掉 HTTP/server；App 析构再兜底一次。
  const auto shutdown = [&](const char *reason) {
    bustub::replication::Logger::Event(bustub::replication::LogLevel::kInfo, "shutdown_begin",
                                       {{"reason", reason},
                                        {"log", std::to_string(app->Server().LogSize())},
                                        {"commit", std::to_string(app->Server().CommitIndex())}});
    stop_snapshot();
    app->Stop();
    bustub::replication::Logger::Event(bustub::replication::LogLevel::kInfo, "shutdown_complete", {});
    return 0;
  };

  if (idle_ms <= 0) {
    while (!StopRequested()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return shutdown("signal");
  }

  // Idle-exit mode (used by automated demos/tests): stop when nothing changes.
  int last_log = -1;
  int last_commit = -1;
  auto last_change = std::chrono::steady_clock::now();
  while (true) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    if (StopRequested()) {
      return shutdown("signal");
    }
    const int log_size = app->Server().LogSize();
    const int commit_index = app->Server().CommitIndex();
    if (log_size != last_log || commit_index != last_commit) {
      last_log = log_size;
      last_commit = commit_index;
      last_change = std::chrono::steady_clock::now();
      continue;
    }
    if (std::chrono::steady_clock::now() - last_change > std::chrono::milliseconds(idle_ms)) {
      break;
    }
  }
  return shutdown("idle");
}
