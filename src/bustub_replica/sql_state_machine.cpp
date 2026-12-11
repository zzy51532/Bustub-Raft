//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL command state machine
//===----------------------------------------------------------------------===//
// SQL 命令状态机：Raft apply 侧的确定性回放（decode → request_id 去重 → 事务/执行 → 失败 FENCE）。
//
// CONTRACT: 同一 (client_id, request_id) 只执行一次；apply 顺序 = Raft 日志顺序，事务时间戳取 entry.index。
// CONTRACT: 去重表是 per-client 的有界窗口：watermark 及以下视为“已执行但输出可能已 GC”，
//           只回成功空输出；窗口内 (watermark, max_seq] 缓存原始输出。GC 只看状态、不看墙钟，
//           保证所有副本按同一日志得到同一 watermark（细节见 GcDedupLocked）。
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

// CONTRACT: 两个去重结构分工不同——seen_requests_ 只保证 commands_ 不重复追加（历史记录，
//           不进快照、不参与执行判定）；dedup_ 才是“已执行”权威状态（per-client 有界窗口，
//           进 SQP6 快照）。命令日志上限 kMaxCommandLogEntries 只防内存膨胀，超限只告警、不阻塞 apply。
void SqlCommandStateMachine::RecordCommandLocked(const SqlCommand &command) {
  // WHY: watermark 及以下的请求已经收口（结果可能已 GC），重试不应再进 commands_ 历史；
  //      否则恢复后 seen_requests_ 只恢复了窗口内 id，旧请求的重复重放会把 commands_ 再撑大。
  const auto dedup_it = dedup_.find(command.client_id);
  if (dedup_it != dedup_.end() && dedup_it->second.watermark != 0 &&
      command.request_id <= dedup_it->second.watermark) {
    return;
  }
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

// CONTRACT: 签名没有 client 维度（当前无生产调用方，sql_replica_service.cpp 未使用它）。
//           先在所有 client 的窗口里找精确结果；找不到再退化为“任一 client 已收口该 id”，
//           后者只表示“已执行、输出不可用”，按现有语义返回 true + 空输出。
auto SqlCommandStateMachine::ResultForRequest(std::uint64_t request_id, SqlExecutionResult *result) const -> bool {
  std::scoped_lock lock(mutex_);
  for (const auto &entry : dedup_) {
    const auto cached = entry.second.recent.find(request_id);
    if (cached != entry.second.recent.end()) {
      result->ok = true;
      result->output = cached->second;
      return true;
    }
  }
  for (const auto &entry : dedup_) {
    if (entry.second.watermark != 0 && request_id <= entry.second.watermark) {
      result->ok = true;
      result->output.clear();
      return true;
    }
  }
  return false;
}

void SqlCommandStateMachine::SetDedupWindowForTesting(std::uint64_t window) {
  std::scoped_lock lock(mutex_);
  dedup_window_ = window;
}

auto SqlCommandStateMachine::DedupStatsForTesting(const std::string &client_id) const -> DedupStats {
  std::scoped_lock lock(mutex_);
  DedupStats stats;
  stats.expired_total = dedup_expired_total_;
  const auto it = dedup_.find(client_id);
  if (it != dedup_.end()) {
    stats.max_seq = it->second.max_seq;
    stats.watermark = it->second.watermark;
    stats.recent_size = it->second.recent.size();
  }
  return stats;
}

// CONTRACT: 去重语义 = at-most-once，任何分支都只会“不执行”，不会“再执行一次”：
//   1) request_id <= watermark —— 已收口：结果可能已被 GC，只回 {true, ""}；
//      这是“已执行但输出不可用”，不是“未执行”，绝不能再执行。
//   2) recent 命中 —— 回放首次执行的输出。
//   3) 都没有 —— 需要执行（调用方执行成功后必须调 RecordDedupResultLocked 登记）。
// 说明：不同 client 的相同 request_id 视为不同请求（旧全局集合会互相误伤，这是本设计的行为变化）；
//       客户端契约是同一 client 的 request_id 单调递增、基本连续。
// 边界：request_id 从 1 开始（replica_app 的 next_request_id 初值即 1），因此 watermark==0 是
//       “尚未收口任何 id”的哨兵，单独排除它，避免把从未执行过的 request_id=0 误判成已执行。
auto SqlCommandStateMachine::DedupHitLocked(const std::string &client_id, std::uint64_t request_id,
                                            SqlExecutionResult *result) -> bool {
  const auto it = dedup_.find(client_id);
  if (it == dedup_.end()) {
    return false;
  }
  auto &client = it->second;
  if (client.watermark != 0 && request_id <= client.watermark) {
    dedup_expired_total_++;
    result->ok = true;
    result->output.clear();
    return true;
  }
  const auto cached = client.recent.find(request_id);
  if (cached == client.recent.end()) {
    return false;
  }
  result->ok = true;
  result->output = cached->second;
  return true;
}

void SqlCommandStateMachine::RecordDedupResultLocked(const std::string &client_id, std::uint64_t request_id,
                                                     const std::string &output) {
  auto &client = dedup_[client_id];
  client.recent[request_id] = output;
  client.max_seq = std::max(client.max_seq, request_id);
  GcDedupLocked(&client);
}

// CONTRACT: GC 必须是确定性的——只看状态（max_seq/watermark/recent 大小），不看墙钟、不看内存压力，
//           所有副本按同一 Raft 顺序执行后得到同一 watermark，快照才能互相兼容。
// WHY 只有连续无空洞才推进：recent 里所有 key 都 > watermark，区间 (watermark, max_seq] 一共有
//           max_seq - watermark 个 id；只有 recent.size() 恰好等于它才说明每个 id 都有结果，
//           此时把 watermark 推到 max_seq - window 是安全的。一旦有空洞（客户端跳号、旧快照迁移、
//           跨 client 混排），宁可停在原地让内存暂时超过 kDedupWindow，也不把“从未执行”的旧 id
//           误判成“已执行”——那会静默丢请求，比多占内存严重得多。
void SqlCommandStateMachine::GcDedupLocked(ClientDedup *client) {
  if (client->max_seq <= client->watermark) {
    return;
  }
  if (client->max_seq - client->watermark <= dedup_window_) {
    return;
  }
  const auto candidate = client->max_seq - dedup_window_;
  if (candidate <= client->watermark) {
    return;
  }
  if (client->recent.size() != client->max_seq - client->watermark) {
    return;  // 区间有空洞：保持现状，等待后续请求把空洞补齐。
  }
  client->watermark = candidate;
  for (auto it = client->recent.begin(); it != client->recent.end();) {
    if (it->first <= candidate) {
      it = client->recent.erase(it);
    } else {
      ++it;
    }
  }
}

// 迁移：SQP5 及更早快照没有 client 维度（旧 executed_requests_/results_ 是全局表），
//       只能把旧请求整体归到空 client id ""。max_seq 取最大旧 id，watermark 固定 0——
//       旧表混有不同 client 的 id、可能本来就有空洞，没有证据证明 (0, max_seq] 连续，
//       不能提前收口（这段数据可能直到下次压实前都不 GC，属可接受的一次性兼容成本）。
void SqlCommandStateMachine::AdoptLegacyRequestsLocked(
    const std::vector<std::pair<std::uint64_t, std::string>> &requests) {
  dedup_.clear();
  dedup_expired_total_ = 0;
  if (requests.empty()) {
    return;
  }
  auto &legacy = dedup_[std::string()];
  for (const auto &[request_id, output] : requests) {
    legacy.recent[request_id] = output;
    legacy.max_seq = std::max(legacy.max_seq, request_id);
    // 保持旧行为：历史已执行的 id 不再重复进 commands_。
    seen_requests_.insert(request_id);
  }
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
//           终态随 SQP6 快照保存，重启/换主恢复后仍幂等——见 CommitRetryAfterCompletedIsIdempotent。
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
  //           （W4），因此这里通常命中去重窗口、返回缓存输出——真正执行发生在 Apply。
  //           只有单元测试直接调用本函数时，这里才是首次执行（LeaderDuplicateRequestUsesExecutedCache）。
  SqlExecutionResult cached{true, ""};
  if (DedupHitLocked(command.client_id, command.request_id, &cached)) {
    // 重试/切主后：请求已执行过；窗口外原始输出可能已 GC，返回成功 + 空输出（绝不重复执行）。
    return cached;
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
  RecordDedupResultLocked(command.client_id, command.request_id, result.output);
  return result;
}

// CONTRACT: apply 顺序 = Raft 日志顺序；事务时间戳取 entry.index（read_ts/commit_ts），让各副本
//           从同一条日志得到同一 MVCC 时间戳，而不是各自的本地时钟——这是确定性重放的前提。
//           幂等：去重窗口命中（含 watermark 收口）即跳过；失败（decode/执行）不回滚已提交日志，只 FENCE。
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
  SqlExecutionResult cached{true, ""};
  if (DedupHitLocked(command->client_id, command->request_id, &cached)) {
    return;  // 幂等：leader handler / 快照 / 重放已执行过（或已收口，输出不可用）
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
  RecordDedupResultLocked(command->client_id, command->request_id, result.output);
}

// SQP6 头：magic + version + per-client 去重窗口 + completed_txns + database_size。
// WHY 排序输出：unordered_map 的迭代顺序不稳定，排序后同一状态的快照字节可复现，便于比对/排障。
// WHY 不存 seen_requests_/commands_：命令日志只是内存历史，不进快照；去重窗口之外的 id 已 GC，
//       无法也无需重建（旧 v5 快照迁移时会尽量恢复，见 AdoptLegacyRequestsLocked）。
void SqlCommandStateMachine::SerializeHeaderLocked(std::vector<char> *out, std::uint64_t database_size) {
  constexpr char kMagic6[4] = {'S', 'Q', 'P', '6'};
  out->insert(out->end(), kMagic6, kMagic6 + sizeof(kMagic6));
  PutU32(out, 6);
  PutU32(out, static_cast<std::uint32_t>(dedup_.size()));
  std::vector<std::string> client_ids;
  client_ids.reserve(dedup_.size());
  for (const auto &entry : dedup_) {
    client_ids.push_back(entry.first);
  }
  std::sort(client_ids.begin(), client_ids.end());
  for (const auto &client_id : client_ids) {
    const auto &client = dedup_.at(client_id);
    PutString(out, client_id);
    PutU64(out, client.max_seq);
    PutU64(out, client.watermark);
    PutU32(out, static_cast<std::uint32_t>(client.recent.size()));
    std::vector<std::uint64_t> request_ids;
    request_ids.reserve(client.recent.size());
    for (const auto &entry : client.recent) {
      request_ids.push_back(entry.first);
    }
    std::sort(request_ids.begin(), request_ids.end());
    for (const auto request_id : request_ids) {
      PutU64(out, request_id);
      PutString(out, client.recent.at(request_id));
    }
  }
  PutU32(out, static_cast<std::uint32_t>(completed_txns_.size()));
  for (const auto &[txn_id, committed] : completed_txns_) {
    PutString(out, txn_id);
    out->push_back(static_cast<char>(committed ? 1 : 0));
  }
  PutU64(out, database_size);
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
  SerializeHeaderLocked(state, static_cast<std::uint64_t>(database.size()));
  state->insert(state->end(), database.begin(), database.end());
  return true;
}

auto SqlCommandStateMachine::Restore(const char *data, std::size_t size) -> bool {
  // SQP6（当前格式）：per-client 去重窗口 + completed_txns + engine database blob。
  // 先识别最新格式，再走下面的 SQP3/SQP4/SQP5 兼容路径（历史快照格式不能改）。
  constexpr char kMagic6[4] = {'S', 'Q', 'P', '6'};
  if (size >= sizeof(kMagic6) && std::memcmp(data, kMagic6, sizeof(kMagic6)) == 0) {
    std::size_t offset = sizeof(kMagic6);
    std::uint32_t version = 0;
    std::uint32_t client_count = 0;
    if (!GetU32(data, size, &offset, &version) || version != 6 || !GetU32(data, size, &offset, &client_count) ||
        client_count > kMaxCommandLogEntries) {
      return false;
    }
    std::vector<std::pair<std::string, ClientDedup>> clients;
    clients.reserve(client_count);
    for (std::uint32_t i = 0; i < client_count; i++) {
      std::string client_id;
      std::uint64_t max_seq = 0;
      std::uint64_t watermark = 0;
      std::uint32_t recent_count = 0;
      if (!GetString(data, size, &offset, &client_id) || !GetU64(data, size, &offset, &max_seq) ||
          !GetU64(data, size, &offset, &watermark) || !GetU32(data, size, &offset, &recent_count) ||
          recent_count > kMaxCommandLogEntries) {
        return false;
      }
      ClientDedup client;
      client.max_seq = max_seq;
      client.watermark = watermark;
      client.recent.reserve(recent_count);
      for (std::uint32_t r = 0; r < recent_count; r++) {
        std::uint64_t request_id = 0;
        std::string output;
        if (!GetU64(data, size, &offset, &request_id) || !GetString(data, size, &offset, &output)) {
          return false;
        }
        client.recent[request_id] = std::move(output);
      }
      clients.emplace_back(std::move(client_id), std::move(client));
    }
    std::uint32_t completed_count = 0;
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
    std::uint64_t database_size = 0;
    if (!GetU64(data, size, &offset, &database_size) ||
        database_size != static_cast<std::uint64_t>(size - offset)) {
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
    completed_txns_.clear();
    sessions_.clear();
    dedup_.clear();
    dedup_expired_total_ = 0;
    for (auto &[client_id, client] : clients) {
      // 窗口内的 id 已经是确定执行过的，恢复 seen_requests_ 以免它们再进 commands_ 历史。
      for (const auto &entry : client.recent) {
        seen_requests_.insert(entry.first);
      }
      dedup_[std::move(client_id)] = std::move(client);
    }
    for (const auto &[txn_id, committed] : completed) {
      completed_txns_[txn_id] = committed;
    }
    return true;
  }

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
    AdoptLegacyRequestsLocked(requests);  // 旧格式没有 client 维度 → 只能归到空 client
    completed_txns_.clear();
    sessions_.clear();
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
    AdoptLegacyRequestsLocked(requests);  // 旧格式没有 client 维度 → 只能归到空 client
    completed_txns_.clear();
    sessions_.clear();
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
    // SQP5 迁移：v5 没有 client 维度（executed_requests_ 是全局表），只能把旧请求归到空 client ""。
    AdoptLegacyRequestsLocked(requests);
    completed_txns_.clear();
    sessions_.clear();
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
  dedup_.clear();
  dedup_expired_total_ = 0;
  completed_txns_.clear();
  sessions_.clear();
  for (const auto &statement : statements) {
    auto result = storage_->ExecuteLocal(statement);
    if (!result.ok) {
      FenceLocked("snapshot replay failed: " + result.output);
      return false;
    }
  }
  AdoptLegacyRequestsLocked(requests);  // 旧 SQLS2 同样没有 client 维度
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
  // 头（SQP6）与内存快照共用同一份序列化代码，避免两种快照格式漂移。
  std::vector<char> header;
  SerializeHeaderLocked(&header, database_size);
  out.write(header.data(), static_cast<std::streamsize>(header.size()));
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
  auto stream_database_to_temp = [&input](std::uint64_t database_size, const std::string &temp_database) -> bool {
    std::ofstream database_output(temp_database, std::ios::binary | std::ios::trunc);
    if (!database_output) {
      return false;
    }
    std::vector<char> buffer(1U << 20U);
    std::uint64_t copied = 0;
    while (copied < database_size) {
      const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), database_size - copied));
      input.read(buffer.data(), static_cast<std::streamsize>(want));
      if (input.gcount() != static_cast<std::streamsize>(want)) {
        database_output.close();
        return false;
      }
      database_output.write(buffer.data(), static_cast<std::streamsize>(want));
      copied += want;
    }
    return static_cast<bool>(database_output);
  };
  if (!input.read(magic, 4)) {
    return false;
  }
  // SQP6：per-client 去重窗口 + completed_txns + database blob（数据库仍按块流式落临时文件）。
  if (std::memcmp(magic, "SQP6", 4) == 0) {
    std::uint32_t client_count = 0;
    if (!get_u32(&version) || version != 6 || !get_u32(&client_count) || client_count > kMaxCommandLogEntries) {
      return false;
    }
    std::vector<std::pair<std::string, ClientDedup>> clients;
    clients.reserve(client_count);
    for (std::uint32_t i = 0; i < client_count; i++) {
      std::string client_id;
      std::uint64_t max_seq = 0;
      std::uint64_t watermark = 0;
      std::uint32_t recent_count = 0;
      if (!get_string(&client_id) || !get_u64(&max_seq) || !get_u64(&watermark) || !get_u32(&recent_count) ||
          recent_count > kMaxCommandLogEntries) {
        return false;
      }
      ClientDedup client;
      client.max_seq = max_seq;
      client.watermark = watermark;
      client.recent.reserve(recent_count);
      for (std::uint32_t r = 0; r < recent_count; r++) {
        std::uint64_t request_id = 0;
        std::string output;
        if (!get_u64(&request_id) || !get_string(&output)) {
          return false;
        }
        client.recent[request_id] = std::move(output);
      }
      clients.emplace_back(std::move(client_id), std::move(client));
    }
    std::uint32_t completed_count = 0;
    if (!get_u32(&completed_count) || completed_count > kMaxCommandLogEntries) {
      return false;
    }
    std::vector<std::pair<std::string, bool>> completed;
    completed.reserve(completed_count);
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
    const auto temp_database = path + ".database.tmp";
    std::error_code remove_error;
    if (!stream_database_to_temp(database_size, temp_database)) {
      std::filesystem::remove(temp_database, remove_error);
      return false;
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
    completed_txns_.clear();
    sessions_.clear();
    dedup_.clear();
    dedup_expired_total_ = 0;
    for (auto &[client_id, client] : clients) {
      for (const auto &entry : client.recent) {
        seen_requests_.insert(entry.first);
      }
      dedup_[std::move(client_id)] = std::move(client);
    }
    for (const auto &[txn_id, committed] : completed) {
      completed_txns_[txn_id] = committed;
    }
    return true;
  }
  if (std::memcmp(magic, "SQP5", 4) != 0) {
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
  const auto temp_database = path + ".database.tmp";
  std::error_code remove_error;
  if (!stream_database_to_temp(database_size, temp_database)) {
    std::filesystem::remove(temp_database, remove_error);
    return false;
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
  // SQP5 文件快照迁移：v5 没有 client 维度，只能把旧全局 request 表归到空 client ""。
  AdoptLegacyRequestsLocked(requests);
  completed_txns_.clear();
  sessions_.clear();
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
  dedup_.clear();
  dedup_expired_total_ = 0;
  completed_txns_.clear();
}

}  // namespace bustub::replica
