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
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>   // NOLINT
#include <csignal>  // std::signal
#include <cstdio>   // std::printf
#include <cstdlib>  // std::atoi
#include <memory>
#include <sstream>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replication/config.h"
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
      "  --allow-fault-rpc enable remote SetPeerFaults (default off; demo/test only)\n"
      "  --lease-read     enable leader-lease fast reads (requires bounded clock drift; default off)\n"
      "  --lease-duration-ms <ms> lease length (default 150; must leave margin under election timeout)\n"
      "  --max-clock-drift-ms <ms> assumed max clock drift (default 20)\n"
      "  --log-json       structured logs (one JSON object per line)\n"
      "  --log-level <l>  debug|info|warn|error (default: info)\n"
      "  --check-config   validate config/dirs and exit (0 = ok, 2 = invalid)\n"
      "  --version        print version and exit\n"
      "  --import-v1-snapshot <file>  convert a v1 single-file snapshot into a v2 generation\n");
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
  bool allow_fault_rpc = false;
  bool lease_read = false;
  int lease_duration_ms = 150;
  int max_clock_drift_ms = 20;
  std::string import_snapshot_path;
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
    peer_hosts[static_cast<std::size_t>(id)] = bind_address;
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
    std::printf("replicationd: config ok (node=%d port=%d peers=%zu%s%s)\n", id, port, cluster_ports.size(),
                data_dir.empty() ? " memory-only" : " wal=segmented", snapshot_dir.empty() ? "" : " snapshot=v2");
    return 0;
  }

  bustub::replication::Logger::Configure(log_json, id, log_level);
  std::signal(SIGINT, HandleStopSignal);
  std::signal(SIGTERM, HandleStopSignal);

  bustub::replication::MetricsRegistry metrics;
  bustub::replication::TcpTransport transport{cluster_ports};
  if (!auth_token.empty()) {
    transport.SetAuthToken(auth_token);
  }
  for (std::size_t peer = 0; peer < cluster_ports.size(); peer++) {
    if (cluster_ports[peer] > 0) {
      const std::string host = peer < peer_hosts.size() ? peer_hosts[peer] : "127.0.0.1";
      transport.SetPeerAddress(static_cast<int>(peer), host, cluster_ports[peer]);
    }
  }
  bustub::replication::ReplicaServer server{id, port};
  server.SetBindAddress(bind_address);
  server.SetAuthToken(auth_token);
  server.SetFaultInjectionEnabled(allow_fault_rpc);
  server.SetLeaseReadEnabled(lease_read);
  server.SetLeaseDurationMs(lease_duration_ms);
  server.SetMaxClockDriftMs(max_clock_drift_ms);
  std::unique_ptr<bustub::replication::HttpServer> http_server;
  std::unique_ptr<bustub::replication::WalStorage> wal_storage;
  std::unique_ptr<bustub::replication::HardState> hard_state;
  std::unique_ptr<bustub::replication::SnapshotFile> snapshot_file;
  std::unique_ptr<bustub::replication::SnapshotStore> snapshot_store;
  std::unique_ptr<bustub::replication::StateMachine> state_machine;
  std::string error;

  // 状态机 + 快照存储必须先挂：恢复时要先把快照装回状态机，再重放 WAL 尾部。
  if (!snapshot_dir.empty()) {
    snapshot_store = std::make_unique<bustub::replication::SnapshotStore>(snapshot_dir);
    const auto broken = snapshot_store->CleanupBroken();
    if (broken > 0) {
      bustub::replication::Logger::Event(bustub::replication::LogLevel::kWarn, "snapshot_cleanup",
                                         {{"removed", std::to_string(broken)}});
    }
    if (state_machine_kind == "kv") {
      state_machine = std::make_unique<bustub::replication::KvStateMachine>();
    } else if (state_machine_kind == "log") {
      state_machine = std::make_unique<bustub::replication::LogPrefixStateMachine>();
    } else {
      std::fprintf(stderr, "replicationd: unknown --state-machine: %s\n", state_machine_kind.c_str());
      return 2;
    }
    server.SetStateMachine(state_machine.get());
    server.SetSnapshotStore(snapshot_store.get());
  }

  // 先挂持久化、再恢复、最后才 Start()：不能对外服务之后再补数据。
  // data_dir 优先：产品化形态是分段 WAL；--wal 保留给单文件/测试场景。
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
  }
  if (!snapshot_path.empty()) {
    // v1 单文件快照：必须在 RecoverFromWal 之前挂上，否则恢复时看不到它。
    snapshot_file = std::make_unique<bustub::replication::SnapshotFile>(snapshot_path);
    server.SetSnapshotFile(snapshot_file.get());
  }

  if (wal_storage != nullptr) {
    server.SetWalStorage(wal_storage.get());
    if (!server.RecoverFromWal(&error)) {
      std::fprintf(stderr, "replicationd: recover failed: %s\n", error.c_str());
      return 1;
    }
  }
  if (!hard_state_path.empty()) {
    hard_state = std::make_unique<bustub::replication::HardState>(hard_state_path);
    if (!hard_state->Load(&error)) {
      std::fprintf(stderr, "replicationd: %s\n", error.c_str());
      return 1;
    }
    server.SetHardState(hard_state.get());
    if (!server.LoadHardState(&error)) {
      std::fprintf(stderr, "replicationd: load hard state failed: %s\n", error.c_str());
      return 1;
    }
  }

  if (!cluster_ports.empty()) {
    server.SetClusterPorts(cluster_ports);
    server.SetTransport(&transport);
  }
  if (config.election_timeout_ms > 0) {
    server.SetElectionTimeoutMs(config.election_timeout_ms);
  }
  if (config.heartbeat_ms > 0) {
    server.SetHeartbeatMs(config.heartbeat_ms);
  }

  if (!server.Start()) {
    std::fprintf(stderr, "replicationd: replica %d failed to bind 127.0.0.1:%d\n", id, port);
    return 1;
  }
  if (!cluster_ports.empty()) {
    server.StartRaft();  // 对称模式：每个进程自己选举、自己心跳
  }

  server.SetMetrics(&metrics);  // peers 已经就绪，per-peer 指标才注册得全

  if (metrics_port > 0) {
    http_server = std::make_unique<bustub::replication::HttpServer>(metrics_port);
    http_server->SetBindAddress(metrics_bind);
    http_server->Route("/metrics", [&metrics]() { return bustub::replication::HttpResponse{200, metrics.Render()}; });
    http_server->Route("/healthz", []() { return bustub::replication::HttpResponse{200, "ok\n"}; });
    http_server->Route("/readyz", [&server]() {
      const bool ready = server.LeaderId() >= 0;
      return bustub::replication::HttpResponse{ready ? 200 : 503, ready ? "ready\n" : "no leader\n"};
    });
    std::string http_error;
    if (!http_server->Start(&http_error)) {
      std::fprintf(stderr, "replicationd: %s\n", http_error.c_str());
      return 1;
    }
    bustub::replication::Logger::Event(bustub::replication::LogLevel::kInfo, "metrics_listening",
                                       {{"port", std::to_string(metrics_port)}});
  }
  if (snapshot_interval_ms > 0 && snapshot_dir.empty()) {
    std::fprintf(stderr, "replicationd: --snapshot-interval-ms requires --snapshot-dir\n");
    return 2;
  }
  bustub::replication::Logger::Event(
      bustub::replication::LogLevel::kInfo, "listening",
      {{"port", std::to_string(port)},
       {"log", std::to_string(server.LogSize())},
       {"term", std::to_string(server.Term())},
       {"mode", cluster_ports.empty() ? "single" : "symmetric"},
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
    snapshot_thread = std::thread([&snapshot_stop, snapshot_interval_ms, &server]() {
      while (!snapshot_stop.load()) {
        for (int slept = 0; slept < snapshot_interval_ms && !snapshot_stop.load(); slept += 50) {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (snapshot_stop.load()) {
          break;
        }
        const int index = server.TakeSnapshot();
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

  // 统一停机路径：停快照线程 → 停 Raft/监听 → 排空并停组提交 → 退出 0。
  // 顺序很重要：先停掉会写日志的线程，再等 writer 排空，已 ACK 的记录一定已经落盘。
  const auto shutdown = [&](const char *reason) {
    bustub::replication::Logger::Event(bustub::replication::LogLevel::kInfo, "shutdown_begin",
                                       {{"reason", reason},
                                        {"log", std::to_string(server.LogSize())},
                                        {"commit", std::to_string(server.CommitIndex())}});
    stop_snapshot();
    server.Shutdown();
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
    const int log_size = server.LogSize();
    const int commit_index = server.CommitIndex();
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
