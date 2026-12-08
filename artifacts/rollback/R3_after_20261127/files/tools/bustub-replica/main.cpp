//===----------------------------------------------------------------------===//
//                         BusTub SQL replication replica
//
// Phase 1–4 MVP:
//   - 每个进程 = 一个 Raft 副本 + 一个 BusTub 实例
//   - leader 接收 SQL；写命令先进 Raft，多数派 commit 后才执行并返回
//   - follower 在 state machine 里按序执行同一条 SQL
//   - 快照 = 已执行 SQL 命令日志（Phase 4 MVP；后续换整库 checkpoint）
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <vector>

#include "bustub_replica/sql_command.h"
#include "bustub_replica/sql_replica_service.h"
#include "bustub_replica/sql_state_machine.h"
#include "common/bustub_instance.h"
#include "common/config.h"
#include "replication/hard_state.h"
#include "replication/http_server.h"
#include "replication/log.h"
#include "replication/metrics.h"
#include "replication/snapshot_store.h"
#include "replication/faulty_raft_transport.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"

namespace {

auto CurrentProcessId() -> int {
#ifdef _WIN32
  return _getpid();
#else
  return static_cast<int>(getpid());
#endif
}

struct Options {
  int id{0};
  int port{0};
  std::vector<int> ports;
  std::string db_path;
  std::string raft_dir;
  std::string snapshot_dir;
  std::string hard_state_path;
  std::string sql;
  std::string auth_token;
  std::string pid_file;
  std::string archive_dir;
  int wait_ms{15000};
  int metrics_port{0};
  bool interactive{false};
  bool serve{false};
};

auto GetArg(int argc, char **argv, const std::string &name, std::string *value) -> bool {
  for (int i = 1; i + 1 < argc; i++) {
    if (argv[i] == name) {
      *value = argv[i + 1];
      return true;
    }
  }
  return false;
}

auto GetIntArg(int argc, char **argv, const std::string &name, int fallback) -> int {
  std::string value;
  if (!GetArg(argc, argv, name, &value)) {
    return fallback;
  }
  return std::atoi(value.c_str());
}

auto ParsePorts(const std::string &text) -> std::vector<int> {
  std::vector<int> ports;
  std::stringstream stream(text);
  std::string item;
  while (std::getline(stream, item, ',')) {
    if (!item.empty()) {
      ports.push_back(std::atoi(item.c_str()));
    }
  }
  return ports;
}

auto IsReadOnly(const std::string &sql) -> bool { return bustub::replica::IsReadOnlySql(sql); }

auto Trim(std::string text) -> std::string {
  const auto begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return {};
  }
  const auto end = text.find_last_not_of(" \t\r\n");
  return text.substr(begin, end - begin + 1);
}

}  // namespace

class ServerSqlConsensus final : public bustub::replica::SqlConsensusPort {
 public:
  explicit ServerSqlConsensus(bustub::replication::ReplicaServer *server) : server_(server) {}

  auto Propose(const std::string &payload, bustub::lsn_t lsn) -> bustub::replication::ProposeReply override {
    return server_->Propose(payload, lsn);
  }
  auto Query() -> bustub::replication::QueryReply override {
    bustub::replication::QueryRequest request;
    request.key = "";
    return server_->Query(request);
  }
  auto Term() -> int override { return server_->Term(); }
  auto LeaderId() -> int override { return server_->LeaderId(); }
  auto LastApplied() -> int override { return server_->LastApplied(); }
  auto IsLeader() -> bool override { return server_->GetRole() == bustub::replication::Role::LEADER; }

 private:
  bustub::replication::ReplicaServer *server_;
};

auto main(int argc, char **argv) -> int {
  Options options;
  options.id = GetIntArg(argc, argv, "--id", 0);
  options.port = GetIntArg(argc, argv, "--port", 0);
  options.wait_ms = GetIntArg(argc, argv, "--wait-ms", 15000);
  options.metrics_port = GetIntArg(argc, argv, "--metrics-port", 0);
  std::string peers;
  GetArg(argc, argv, "--peers", &peers);
  std::string db_path;
  GetArg(argc, argv, "--db", &db_path);
  std::string raft_dir;
  GetArg(argc, argv, "--raft-data", &raft_dir);
  std::string snapshot_dir;
  GetArg(argc, argv, "--snapshot-dir", &snapshot_dir);
  std::string hard_state_path;
  GetArg(argc, argv, "--hard-state", &hard_state_path);
  std::string sql;
  GetArg(argc, argv, "--sql", &sql);
  std::string auth_token;
  GetArg(argc, argv, "--auth-token", &auth_token);
  std::string pid_file;
  std::string archive_dir;
  GetArg(argc, argv, "--pid-file", &pid_file);
  GetArg(argc, argv, "--archive-dir", &archive_dir);
  for (int i = 1; i < argc; i++) {
    if (std::string{argv[i]} == "--interactive") {
      options.interactive = true;
    }
    if (std::string{argv[i]} == "--serve") {
      options.serve = true;
    }
  }

  if (options.port <= 0) {
    std::cerr << "bustub-replica: --port is required\n";
    return 2;
  }
  options.ports = ParsePorts(peers);
  if (options.ports.empty()) {
    options.ports = {options.port};
  }
  if (options.id < 0 || options.id >= static_cast<int>(options.ports.size())) {
    std::cerr << "bustub-replica: --id must be within --peers\n";
    return 2;
  }
  if (options.ports[options.id] == 0) {
    options.ports[options.id] = options.port;
  }

  const std::filesystem::path root = std::filesystem::current_path() / "artifacts" / "sql-replica" /
                                     ("node" + std::to_string(options.id));
  if (db_path.empty()) {
    db_path = (root / "bustub.db").string();
  }
  if (raft_dir.empty()) {
    raft_dir = (root / "raft").string();
  }
  if (snapshot_dir.empty()) {
    snapshot_dir = (root / "snap").string();
  }
  if (hard_state_path.empty()) {
    hard_state_path = (root / "hard_state.bin").string();
  }
  std::filesystem::create_directories(std::filesystem::path(db_path).parent_path());
  std::filesystem::create_directories(raft_dir);
  std::filesystem::create_directories(snapshot_dir);
  std::filesystem::create_directories(std::filesystem::path(hard_state_path).parent_path());

  bustub::replication::Logger::Configure(false, options.id, bustub::replication::LogLevel::kInfo);
  if (!pid_file.empty()) {
    std::ofstream pid_output(pid_file, std::ios::trunc);
    if (pid_output) {
      pid_output << CurrentProcessId() << "\n";
    }
  }

  bustub::replication::ReplicaServer server{options.id, options.port};
  auto state_machine = std::make_unique<bustub::replica::SqlCommandStateMachine>(db_path, options.id);
  bustub::replication::MetricsRegistry metrics;
  ServerSqlConsensus consensus_port{&server};
  bustub::replica::SqlReplicaService sql_service{state_machine.get(), &consensus_port, {options.id}};
  sql_service.RegisterMetrics(&metrics, options.id);
  metrics.RegisterGauge("sql_fenced", "node=\"" + std::to_string(options.id) + "\"",
                        [&] { return state_machine->Fenced() ? 1.0 : 0.0; });
  metrics.RegisterGauge("sql_apply_lag", "node=\"" + std::to_string(options.id) + "\"",
                        [&] { return static_cast<double>(std::max(0, server.CommitIndex() - server.LastApplied())); });
  std::unique_ptr<bustub::replication::HttpServer> http_server;
  // T05/B6（doc13 R-TH-07）：`server` 声明在 state_machine/metrics/transport/wal_log/
  // snapshot_store/hard_state 之前，按逆序析构时这些依赖对象会先于 server 销毁。
  // 启动失败若直接 return，server 的 raft/worker/WalWriter 线程可能还在使用已析构的
  // WalLog/HardState/SnapshotStore → 析构期 UAF。因此 server 构造之后的早退统一走这里：
  // 显式 Shutdown（幂等：StopRaft → Stop → WalWriter::Stop）先把线程收干净，再让局部
  // 对象析构；正常路径末尾同样先停 txn_monitor/HTTP 再 Shutdown。
  auto shutdown_and_fail = [&]() -> int {
    if (http_server != nullptr) {
      http_server->Stop();  // C15-9：HTTP 必须先于 server 停
    }
    server.Shutdown();
    return 1;
  };
  bustub::replication::TcpTransport transport{options.ports};
  bustub::replication::FaultyRaftTransport faulty_transport{&transport, static_cast<int>(options.ports.size())};
  if (!auth_token.empty()) {
    transport.SetAuthToken(auth_token);
  }
  if (!auth_token.empty()) {
    server.SetAuthToken(auth_token);
  }
  server.SetStateMachine(state_machine.get());
  server.SetSqlHandler([&](const bustub::replication::SqlRequest &request) -> bustub::replication::SqlReply {
    return sql_service.Handle(request);
  });

  bustub::replication::WalLog wal_log{raft_dir};
  if (!archive_dir.empty()) {
    wal_log.SetArchiveDir(archive_dir);
  }
  std::string error;
  if (!wal_log.Open(&error)) {
    std::cerr << "bustub-replica: open raft wal: " << error << "\n";
    return shutdown_and_fail();
  }
  bustub::replication::SnapshotStore snapshot_store{snapshot_dir};
  snapshot_store.CleanupBroken();
  server.SetSnapshotStore(&snapshot_store);
  server.SetWalStorage(&wal_log);

  if (!server.RecoverFromWal(&error)) {
    std::cerr << "bustub-replica: recover: " << error << "\n";
    return shutdown_and_fail();
  }

  bustub::replication::HardState hard_state{hard_state_path};
  if (!hard_state.Load(&error)) {
    std::cerr << "bustub-replica: hard state: " << error << "\n";
    return shutdown_and_fail();
  }
  server.SetHardState(&hard_state);
  if (!server.LoadHardState(&error)) {
    std::cerr << "bustub-replica: load hard state: " << error << "\n";
    return shutdown_and_fail();
  }

  server.SetClusterPorts(options.ports);
  server.SetTransport(&faulty_transport);
  if (!server.Start()) {
    std::cerr << "bustub-replica: cannot bind port " << options.port << "\n";
    return shutdown_and_fail();
  }
  server.StartRaft();
  if (options.metrics_port > 0) {
    http_server = std::make_unique<bustub::replication::HttpServer>(options.metrics_port);
    http_server->Route("/metrics", [&] { return bustub::replication::HttpResponse{200, metrics.Render()}; });
    http_server->Route("/healthz", [&] { return bustub::replication::HttpResponse{200, "ok\n"}; });
    http_server->Route("/readyz", [&] {
      if (state_machine->Fenced()) {
        return bustub::replication::HttpResponse{503, "fenced\n"};
      }
      return bustub::replication::HttpResponse{200, "ready\n"};
    });
    std::string http_error;
    if (!http_server->Start(&http_error)) {
      std::cerr << "bustub-replica: metrics: " << http_error << "\n";
      return shutdown_and_fail();
    }
  }
  server.SetMetrics(&metrics);

  std::atomic<bool> txn_monitor_stop{false};
  std::thread txn_monitor([&] {
    bool was_leader = false;
    while (!txn_monitor_stop.load()) {
      const bool leader = server.GetRole() == bustub::replication::Role::LEADER;
      if (leader && !was_leader) {
        const auto ids = state_machine->ActiveTxnIds();
        for (const auto &txn_id : ids) {
          bustub::replica::SqlCommand abort_command;
          abort_command.origin_node = options.id;
          abort_command.request_id = static_cast<std::uint64_t>(
              std::chrono::steady_clock::now().time_since_epoch().count());
          abort_command.txn_op = bustub::replica::SqlTxnOp::kAbort;
          abort_command.txn_id = txn_id;
          const auto payload = abort_command.Encode();
          if (!payload.empty()) {
            (void)server.Propose(payload, bustub::INVALID_LSN);
            bustub::replication::Logger::Event(bustub::replication::LogLevel::kWarn,
                                               "sql_txn_abort_on_promotion",
                                               {{"node", std::to_string(options.id)}, {"txn", txn_id}});
          }
        }
      }
      was_leader = leader;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });

  auto wait_leader = [&]() -> bool {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(options.wait_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (server.GetRole() == bustub::replication::Role::LEADER) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
  };

  const bool is_leader = wait_leader();
  if (is_leader) {
    std::cout << "LEADER id=" << options.id << " port=" << options.port << "\n" << std::flush;
  } else {
    std::cout << "FOLLOWER id=" << options.id << " leader=" << server.LeaderId() << "\n" << std::flush;
  }

  std::uint64_t next_request_id = 1;
  auto run_write = [&](const std::string &statement) -> int {
    if (!is_leader) {
      std::cout << "NOT_LEADER leader=" << server.LeaderId() << "\n";
      return 2;
    }
    bustub::replica::SqlCommand command;
    command.origin_node = options.id;
    command.request_id = next_request_id++;
    command.sql = statement;
    const auto payload = command.Encode();
    if (payload.empty()) {
      std::cerr << "SQL_ENCODE_FAIL\n";
      return 1;
    }
    const auto reply = server.Propose(payload, bustub::INVALID_LSN);
    if (!reply.success) {
      std::cout << "NOT_LEADER leader=" << reply.leader_id << " term=" << reply.term << "\n";
      return 2;
    }
    const auto result = state_machine->ExecuteLeaderSql(command);
    std::cout << (result.ok ? "OK" : "ERROR") << "\n";
    if (!result.output.empty()) {
      std::cout << result.output;
      if (result.output.back() != '\n') {
        std::cout << "\n";
      }
    }
    return result.ok ? 0 : 1;
  };

  auto run_read = [&](const std::string &statement) -> int {
    const auto result = state_machine->ExecuteLocalSql(statement);
    std::cout << (result.ok ? "OK" : "ERROR") << "\n";
    if (!result.output.empty()) {
      std::cout << result.output;
      if (result.output.back() != '\n') {
        std::cout << "\n";
      }
    }
    return result.ok ? 0 : 1;
  };

  auto run_statement = [&](const std::string &statement) -> int {
    if (IsReadOnly(statement)) {
      return run_read(statement);
    }
    return run_write(statement);
  };

  int exit_code = 0;
  if (!sql.empty()) {
    exit_code = run_statement(sql);
  } else {
    std::string line;
    while (std::getline(std::cin, line)) {
      const auto statement = Trim(line);
      if (statement == "\\q" || statement == "quit" || statement == "exit") {
        break;
      }
      if (statement.empty()) {
        continue;
      }
      exit_code = run_statement(statement);
    }
  }

  if (options.serve && sql.empty() && !options.interactive) {
    while (true) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }

  txn_monitor_stop.store(true);
  if (txn_monitor.joinable()) {
    txn_monitor.join();
  }
  if (http_server != nullptr) {
    http_server->Stop();
  }
  server.Shutdown();
  return exit_code;
}
