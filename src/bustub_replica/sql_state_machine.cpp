//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL command state machine
//===----------------------------------------------------------------------===//
// SQL 命令状态机：Raft apply 侧的确定性回放（decode → request_id 去重 → 事务/执行 → 失败 FENCE）。
//
// CONTRACT: 同一 request_id 只执行一次；apply 顺序 = Raft 日志顺序，事务时间戳取 entry.index。
// CONTRACT: apply 失败不回滚 Raft（日志已提交），只置 FENCE 拒绝服务；FENCE 落盘、跨重启生效。
// 阅读：只读构造/FENCE/去重与事务/Apply 两段；Serialize 起约 500 行是快照序列化（含历史格式兼容）。
// 文档：docs/代码阅读地图.md（主链）、docs/整合/36_系统总体结构.md（分层）、docs/整合/34_崩溃矩阵与恢复语义.md（FENCE）。

#include "bustub_replica/sql_state_machine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

#include "bustub_replica/bus_tub_storage_engine.h"
#include "replication/log.h"
#include "replication/state_machine.h"

namespace bustub::replica {
namespace {

constexpr std::size_t kMaxCommandLogEntries = 1000000;
constexpr char kMagic[4] = {'S', 'Q', 'L', 'S'};

void PutU32(std::vector<char> *out, std::uint32_t value) { replication::detail::SmPutU32(out, value); }
void PutU64(std::vector<char> *out, std::uint64_t value) { replication::detail::SmPutU64(out, value); }
auto GetU32(const char *data, std::size_t size, std::size_t *offset, std::uint32_t *value) -> bool {
  return replication::detail::SmGetU32(data, size, offset, value);
}
auto GetU64(const char *data, std::size_t size, std::size_t *offset, std::uint64_t *value) -> bool {
  return replication::detail::SmGetU64(data, size, offset, value);
}

void PutString(std::vector<char> *out, const std::string &text) {
  PutU32(out, static_cast<std::uint32_t>(text.size()));
  out->insert(out->end(), text.begin(), text.end());
}

auto GetString(const char *data, std::size_t size, std::size_t *offset, std::string *text) -> bool {
  std::uint32_t length = 0;
  if (!GetU32(data, size, offset, &length) || *offset + length > size) {
    return false;
  }
  text->assign(data + *offset, length);
  *offset += length;
  return true;
}

auto FencePath(const std::string &db_path) -> std::filesystem::path {
  auto parent = std::filesystem::path(db_path).parent_path();
  if (parent.empty()) {
    parent = ".";
  }
  return parent / "FENCE";
}

auto QuoteSqlString(const std::string &value) -> std::string {
  std::string out = "'";
  for (char character : value) {
    if (character == '\'') {
      out += "''";
    } else {
      out += character;
    }
  }
  out += "'";
  return out;
}

}  // namespace

SqlCommandStateMachine::SqlCommandStateMachine(std::string db_path, int self_node)
    : db_path_(std::move(db_path)), self_node_(self_node) {
  storage_ = std::make_unique<BusTubStorageEngine>(db_path_);
  // WHY: FENCE 必须跨重启生效——已提交日志无法本地回滚，带病重启只会继续放大分叉。
  //       构造时先读 db 父目录的 FENCE 文件（与 WAL/快照同级），存在即保持 fenced。
  //       唯一清除路径是 Reset()（测试/旧 v1 快照重放）；FenceSurvivesRestartUntilReset 钉住该行为。
  const auto fence_path = FencePath(db_path_);
  if (std::filesystem::exists(fence_path)) {
    std::ifstream input(fence_path);
    std::string reason;
    std::getline(input, reason);
    fenced_ = true;
    fence_reason_ = reason.empty() ? "fence file present" : reason;
  }
}

auto SqlCommandStateMachine::ExecuteLocked(const std::string &sql) -> SqlExecutionResult {
  if (storage_ == nullptr) {
    return {false, "database is not initialized"};
  }
  return storage_->ExecuteLocal(sql);
}

// CONTRACT: 两个去重集合分工不同——seen_requests_ 只保证 commands_ 不重复追加（历史记录，
//           不进快照、不参与执行判定）；executed_requests_ 才是"已执行"权威集合（进 SQP5 快照）。
//           命令日志上限 kMaxCommandLogEntries 只防内存膨胀，超限只告警、不阻塞 apply。
void SqlCommandStateMachine::RecordCommandLocked(const SqlCommand &command) {
  if (commands_.size() >= kMaxCommandLogEntries) {
    replication::Logger::Event(replication::LogLevel::kWarn, "sql_command_log_too_large",
                               {{"node", std::to_string(self_node_)}});
    return;
  }
  if (seen_requests_.insert(command.request_id).second) {
    commands_.push_back(command);
  }
}

// CONTRACT: FENCE 是单向终态——置位后写 db 父目录的 FENCE 文件（含原因）并打日志，此后执行类
//           接口一律拒绝；进程内只有 Reset() 能清除（测试/旧 v1 快照重放），因此重启后仍 fenced。
// WHY: 执行失败意味着本副本状态可能与已提交日志分叉，不落盘就无法阻止带病重启继续对外服务。
void SqlCommandStateMachine::FenceLocked(const std::string &reason) {
  if (fenced_) {
    return;
  }
  fenced_ = true;
  fence_reason_ = reason;
  std::error_code error;
  std::ofstream output(FencePath(db_path_), std::ios::trunc);
  if (output) {
    output << reason << "\n";
  }
  replication::Logger::Event(replication::LogLevel::kError, "sql_fenced",
                             {{"node", std::to_string(self_node_)}, {"reason", reason}});
}

void SqlCommandStateMachine::Fence(const std::string &reason) {
  std::scoped_lock lock(mutex_);
  FenceLocked(reason);
}

auto SqlCommandStateMachine::Fenced() const -> bool {
  std::scoped_lock lock(mutex_);
  return fenced_;
}

auto SqlCommandStateMachine::FenceReason() const -> std::string {
  std::scoped_lock lock(mutex_);
  return fence_reason_;
}

auto SqlCommandStateMachine::CurrentTxnId() -> std::string {
  std::scoped_lock lock(mutex_);
  return storage_ == nullptr ? "" : storage_->CurrentTxnId();
}

void SqlCommandStateMachine::AbortOpenTxn() {
  std::scoped_lock lock(mutex_);
  AbortAllTxnsLocked();
  replication::Logger::Event(replication::LogLevel::kWarn, "sql_txn_abort_on_failover",
                             {{"node", std::to_string(self_node_)}});
}

auto SqlCommandStateMachine::BeginTxn(const std::string &txn_id) -> bool {
  std::scoped_lock lock(mutex_);
  return BeginTxnLocked(txn_id, 0);
}

auto SqlCommandStateMachine::HasTxn(const std::string &txn_id) const -> bool {
  std::scoped_lock lock(mutex_);
  return storage_ != nullptr && storage_->HasTxn(txn_id);
}

auto SqlCommandStateMachine::ExecuteTxnSql(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult {
  std::scoped_lock lock(mutex_);
  if (fenced_) {
    return {false, "node fenced: " + fence_reason_};
  }
  return ExecuteTxnSqlLocked(txn_id, sql);
}

auto SqlCommandStateMachine::TxnCompleted(const std::string &txn_id) const -> bool {
  std::scoped_lock lock(mutex_);
  return completed_txns_.find(txn_id) != completed_txns_.end();
}

auto SqlCommandStateMachine::AbortTxn(const std::string &txn_id) -> bool {
  std::scoped_lock lock(mutex_);
  return AbortTxnLocked(txn_id).ok;
}

auto SqlCommandStateMachine::ResultForRequest(std::uint64_t request_id, SqlExecutionResult *result) const -> bool {
  std::scoped_lock lock(mutex_);
  const auto it = results_.find(request_id);
  if (it == results_.end()) {
    return false;
  }
  result->ok = true;
  result->output = it->second;
  return true;
}

auto SqlCommandStateMachine::ActiveTxnIds() const -> std::vector<std::string> {
  std::scoped_lock lock(mutex_);
  return storage_ == nullptr ? std::vector<std::string>{} : storage_->ActiveTxnIds();
}

auto SqlCommandStateMachine::TxnStatus(const std::string &txn_id) const -> int {
  std::scoped_lock lock(mutex_);
  if (storage_ != nullptr && storage_->HasTxn(txn_id)) {
    return 1;
  }
  const auto it = completed_txns_.find(txn_id);
  if (it != completed_txns_.end()) {
    return it->second ? 2 : 3;
  }
  return 0;
}

auto SqlCommandStateMachine::BeginSession(const std::string &client_id, const std::string &txn_id) -> bool {
  std::scoped_lock lock(mutex_);
  return BeginSessionLocked(client_id, txn_id);
}

auto SqlCommandStateMachine::BeginSessionLocked(const std::string &client_id, const std::string &txn_id) -> bool {
  if (client_id.empty() || txn_id.empty()) {
    return false;
  }
  const auto it = sessions_.find(client_id);
  if (it != sessions_.end() && it->second != txn_id) {
    return false;
  }
  sessions_[client_id] = txn_id;
  return true;
}

auto SqlCommandStateMachine::SessionTxn(const std::string &client_id) const -> std::string {
  std::scoped_lock lock(mutex_);
  const auto it = sessions_.find(client_id);
  return it == sessions_.end() ? "" : it->second;
}

auto SqlCommandStateMachine::EndSessionForTxn(const std::string &txn_id) -> void {
  std::scoped_lock lock(mutex_);
  EndSessionForTxnLocked(txn_id);
}

void SqlCommandStateMachine::EndSessionForTxnLocked(const std::string &txn_id) {
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (it->second == txn_id) {
      it = sessions_.erase(it);
    } else {
      ++it;
    }
  }
}

auto SqlCommandStateMachine::BeginTxnLocked(const std::string &txn_id, timestamp_t read_ts) -> bool {
  return storage_ != nullptr && storage_->BeginTxn(txn_id, read_ts);
}

auto SqlCommandStateMachine::ExecuteTxnSqlLocked(const std::string &txn_id, const std::string &sql)
    -> SqlExecutionResult {
  if (storage_ == nullptr) {
    return {false, "database is not initialized"};
  }
  return storage_->ExecuteInTxn(txn_id, sql);
}

// CONTRACT: completed_txns_ 缓存事务终态：COMMIT/ABORT 被重放、或客户端换新 request_id 重试时，
//           直接返回首次结果，不能二次提交/回滚（事务已从 storage_ 移除，再提交会失败并触发 FENCE）。
//           终态随 SQP5 快照保存，重启/换主恢复后仍幂等——见 CommitRetryAfterCompletedIsIdempotent。
auto SqlCommandStateMachine::CommitTxnLocked(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecutionResult {
  const auto completed = completed_txns_.find(txn_id);
  if (completed != completed_txns_.end()) {
    return completed->second ? SqlExecutionResult{true, "committed"} : SqlExecutionResult{false, "transaction aborted"};
  }
  if (storage_ == nullptr) {
    return {false, "database is not initialized"};
  }
  const auto result = storage_->CommitTxn(txn_id, commit_ts);
  completed_txns_[txn_id] = result.ok;
  return result;
}

auto SqlCommandStateMachine::AbortTxnLocked(const std::string &txn_id) -> SqlExecutionResult {
  const auto completed = completed_txns_.find(txn_id);
  if (completed != completed_txns_.end()) {
    return completed->second ? SqlExecutionResult{false, "transaction already committed"}
                             : SqlExecutionResult{true, "aborted"};
  }
  if (storage_ == nullptr) {
    return {true, "aborted"};
  }
  const auto result = storage_->AbortTxn(txn_id);
  completed_txns_[txn_id] = false;
  return result;
}

void SqlCommandStateMachine::AbortAllTxnsLocked() {
  if (storage_ != nullptr) {
    storage_->AbortAllTxns();
  }
}

auto SqlCommandStateMachine::Query(const std::string &key, std::string *value) -> bool {
  (void)key;
  if (value != nullptr) {
    value->clear();
  }
  return !fenced_;
}

auto SqlCommandStateMachine::ExecuteLocalSql(const std::string &sql) -> SqlExecutionResult {
  std::scoped_lock lock(mutex_);
  if (fenced_) {
    return SqlExecutionResult{false, "node fenced: " + fence_reason_};
  }
  return ExecuteLocked(sql);
}

auto SqlCommandStateMachine::ExecuteLeaderSql(const SqlCommand &command) -> SqlExecutionResult {
  std::scoped_lock lock(mutex_);
  if (fenced_) {
    return SqlExecutionResult{false, "node fenced: " + fence_reason_};
  }
  RecordCommandLocked(command);
  // CONTRACT: 生产调用点都在 Propose 成功之后；Propose 返回 success 前已由 ApplyCommitted 应用过本条
  //           （W4），因此这里通常命中 executed_requests_、返回缓存输出——真正执行发生在 Apply。
  //           只有单元测试直接调用本函数时，这里才是首次执行（LeaderDuplicateRequestUsesExecutedCache）。
  if (executed_requests_.find(command.request_id) != executed_requests_.end()) {
    // 重试/切主后：请求已执行过，返回成功（原始输出可能不在内存里，返回空输出）。
    const auto cached = results_.find(command.request_id);
    return SqlExecutionResult{true, cached == results_.end() ? "" : cached->second};
  }
  SqlExecutionResult result{true, ""};
  if (command.txn_op == SqlTxnOp::kBegin) {
    result.ok = BeginTxnLocked(command.txn_id, 0);
    result.output = result.ok ? "txn started" : "begin txn failed";
  } else if (command.txn_op == SqlTxnOp::kCommit) {
    result = CommitTxnLocked(command.txn_id, 0);
  } else if (command.txn_op == SqlTxnOp::kAbort) {
    result = AbortTxnLocked(command.txn_id);
  } else if (!command.txn_id.empty()) {
    result = ExecuteTxnSqlLocked(command.txn_id, command.sql);
  } else {
    result = ExecuteLocked(command.sql);
  }
  if (!result.ok) {
    FenceLocked("leader execute failed after commit: " + result.output);
    return result;
  }
  executed_requests_.insert(command.request_id);
  results_[command.request_id] = result.output;
  return result;
}

// CONTRACT: apply 顺序 = Raft 日志顺序；事务时间戳取 entry.index（read_ts/commit_ts），让各副本
//           从同一条日志得到同一 MVCC 时间戳，而不是各自的本地时钟——这是确定性重放的前提。
//           幂等：executed_requests_ 命中即跳过；失败（decode/执行）不回滚已提交日志，只 FENCE。
void SqlCommandStateMachine::Apply(const replication::WalEntry &entry) {
  if (entry.payload.empty()) {
    return;  // leader no-op
  }
  auto command = SqlCommand::Decode(entry.payload);
  if (!command.has_value()) {
    std::scoped_lock lock(mutex_);
    FenceLocked("sql command decode failed");
    return;
  }
  std::scoped_lock lock(mutex_);
  if (command->kind == SqlCommandKind::kFence) {
    FenceLocked(command->sql.empty() ? "fence entry" : command->sql);
    return;
  }
  if (fenced_) {
    return;
  }
  RecordCommandLocked(command.value());
  if (executed_requests_.find(command->request_id) != executed_requests_.end()) {
    return;  // 幂等：leader handler / 快照 / 重放已执行过
  }
  SqlExecutionResult result{true, ""};
  if (command->txn_op == SqlTxnOp::kBegin) {
    result.ok = BeginTxnLocked(command->txn_id, static_cast<timestamp_t>(entry.index));
    if (result.ok && !command->client_id.empty()) {
      result.ok = BeginSessionLocked(command->client_id, command->txn_id);
    }
    result.output = result.ok ? "txn started" : "begin txn failed";
  } else if (command->txn_op == SqlTxnOp::kCommit) {
    result = CommitTxnLocked(command->txn_id, static_cast<timestamp_t>(entry.index));
    if (result.ok) {
      EndSessionForTxnLocked(command->txn_id);
    }
  } else if (command->txn_op == SqlTxnOp::kAbort) {
    result = AbortTxnLocked(command->txn_id);
    if (result.ok) {
      EndSessionForTxnLocked(command->txn_id);
    }
  } else if (!command->txn_id.empty()) {
    result = ExecuteTxnSqlLocked(command->txn_id, command->sql);
  } else {
    result = ExecuteLocked(command->sql);
  }
  // WHY: 这条日志已提交、无法本地撤回；其它副本会按同一日志继续执行，本节点若"跳过继续"就会在
  //       后续读里返回不一致状态。FENCE 让分叉显式暴露（/readyz 503 + 重启仍拒绝），而不是静默扩散。
  if (!result.ok) {
    FenceLocked("apply failed: " + result.output);
    return;
  }
  executed_requests_.insert(command->request_id);
  results_[command->request_id] = result.output;
}

auto SqlCommandStateMachine::Serialize(std::vector<char> *state) -> bool {
  std::scoped_lock lock(mutex_);
  if (fenced_ || storage_ == nullptr || !storage_->ActiveTxnIds().empty()) {
    return false;
  }
  std::vector<char> database;
  if (!storage_->SerializeDatabase(&database)) {
    return false;
  }
  state->clear();
  constexpr char kMagic5[4] = {'S', 'Q', 'P', '5'};
  state->insert(state->end(), kMagic5, kMagic5 + sizeof(kMagic5));
  PutU32(state, 5);
  PutU32(state, static_cast<std::uint32_t>(executed_requests_.size()));
  for (const auto request_id : executed_requests_) {
    PutU64(state, request_id);
    const auto result = results_.find(request_id);
    PutString(state, result == results_.end() ? "" : result->second);
  }
  PutU32(state, static_cast<std::uint32_t>(completed_txns_.size()));
  for (const auto &[txn_id, committed] : completed_txns_) {
    PutString(state, txn_id);
    state->push_back(static_cast<char>(committed ? 1 : 0));
  }
  PutU64(state, static_cast<std::uint64_t>(database.size()));
  state->insert(state->end(), database.begin(), database.end());
  return true;
}

auto SqlCommandStateMachine::Restore(const char *data, std::size_t size) -> bool {
  // 旧 SQP3（内存物理快照）兼容：catalog + index DDL + db + request/completed。
  constexpr char kMagic3[4] = {'S', 'Q', 'P', '3'};
  if (size >= sizeof(kMagic3) && std::memcmp(data, kMagic3, sizeof(kMagic3)) == 0) {
    std::size_t offset = sizeof(kMagic3);
    std::uint32_t version = 0;
    std::uint32_t catalog_size = 0;
    std::uint32_t index_count = 0;
    std::uint64_t db_size = 0;
    std::uint32_t request_count = 0;
    std::uint32_t completed_count = 0;
    if (!GetU32(data, size, &offset, &version) || version != 3 || !GetU32(data, size, &offset, &catalog_size) ||
        offset + catalog_size > size) {
      return false;
    }
    std::vector<char> catalog(data + offset, data + offset + catalog_size);
    offset += catalog_size;
    if (!GetU32(data, size, &offset, &index_count) || index_count > kMaxCommandLogEntries) {
      return false;
    }
    std::vector<std::string> index_ddl;
    for (std::uint32_t i = 0; i < index_count; i++) {
      std::string ddl;
      if (!GetString(data, size, &offset, &ddl)) {
        return false;
      }
      index_ddl.push_back(std::move(ddl));
    }
    if (!GetU64(data, size, &offset, &db_size) || offset + db_size > size) {
      return false;
    }
    std::vector<char> db_bytes(data + offset, data + offset + db_size);
    offset += db_size;
    std::vector<std::pair<std::uint64_t, std::string>> requests;
    if (!GetU32(data, size, &offset, &request_count) || request_count > kMaxCommandLogEntries) {
      return false;
    }
    requests.reserve(request_count);
    for (std::uint32_t i = 0; i < request_count; i++) {
      std::uint64_t request_id = 0;
      std::string output;
      if (!GetU64(data, size, &offset, &request_id) || !GetString(data, size, &offset, &output)) {
        return false;
      }
      requests.emplace_back(request_id, std::move(output));
    }
    std::vector<std::pair<std::string, bool>> completed;
    if (!GetU32(data, size, &offset, &completed_count) || completed_count > kMaxCommandLogEntries) {
      return false;
    }
    for (std::uint32_t i = 0; i < completed_count; i++) {
      std::string txn_id;
      if (!GetString(data, size, &offset, &txn_id) || offset >= size) {
        return false;
      }
      completed.emplace_back(std::move(txn_id), data[offset++] != 0);
    }
    std::scoped_lock lock(mutex_);
    AbortAllTxnsLocked();
    if (!storage_->RestoreLegacyDatabase(catalog, db_bytes, index_ddl)) {
      FenceLocked("legacy SQP3 restore failed");
      return false;
    }
    commands_.clear();
    seen_requests_.clear();
    executed_requests_.clear();
    results_.clear();
    completed_txns_.clear();
    sessions_.clear();
    for (const auto &[request_id, output] : requests) {
      executed_requests_.insert(request_id);
      seen_requests_.insert(request_id);
      results_[request_id] = output;
    }
    for (const auto &[txn_id, committed] : completed) {
      completed_txns_[txn_id] = committed;
    }
    return true;
  }

  // 旧 SQP4（文件物理快照）兼容：catalog + request/completed + db。
  constexpr char kMagic4[4] = {'S', 'Q', 'P', '4'};
  if (size >= sizeof(kMagic4) && std::memcmp(data, kMagic4, sizeof(kMagic4)) == 0) {
    std::size_t offset = sizeof(kMagic4);
    std::uint32_t version = 0;
    std::uint32_t catalog_size = 0;
    std::uint32_t request_count = 0;
    std::uint32_t completed_count = 0;
    std::uint64_t db_size = 0;
    if (!GetU32(data, size, &offset, &version) || version != 4 || !GetU32(data, size, &offset, &catalog_size) ||
        offset + catalog_size > size) {
      return false;
    }
    std::vector<char> catalog(data + offset, data + offset + catalog_size);
    offset += catalog_size;
    std::vector<std::pair<std::uint64_t, std::string>> requests;
    if (!GetU32(data, size, &offset, &request_count) || request_count > kMaxCommandLogEntries) {
      return false;
    }
    requests.reserve(request_count);
    for (std::uint32_t i = 0; i < request_count; i++) {
      std::uint64_t request_id = 0;
      std::string output;
      if (!GetU64(data, size, &offset, &request_id) || !GetString(data, size, &offset, &output)) {
        return false;
      }
      requests.emplace_back(request_id, std::move(output));
    }
    std::vector<std::pair<std::string, bool>> completed;
    if (!GetU32(data, size, &offset, &completed_count) || completed_count > kMaxCommandLogEntries) {
      return false;
    }
    for (std::uint32_t i = 0; i < completed_count; i++) {
      std::string txn_id;
      if (!GetString(data, size, &offset, &txn_id) || offset >= size) {
        return false;
      }
      completed.emplace_back(std::move(txn_id), data[offset++] != 0);
    }
    if (!GetU64(data, size, &offset, &db_size) || offset + db_size != size) {
      return false;
    }
    std::vector<char> db_bytes(data + offset, data + offset + db_size);
    std::scoped_lock lock(mutex_);
    AbortAllTxnsLocked();
    if (!storage_->RestoreLegacyDatabase(catalog, db_bytes, {})) {
      FenceLocked("legacy SQP4 restore failed");
      return false;
    }
    commands_.clear();
    seen_requests_.clear();
    executed_requests_.clear();
    results_.clear();
    completed_txns_.clear();
    sessions_.clear();
    for (const auto &[request_id, output] : requests) {
      executed_requests_.insert(request_id);
      seen_requests_.insert(request_id);
      results_[request_id] = output;
    }
    for (const auto &[txn_id, committed] : completed) {
      completed_txns_[txn_id] = committed;
    }
    return true;
  }

  // SQP5：metadata + engine database blob。
  constexpr char kMagic5[4] = {'S', 'Q', 'P', '5'};
  if (size >= sizeof(kMagic5) && std::memcmp(data, kMagic5, sizeof(kMagic5)) == 0) {
    std::size_t offset = sizeof(kMagic5);
    std::uint32_t version = 0;
    std::uint32_t request_count = 0;
    std::uint32_t completed_count = 0;
    std::uint64_t database_size = 0;
    if (!GetU32(data, size, &offset, &version) || version != 5 || !GetU32(data, size, &offset, &request_count) ||
        request_count > kMaxCommandLogEntries) {
      return false;
    }
    std::vector<std::pair<std::uint64_t, std::string>> requests;
    requests.reserve(request_count);
    for (std::uint32_t i = 0; i < request_count; i++) {
      std::uint64_t request_id = 0;
      std::string output;
      if (!GetU64(data, size, &offset, &request_id) || !GetString(data, size, &offset, &output)) {
        return false;
      }
      requests.emplace_back(request_id, std::move(output));
    }
    if (!GetU32(data, size, &offset, &completed_count) || completed_count > kMaxCommandLogEntries) {
      return false;
    }
    std::vector<std::pair<std::string, bool>> completed;
    completed.reserve(completed_count);
    for (std::uint32_t i = 0; i < completed_count; i++) {
      std::string txn_id;
      if (!GetString(data, size, &offset, &txn_id) || offset >= size) {
        return false;
      }
      completed.emplace_back(std::move(txn_id), data[offset++] != 0);
    }
    if (!GetU64(data, size, &offset, &database_size) || offset + database_size != size) {
      return false;
    }
    std::scoped_lock lock(mutex_);
    AbortAllTxnsLocked();
    if (!storage_->RestoreDatabase(data + offset, static_cast<std::size_t>(database_size))) {
      FenceLocked("snapshot restore failed");
      return false;
    }
    commands_.clear();
    seen_requests_.clear();
    executed_requests_.clear();
    results_.clear();
    completed_txns_.clear();
    sessions_.clear();
    for (const auto &[request_id, result] : requests) {
      executed_requests_.insert(request_id);
      seen_requests_.insert(request_id);
      results_[request_id] = result;
    }
    for (const auto &[txn_id, committed] : completed) {
      completed_txns_[txn_id] = committed;
    }
    return true;
  }

  // 旧 SQLS v2：逻辑 SQL dump fallback。
  constexpr char kMagic2[4] = {'S', 'Q', 'L', 'S'};
  if (size < 8 || std::memcmp(data, kMagic2, sizeof(kMagic2)) != 0) {
    return false;
  }
  std::size_t offset = sizeof(kMagic2);
  std::uint32_t version = 0;
  std::uint32_t statement_count = 0;
  if (!GetU32(data, size, &offset, &version) || version != 2 || !GetU32(data, size, &offset, &statement_count) ||
      statement_count > kMaxCommandLogEntries) {
    return false;
  }
  std::vector<std::string> statements;
  statements.reserve(statement_count);
  for (std::uint32_t i = 0; i < statement_count; i++) {
    std::string statement;
    if (!GetString(data, size, &offset, &statement)) {
      return false;
    }
    statements.push_back(std::move(statement));
  }
  std::vector<std::pair<std::uint64_t, std::string>> requests;
  std::uint32_t request_count = 0;
  if (!GetU32(data, size, &offset, &request_count) || request_count > kMaxCommandLogEntries) {
    return false;
  }
  requests.reserve(request_count);
  for (std::uint32_t i = 0; i < request_count; i++) {
    std::uint64_t request_id = 0;
    std::string output;
    if (!GetU64(data, size, &offset, &request_id) || !GetString(data, size, &offset, &output)) {
      return false;
    }
    requests.emplace_back(request_id, std::move(output));
  }
  std::scoped_lock lock(mutex_);
  AbortAllTxnsLocked();
  storage_->Reset();
  commands_.clear();
  seen_requests_.clear();
  executed_requests_.clear();
  results_.clear();
  completed_txns_.clear();
  sessions_.clear();
  for (const auto &statement : statements) {
    auto result = storage_->ExecuteLocal(statement);
    if (!result.ok) {
      FenceLocked("snapshot replay failed: " + result.output);
      return false;
    }
  }
  for (const auto &[request_id, output] : requests) {
    executed_requests_.insert(request_id);
    seen_requests_.insert(request_id);
    results_[request_id] = output;
  }
  return true;
}

auto SqlCommandStateMachine::SerializeToFile(const std::string &path) -> bool {
  std::scoped_lock lock(mutex_);
  if (fenced_ || storage_ == nullptr || !storage_->ActiveTxnIds().empty()) {
    return false;
  }
  const auto temp_database = path + ".database.tmp";
  std::error_code remove_error;
  if (!storage_->SerializeDatabaseToFile(temp_database)) {
    return false;
  }
  std::ifstream database_input(temp_database, std::ios::binary | std::ios::ate);
  if (!database_input) {
    std::filesystem::remove(temp_database, remove_error);
    return false;
  }
  const auto database_size = static_cast<std::uint64_t>(database_input.tellg());
  database_input.seekg(0);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    database_input.close();
    std::filesystem::remove(temp_database, remove_error);
    return false;
  }
  auto put_u32 = [&out](std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      out.put(static_cast<char>((value >> shift) & 0xFFU));
    }
  };
  auto put_u64 = [&out](std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      out.put(static_cast<char>((value >> shift) & 0xFFU));
    }
  };
  auto put_string = [&out, &put_u32](const std::string &value) {
    put_u32(static_cast<std::uint32_t>(value.size()));
    out.write(value.data(), static_cast<std::streamsize>(value.size()));
  };
  out.write("SQP5", 4);
  put_u32(5);
  put_u32(static_cast<std::uint32_t>(executed_requests_.size()));
  for (const auto request_id : executed_requests_) {
    put_u64(request_id);
    const auto result = results_.find(request_id);
    put_string(result == results_.end() ? "" : result->second);
  }
  put_u32(static_cast<std::uint32_t>(completed_txns_.size()));
  for (const auto &[txn_id, committed] : completed_txns_) {
    put_string(txn_id);
    out.put(static_cast<char>(committed ? 1 : 0));
  }
  put_u64(database_size);
  std::vector<char> buffer(1U << 20U);
  std::uint64_t copied = 0;
  while (copied < database_size) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), database_size - copied));
    database_input.read(buffer.data(), static_cast<std::streamsize>(want));
    if (database_input.gcount() != static_cast<std::streamsize>(want)) {
      database_input.close();
      std::filesystem::remove(temp_database, remove_error);
      return false;
    }
    out.write(buffer.data(), static_cast<std::streamsize>(want));
    copied += want;
  }
  database_input.close();
  std::filesystem::remove(temp_database, remove_error);
  return static_cast<bool>(out);
}

auto SqlCommandStateMachine::RestoreFromFile(const std::string &path) -> bool {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  char magic[4];
  std::uint32_t version = 0;
  std::uint32_t request_count = 0;
  if (!input.read(magic, 4) || std::memcmp(magic, "SQP5", 4) != 0) {
    // fallback: 读回 vector 走旧解析（兼容旧文件快照/测试）。
    std::error_code error;
    const auto size = static_cast<std::size_t>(std::filesystem::file_size(path, error));
    if (error) {
      return false;
    }
    std::vector<char> bytes(size);
    input.seekg(0);
    if (size != 0 && !input.read(bytes.data(), static_cast<std::streamsize>(size))) {
      return false;
    }
    return Restore(bytes.data(), bytes.size());
  }
  auto get_u32 = [&input](std::uint32_t *value) {
    *value = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      const auto ch = input.get();
      if (ch == EOF) {
        return false;
      }
      *value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(ch)) << shift;
    }
    return true;
  };
  auto get_u64 = [&input](std::uint64_t *value) {
    *value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      const auto ch = input.get();
      if (ch == EOF) {
        return false;
      }
      *value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(ch)) << shift;
    }
    return true;
  };
  auto get_string = [&input, &get_u32](std::string *value) {
    std::uint32_t length = 0;
    if (!get_u32(&length) || length > (1U << 20U)) {
      return false;
    }
    value->resize(length);
    return length == 0 || static_cast<bool>(input.read(value->data(), static_cast<std::streamsize>(length)));
  };
  if (!get_u32(&version) || version != 5 || !get_u32(&request_count) || request_count > kMaxCommandLogEntries) {
    return false;
  }
  std::vector<std::pair<std::uint64_t, std::string>> requests;
  requests.reserve(request_count);
  for (std::uint32_t i = 0; i < request_count; i++) {
    std::uint64_t request_id = 0;
    std::string output;
    if (!get_u64(&request_id) || !get_string(&output)) {
      return false;
    }
    requests.emplace_back(request_id, std::move(output));
  }
  std::uint32_t completed_count = 0;
  if (!get_u32(&completed_count) || completed_count > kMaxCommandLogEntries) {
    return false;
  }
  std::vector<std::pair<std::string, bool>> completed;
  for (std::uint32_t i = 0; i < completed_count; i++) {
    std::string txn_id;
    if (!get_string(&txn_id)) {
      return false;
    }
    const auto ch = input.get();
    if (ch == EOF) {
      return false;
    }
    completed.emplace_back(std::move(txn_id), ch != 0);
  }
  std::uint64_t database_size = 0;
  if (!get_u64(&database_size)) {
    return false;
  }
  const auto database_offset = input.tellg();
  const auto temp_database = path + ".database.tmp";
  std::error_code remove_error;
  {
    std::ofstream database_output(temp_database, std::ios::binary | std::ios::trunc);
    if (!database_output) {
      return false;
    }
    input.seekg(database_offset);
    std::vector<char> buffer(1U << 20U);
    std::uint64_t copied = 0;
    while (copied < database_size) {
      const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), database_size - copied));
      input.read(buffer.data(), static_cast<std::streamsize>(want));
      if (input.gcount() != static_cast<std::streamsize>(want)) {
        database_output.close();
        std::filesystem::remove(temp_database, remove_error);
        return false;
      }
      database_output.write(buffer.data(), static_cast<std::streamsize>(want));
      copied += want;
    }
  }
  std::scoped_lock lock(mutex_);
  AbortAllTxnsLocked();
  if (!storage_->RestoreDatabaseFromFile(temp_database)) {
    std::filesystem::remove(temp_database, remove_error);
    FenceLocked("file snapshot restore failed");
    return false;
  }
  std::filesystem::remove(temp_database, remove_error);
  commands_.clear();
  seen_requests_.clear();
  executed_requests_.clear();
  results_.clear();
  completed_txns_.clear();
  sessions_.clear();
  for (const auto &[request_id, result] : requests) {
    executed_requests_.insert(request_id);
    seen_requests_.insert(request_id);
    results_[request_id] = result;
  }
  for (const auto &[txn_id, committed] : completed) {
    completed_txns_[txn_id] = committed;
  }
  return true;
}

void SqlCommandStateMachine::Reset() {
  std::scoped_lock lock(mutex_);
  fenced_ = false;
  fence_reason_.clear();
  std::error_code fence_error;
  std::filesystem::remove(FencePath(db_path_), fence_error);
  AbortAllTxnsLocked();
  sessions_.clear();
  storage_->Reset();
  commands_.clear();
  seen_requests_.clear();
  executed_requests_.clear();
  results_.clear();
  completed_txns_.clear();
}

}  // namespace bustub::replica
