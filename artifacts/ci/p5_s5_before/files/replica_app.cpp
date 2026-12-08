//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_app.cpp
//
// Identification: src/bustub_replica/replica_app.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "bustub_replica/replica_app.h"

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <utility>

#include "bustub_replica/sql_command.h"
#include "bustub_replica/sql_state_machine.h"
#include "replication/http_server.h"
#include "replication/log.h"
#include "replication/metrics.h"
#include "replication/raft_types.h"
#include "replication/tcp_transport.h"

namespace bustub::replica {

namespace {

/** 去掉首尾空白（与 main.cpp 的 Trim 逐字等价；交互模式用）。 */
auto Trim(std::string text) -> std::string {
  const auto begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return {};
  }
  const auto end = text.find_last_not_of(" \t\r\n");
  return text.substr(begin, end - begin + 1);
}

/** 打印一条执行结果 + output（与 main.cpp 的 run_read/run_write 输出格式逐字一致）。 */
void PrintExecutionResult(const SqlExecutionResult &result) {
  std::cout << (result.ok ? "OK" : "ERROR") << "\n";
  if (!result.output.empty()) {
    std::cout << result.output;
    if (result.output.back() != '\n') {
      std::cout << "\n";
    }
  }
}

}  // namespace

auto ReplicaAppStateName(ReplicaAppState state) -> const char * {
  switch (state) {
    case ReplicaAppState::kNew:
      return "NEW";
    case ReplicaAppState::kBuilding:
      return "BUILDING";
    case ReplicaAppState::kReady:
      return "READY";
    case ReplicaAppState::kStarting:
      return "STARTING";
    case ReplicaAppState::kRunning:
      return "RUNNING";
    case ReplicaAppState::kStopping:
      return "STOPPING";
    case ReplicaAppState::kStopped:
      return "STOPPED";
    case ReplicaAppState::kFailed:
      return "FAILED";
  }
  return "UNKNOWN";
}

// ────────────────────────────────────────────────────────────────────────────
// 构造 / 析构 / 状态迁移
// ────────────────────────────────────────────────────────────────────────────

ReplicaApp::ReplicaApp(replication::ReplicaConfig config, ReplicaAppDependencies dependencies,
                       std::unique_ptr<replication::ReplicaServer> server,
                       std::unique_ptr<replication::MetricsRegistry> owned_metrics)
    : config_(std::move(config)),
      deps_(std::move(dependencies)),
      owned_metrics_(std::move(owned_metrics)),
      server_(std::move(server)) {
  // 外部 registry（Build 内已 SetMetrics）vs App 自有 registry（Start 第 4 步 SetMetrics）。
  const bool external_metrics_registered = deps_.metrics != nullptr;
  if (owned_metrics_ == nullptr && deps_.metrics == nullptr) {
    // 防御：Builder 一定会在两条路径之一提供 registry；这里兜底保证 Metrics() 恒非空。
    owned_metrics_ = std::make_unique<replication::MetricsRegistry>();
  }
  if (deps_.metrics == nullptr) {
    deps_.metrics = owned_metrics_.get();
  }
  metrics_registered_.store(external_metrics_registered, std::memory_order_relaxed);
}

void ReplicaApp::MarkReady() { state_.store(ReplicaAppState::kReady, std::memory_order_release); }

ReplicaApp::~ReplicaApp() {
  // 析构自动 Shutdown（doc22 §5.3）：Stop() 幂等，覆盖 "Start 后未 Stop 直接析构" 的路径。
  Stop();
  // 兜底：kNew/kBuilding 等从未交给调用方的对象、或 Stop 中途异常时的残留资源。
  StopTxnMonitor();
  if (server_ != nullptr) {
    server_->Shutdown();
    server_.reset();
  }
}

// ────────────────────────────────────────────────────────────────────────────
// Start（doc22 §5.2 五步：server.Start → StartRaft → HTTP → SetMetrics → txn monitor）
// ────────────────────────────────────────────────────────────────────────────

auto ReplicaApp::Start(std::string *error) -> bool {
  std::string local_error;
  if (error == nullptr) {
    error = &local_error;
  }
  error->clear();

  std::lock_guard<std::mutex> guard(lifecycle_latch_);
  const auto current = State();
  if (current != ReplicaAppState::kReady) {
    *error = std::string("replica app Start() rejected: state=") + ReplicaAppStateName(current) +
             " (one-shot lifecycle: Start() requires READY and can succeed only once)";
    return false;
  }
  if (server_ == nullptr) {
    state_.store(ReplicaAppState::kFailed, std::memory_order_release);
    *error = "replica app Start() rejected: no server (incomplete build)";
    return false;
  }

  state_.store(ReplicaAppState::kStarting, std::memory_order_release);
  try {
    // S1：bind/listen/accept 线程；失败 → 回滚（WalWriter 由 Shutdown 停）→ kFailed。
    if (!server_->Start()) {
      RollbackStart();
      state_.store(ReplicaAppState::kFailed, std::memory_order_release);
      *error = "replica app: cannot bind port " + std::to_string(config_.port);
      return false;
    }
    // S2：Raft 定时器线程（void，无失败路径；停机由 Shutdown 兜住）。
    server_->StartRaft();
    // S3：HTTP 服务；失败 → HTTP 未起，回滚 server（逆序：HTTP → server）。
    if (deps_.http != nullptr) {
      std::string http_error;
      if (!deps_.http->Start(&http_error)) {
        RollbackStart();
        state_.store(ReplicaAppState::kFailed, std::memory_order_release);
        *error = "replica app: cannot start http server: " + http_error;
        return false;
      }
      http_started_.store(true, std::memory_order_release);
    }
    // S4：SetMetrics 只调用一次（外部 registry 在 Build 已注册；自有 registry 在此时注册）。
    if (!metrics_registered_.load(std::memory_order_acquire) && deps_.metrics != nullptr) {
      server_->SetMetrics(deps_.metrics);
      metrics_registered_.store(true, std::memory_order_release);
    }
    // S5：SQL 模式的 txn monitor（100ms 轮询，切主 abort 旧事务）。
    if (config_.state_machine == "sql" && deps_.sql_state_machine != nullptr) {
      if (!StartTxnMonitor(error)) {
        RollbackStart();
        state_.store(ReplicaAppState::kFailed, std::memory_order_release);
        return false;
      }
    }
  } catch (const std::exception &exception) {
    RollbackStart();
    state_.store(ReplicaAppState::kFailed, std::memory_order_release);
    *error = std::string("replica app Start() failed: ") + exception.what();
    return false;
  } catch (...) {
    RollbackStart();
    state_.store(ReplicaAppState::kFailed, std::memory_order_release);
    *error = "replica app Start() failed: unknown exception";
    return false;
  }

  state_.store(ReplicaAppState::kRunning, std::memory_order_release);
  return true;
}

auto ReplicaApp::StartTxnMonitor(std::string *error) -> bool {
  txn_monitor_stop_.store(false, std::memory_order_release);
  try {
    txn_monitor_ = std::thread([this] { RunTxnMonitor(); });
  } catch (const std::exception &exception) {
    if (error != nullptr) {
      *error = std::string("replica app: cannot start txn monitor thread: ") + exception.what();
    }
    return false;
  }
  return true;
}

void ReplicaApp::StopTxnMonitor() {
  txn_monitor_stop_.store(true, std::memory_order_release);
  if (txn_monitor_.joinable()) {
    txn_monitor_.join();
  }
}

void ReplicaApp::RollbackStart() noexcept {
  // 逆序关闭已启动的部分：txn monitor → HTTP → server（doc22 §5.6）。
  try {
    StopTxnMonitor();
    if (http_started_.exchange(false, std::memory_order_acq_rel) && deps_.http != nullptr) {
      deps_.http->Stop();
    }
    if (server_ != nullptr) {
      server_->Shutdown();
    }
  } catch (...) {  // noexcept：回滚路径绝不能让异常逃逸
  }
}

// ────────────────────────────────────────────────────────────────────────────
// Stop（doc22 §5.3：txn monitor → HTTP → server.Shutdown → server.reset）
// ────────────────────────────────────────────────────────────────────────────

void ReplicaApp::Stop() {
  // 并发/重入安全：lifecycle_latch_ 串行化 Start/Stop；第二个 Stop 看到 kStopped 直接返回。
  std::lock_guard<std::mutex> guard(lifecycle_latch_);
  if (State() == ReplicaAppState::kStopped) {
    return;
  }
  state_.store(ReplicaAppState::kStopping, std::memory_order_release);
  // T2：txn monitor 必须先于 server 停（它会调用 server->Propose/GetRole）。
  StopTxnMonitor();
  // T3：HTTP 必须先于 server 停（C15-9：registry 生命周期包住 server）。
  if (http_started_.exchange(false, std::memory_order_acq_rel) && deps_.http != nullptr) {
    deps_.http->Stop();
  }
  // T4/T5：Shutdown 停 Raft/accept/worker/WalWriter；随后释放 Server（依赖对象仍存活）。
  if (server_ != nullptr) {
    server_->Shutdown();
    server_.reset();
  }
  // T6：终态；不可重启。
  state_.store(ReplicaAppState::kStopped, std::memory_order_release);
}

void ReplicaApp::Shutdown() { Stop(); }

// ────────────────────────────────────────────────────────────────────────────
// txn monitor（从 tools/bustub-replica/main.cpp 的 txn_monitor 线程迁移）
// ────────────────────────────────────────────────────────────────────────────

void ReplicaApp::RunTxnMonitor() {
  bool was_leader = false;
  while (!txn_monitor_stop_.load(std::memory_order_acquire)) {
    const bool leader = server_ != nullptr && server_->GetRole() == replication::Role::LEADER;
    if (leader && !was_leader && deps_.sql_state_machine != nullptr) {
      const auto ids = deps_.sql_state_machine->ActiveTxnIds();
      for (const auto &txn_id : ids) {
        SqlCommand abort_command;
        abort_command.origin_node = config_.node_id;
        abort_command.request_id =
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        abort_command.txn_op = SqlTxnOp::kAbort;
        abort_command.txn_id = txn_id;
        const auto payload = abort_command.Encode();
        if (!payload.empty()) {
          (void)server_->Propose(payload, INVALID_LSN);
          replication::Logger::Event(replication::LogLevel::kWarn, "sql_txn_abort_on_promotion",
                                     {{"node", std::to_string(config_.node_id)}, {"txn", txn_id}});
        }
      }
    }
    was_leader = leader;
    // 100ms 轮询（与 main 一致），分片睡眠让 Stop 最多等 ~10ms。
    for (int slice = 0; slice < 10 && !txn_monitor_stop_.load(std::memory_order_acquire); slice++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
}

// ────────────────────────────────────────────────────────────────────────────
// Run（doc22 §5.7：one-shot / interactive / serve，从 main.cpp A16 迁移）
// ────────────────────────────────────────────────────────────────────────────

auto ReplicaApp::WaitForLeader(int wait_ms) const -> bool {
  const auto timeout = std::max(0, wait_ms);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
  while (std::chrono::steady_clock::now() < deadline) {
    if (server_ != nullptr && server_->GetRole() == replication::Role::LEADER) {
      return true;
    }
    if (State() != ReplicaAppState::kRunning) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return server_ != nullptr && server_->GetRole() == replication::Role::LEADER;
}

auto ReplicaApp::RunRead(const std::string &statement) -> int {
  const auto result = deps_.sql_state_machine->ExecuteLocalSql(statement);
  PrintExecutionResult(result);
  return result.ok ? 0 : 1;
}

auto ReplicaApp::RunWrite(const std::string &statement, std::uint64_t *next_request_id, bool is_leader) -> int {
  if (!is_leader) {
    std::cout << "NOT_LEADER leader=" << server_->LeaderId() << "\n";
    return 2;
  }
  SqlCommand command;
  command.origin_node = config_.node_id;
  command.request_id = (*next_request_id)++;
  command.sql = statement;
  const auto payload = command.Encode();
  if (payload.empty()) {
    std::cerr << "SQL_ENCODE_FAIL\n";
    return 1;
  }
  const auto reply = server_->Propose(payload, INVALID_LSN);
  if (!reply.success) {
    std::cout << "NOT_LEADER leader=" << reply.leader_id << " term=" << reply.term << "\n";
    return 2;
  }
  const auto result = deps_.sql_state_machine->ExecuteLeaderSql(command);
  PrintExecutionResult(result);
  return result.ok ? 0 : 1;
}

auto ReplicaApp::RunStatement(const std::string &statement, std::uint64_t *next_request_id, bool is_leader) -> int {
  if (IsReadOnlySql(statement)) {
    return RunRead(statement);
  }
  return RunWrite(statement, next_request_id, is_leader);
}

auto ReplicaApp::Run(ReplicaRunOptions options) -> int {
  if (!Running()) {
    std::cerr << "replica app: Run() requires RUNNING state (current=" << StateName() << ")\n";
    return 2;
  }
  if (config_.state_machine != "sql" || deps_.sql_state_machine == nullptr) {
    std::cerr << "run modes require sql state machine\n";
    return 2;
  }

  const bool is_leader = WaitForLeader(options.wait_ms);
  if (is_leader) {
    std::cout << "LEADER id=" << config_.node_id << " port=" << config_.port << "\n" << std::flush;
  } else {
    std::cout << "FOLLOWER id=" << config_.node_id << " leader=" << server_->LeaderId() << "\n" << std::flush;
  }

  std::uint64_t next_request_id = 1;
  int exit_code = 0;
  if (!options.sql.empty()) {
    exit_code = RunStatement(options.sql, &next_request_id, is_leader);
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
      exit_code = RunStatement(statement, &next_request_id, is_leader);
    }
  }

  // serve：stdin 结束后阻塞；Phase 5 不新增信号处理（main 现状是 while(true)）。
  // 这里改为"运行态轮询"：外部 Stop() 后返回，语义上仍只有外部停机才能结束 serve。
  if (options.serve && options.sql.empty() && !options.interactive) {
    while (Running()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
  return exit_code;
}

}  // namespace bustub::replica
