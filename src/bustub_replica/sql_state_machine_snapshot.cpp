//===----------------------------------------------------------------------===//
//                    BusTub replication: SQL state machine snapshots
//===----------------------------------------------------------------------===//
// 快照序列化与整库恢复（从 sql_state_machine.cpp 拆出的独立实现单元，便于阅读与门禁控制）。
//
// CONTRACT: 字节布局与历史格式一律不变，改动会破坏跨版本 restore：
//   SQP6 = "SQP6" + version(6) + client_count + per-client 去重窗口 + completed_txns + db_size + DAT1 db；
//   SQP5 = 全局 request 表 + completed_txns + engine database blob；
//   SQP3/SQP4 = catalog + 物理 db（SQP3 还带 index DDL），SQLS2 = 逻辑 SQL dump fallback。
// CONTRACT: 恢复分两段：先在锁外完整解析/校验；再持锁中止活动事务并破坏性替换数据库。
//           解析失败不碰内存状态；替换/落库失败或旧 SQLS2 重放失败则 FENCE，旧状态不可恢复。
// CONTRACT: 文件快照对 SQP6/SQP5 按块流式恢复（数据库落临时文件，不整份进内存）；更旧格式整份读回
//           内存后交给 Restore 分派。两条路径与旧实现一一对应，不要合并。
//
// 阅读：SerializeHeaderLocked → Serialize/SerializeToFile 写；Restore 只按 magic 分派，
//       每个 RestoreSqpN/RestoreSqls2 只解析一代格式。
// 文档：docs/代码阅读地图.md（主链）、docs/整合/34_崩溃矩阵与恢复语义.md（checkpoint/restore）。

#include "bustub_replica/sql_state_machine.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace bustub::replica {
namespace {

// 与 sql_state_machine.cpp 的 kMaxCommandLogEntries 同值：快照里每个可计数的段都按它设上限，
// 防止畸形输入用超大 count 让 reserve 直接吃爆内存。
constexpr std::size_t kMaxSnapshotEntries = 1000000;
constexpr std::uint32_t kMaxSnapshotStringLength = 1U << 20U;
constexpr std::size_t kSnapshotMagicSize = 4;

// 各代快照 magic：只用于识别，SQP6 之外都由 Serialize* 之外的历史版本产生。
constexpr char kSqp6Magic[kSnapshotMagicSize] = {'S', 'Q', 'P', '6'};
constexpr char kSqp5Magic[kSnapshotMagicSize] = {'S', 'Q', 'P', '5'};
constexpr char kSqp4Magic[kSnapshotMagicSize] = {'S', 'Q', 'P', '4'};
constexpr char kSqp3Magic[kSnapshotMagicSize] = {'S', 'Q', 'P', '3'};
constexpr char kSqlsMagic[kSnapshotMagicSize] = {'S', 'Q', 'L', 'S'};

// —— 内存缓冲区的定长小端编码（与 replication::detail 的 Sm* 同一套字节序）。 ——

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

auto GetString(const char *data, std::size_t size, std::size_t *offset, std::string &text) -> bool {
  std::uint32_t length = 0;
  if (!GetU32(data, size, offset, &length) || *offset + length > size) {
    return false;
  }
  text.assign(data + *offset, length);
  *offset += length;
  return true;
}

// —— 文件快照的流式读取：编码同 GetU32/GetU64/GetString，但边读边解析，不整份进内存。 ——

auto StreamGetU32(std::istream &input, std::uint32_t *value) -> bool {
  *value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    const auto ch = input.get();
    if (ch == EOF) {
      return false;
    }
    *value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(ch)) << shift;
  }
  return true;
}

auto StreamGetU64(std::istream &input, std::uint64_t *value) -> bool {
  *value = 0;
  for (int shift = 0; shift < 64; shift += 8) {
    const auto ch = input.get();
    if (ch == EOF) {
      return false;
    }
    *value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(ch)) << shift;
  }
  return true;
}

auto StreamGetString(std::istream &input, std::string &value) -> bool {
  std::uint32_t length = 0;
  if (!StreamGetU32(input, &length) || length > kMaxSnapshotStringLength) {
    return false;
  }
  value.resize(length);
  return length == 0 || static_cast<bool>(input.read(value.data(), static_cast<std::streamsize>(length)));
}

auto StreamGetTxnVerdict(std::istream &input, std::string &txn_id, bool &committed) -> bool {
  if (!StreamGetString(input, txn_id)) {
    return false;
  }
  const auto ch = input.get();
  if (ch == EOF) {
    return false;
  }
  committed = ch != 0;
  return true;
}

auto StreamDatabaseTo(std::istream &input, std::uint64_t database_size, const std::string &path) -> bool {
  std::ofstream database_output(path, std::ios::binary | std::ios::trunc);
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
}

// —— 几代格式共用的段解析（顺序/上限与旧实现逐字一致，不要“顺手”放宽）。 ——

auto ReadCompletedTxns(const char *data, std::size_t size, std::size_t *offset,
                       std::vector<std::pair<std::string, bool>> *completed) -> bool {
  std::uint32_t completed_count = 0;
  if (!GetU32(data, size, offset, &completed_count) || completed_count > kMaxSnapshotEntries) {
    return false;
  }
  completed->reserve(completed_count);
  for (std::uint32_t i = 0; i < completed_count; i++) {
    std::string txn_id;
    if (!GetString(data, size, offset, txn_id) || *offset >= size) {
      return false;
    }
    completed->emplace_back(std::move(txn_id), data[(*offset)++] != 0);
  }
  return true;
}

auto ReadLegacyRequests(const char *data, std::size_t size, std::size_t *offset,
                        std::vector<std::pair<std::uint64_t, std::string>> *requests) -> bool {
  std::uint32_t request_count = 0;
  if (!GetU32(data, size, offset, &request_count) || request_count > kMaxSnapshotEntries) {
    return false;
  }
  requests->reserve(request_count);
  for (std::uint32_t i = 0; i < request_count; i++) {
    std::uint64_t request_id = 0;
    std::string output;
    if (!GetU64(data, size, offset, &request_id) || !GetString(data, size, offset, output)) {
      return false;
    }
    requests->emplace_back(request_id, std::move(output));
  }
  return true;
}

}  // namespace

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

// Restore 只做 magic 分派：真正的一代格式解析各在自己的 helper 里，避免一个函数吞下所有兼容分支。
auto SqlCommandStateMachine::Restore(const char *data, std::size_t size) -> bool {
  if (data == nullptr || size < kSnapshotMagicSize) {
    return false;
  }
  if (std::memcmp(data, kSqp6Magic, kSnapshotMagicSize) == 0) {
    return RestoreSqp6(data, size, kSnapshotMagicSize);
  }
  if (std::memcmp(data, kSqp3Magic, kSnapshotMagicSize) == 0) {
    return RestoreSqp3(data, size, kSnapshotMagicSize);
  }
  if (std::memcmp(data, kSqp4Magic, kSnapshotMagicSize) == 0) {
    return RestoreSqp4(data, size, kSnapshotMagicSize);
  }
  if (std::memcmp(data, kSqp5Magic, kSnapshotMagicSize) == 0) {
    return RestoreSqp5(data, size, kSnapshotMagicSize);
  }
  // 旧 SQLS v2 至少要有 magic + version，比其它格式多 4 字节才可能合法。
  if (size >= 2 * kSnapshotMagicSize && std::memcmp(data, kSqlsMagic, kSnapshotMagicSize) == 0) {
    return RestoreSqls2(data, size, kSnapshotMagicSize);
  }
  return false;
}

// SQP6（当前格式）：per-client 去重窗口 + completed_txns + engine database blob。
auto SqlCommandStateMachine::RestoreSqp6(const char *data, std::size_t size, std::size_t offset) -> bool {
  std::uint32_t version = 0;
  std::uint32_t client_count = 0;
  if (!GetU32(data, size, &offset, &version) || version != 6 || !GetU32(data, size, &offset, &client_count) ||
      client_count > kMaxSnapshotEntries) {
    return false;
  }
  std::vector<std::pair<std::string, ClientDedup>> clients;
  clients.reserve(client_count);
  for (std::uint32_t i = 0; i < client_count; i++) {
    std::string client_id;
    std::uint64_t max_seq = 0;
    std::uint64_t watermark = 0;
    std::uint32_t recent_count = 0;
    if (!GetString(data, size, &offset, client_id) || !GetU64(data, size, &offset, &max_seq) ||
        !GetU64(data, size, &offset, &watermark) || !GetU32(data, size, &offset, &recent_count) ||
        recent_count > kMaxSnapshotEntries) {
      return false;
    }
    ClientDedup client;
    client.max_seq = max_seq;
    client.watermark = watermark;
    client.recent.reserve(recent_count);
    for (std::uint32_t r = 0; r < recent_count; r++) {
      std::uint64_t request_id = 0;
      std::string output;
      if (!GetU64(data, size, &offset, &request_id) || !GetString(data, size, &offset, output)) {
        return false;
      }
      client.recent[request_id] = std::move(output);
    }
    clients.emplace_back(std::move(client_id), std::move(client));
  }
  std::vector<std::pair<std::string, bool>> completed;
  if (!ReadCompletedTxns(data, size, &offset, &completed)) {
    return false;
  }
  std::uint64_t database_size = 0;
  if (!GetU64(data, size, &offset, &database_size) || database_size != static_cast<std::uint64_t>(size - offset)) {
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
auto SqlCommandStateMachine::RestoreSqp3(const char *data, std::size_t size, std::size_t offset) -> bool {
  std::uint32_t version = 0;
  std::uint32_t catalog_size = 0;
  if (!GetU32(data, size, &offset, &version) || version != 3 || !GetU32(data, size, &offset, &catalog_size) ||
      offset + catalog_size > size) {
    return false;
  }
  std::vector<char> catalog(data + offset, data + offset + catalog_size);
  offset += catalog_size;
  std::uint32_t index_count = 0;
  if (!GetU32(data, size, &offset, &index_count) || index_count > kMaxSnapshotEntries) {
    return false;
  }
  std::vector<std::string> index_ddl;
  for (std::uint32_t i = 0; i < index_count; i++) {
    std::string ddl;
    if (!GetString(data, size, &offset, ddl)) {
      return false;
    }
    index_ddl.push_back(std::move(ddl));
  }
  std::uint64_t db_size = 0;
  if (!GetU64(data, size, &offset, &db_size) || offset + db_size > size) {
    return false;
  }
  std::vector<char> db_bytes(data + offset, data + offset + db_size);
  offset += db_size;
  std::vector<std::pair<std::uint64_t, std::string>> requests;
  if (!ReadLegacyRequests(data, size, &offset, &requests)) {
    return false;
  }
  std::vector<std::pair<std::string, bool>> completed;
  if (!ReadCompletedTxns(data, size, &offset, &completed)) {
    return false;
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
auto SqlCommandStateMachine::RestoreSqp4(const char *data, std::size_t size, std::size_t offset) -> bool {
  std::uint32_t version = 0;
  std::uint32_t catalog_size = 0;
  if (!GetU32(data, size, &offset, &version) || version != 4 || !GetU32(data, size, &offset, &catalog_size) ||
      offset + catalog_size > size) {
    return false;
  }
  std::vector<char> catalog(data + offset, data + offset + catalog_size);
  offset += catalog_size;
  std::vector<std::pair<std::uint64_t, std::string>> requests;
  if (!ReadLegacyRequests(data, size, &offset, &requests)) {
    return false;
  }
  std::vector<std::pair<std::string, bool>> completed;
  if (!ReadCompletedTxns(data, size, &offset, &completed)) {
    return false;
  }
  std::uint64_t db_size = 0;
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
auto SqlCommandStateMachine::RestoreSqp5(const char *data, std::size_t size, std::size_t offset) -> bool {
  std::uint32_t version = 0;
  std::uint32_t request_count = 0;
  if (!GetU32(data, size, &offset, &version) || version != 5 || !GetU32(data, size, &offset, &request_count) ||
      request_count > kMaxSnapshotEntries) {
    return false;
  }
  std::vector<std::pair<std::uint64_t, std::string>> requests;
  requests.reserve(request_count);
  for (std::uint32_t i = 0; i < request_count; i++) {
    std::uint64_t request_id = 0;
    std::string output;
    if (!GetU64(data, size, &offset, &request_id) || !GetString(data, size, &offset, output)) {
      return false;
    }
    requests.emplace_back(request_id, std::move(output));
  }
  std::vector<std::pair<std::string, bool>> completed;
  if (!ReadCompletedTxns(data, size, &offset, &completed)) {
    return false;
  }
  std::uint64_t database_size = 0;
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
auto SqlCommandStateMachine::RestoreSqls2(const char *data, std::size_t size, std::size_t offset) -> bool {
  std::uint32_t version = 0;
  std::uint32_t statement_count = 0;
  if (!GetU32(data, size, &offset, &version) || version != 2 || !GetU32(data, size, &offset, &statement_count) ||
      statement_count > kMaxSnapshotEntries) {
    return false;
  }
  std::vector<std::string> statements;
  statements.reserve(statement_count);
  for (std::uint32_t i = 0; i < statement_count; i++) {
    std::string statement;
    if (!GetString(data, size, &offset, statement)) {
      return false;
    }
    statements.push_back(std::move(statement));
  }
  std::vector<std::pair<std::uint64_t, std::string>> requests;
  if (!ReadLegacyRequests(data, size, &offset, &requests)) {
    return false;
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

// RestoreFromFile 只读前 4 字节分派：SQP6/SQP5 各自流式解析，其余整份读回交给 Restore。
auto SqlCommandStateMachine::RestoreFromFile(const std::string &path) -> bool {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  char magic[kSnapshotMagicSize];
  if (!input.read(magic, static_cast<std::streamsize>(kSnapshotMagicSize))) {
    return false;
  }
  input.close();
  if (std::memcmp(magic, kSqp6Magic, kSnapshotMagicSize) == 0) {
    return RestoreFromFileSqp6(path);
  }
  if (std::memcmp(magic, kSqp5Magic, kSnapshotMagicSize) == 0) {
    return RestoreFromFileSqp5(path);
  }
  return RestoreFromFileLegacy(path);
}

// SQP6 文件快照：头 + per-client 窗口照常解析，database blob 按块流式落临时文件后整库替换。
auto SqlCommandStateMachine::RestoreFromFileSqp6(const std::string &path) -> bool {
  std::ifstream input(path, std::ios::binary);
  char magic[kSnapshotMagicSize];
  if (!input || !input.read(magic, static_cast<std::streamsize>(kSnapshotMagicSize)) ||
      std::memcmp(magic, kSqp6Magic, kSnapshotMagicSize) != 0) {
    return false;
  }
  std::uint32_t version = 0;
  std::uint32_t client_count = 0;
  if (!StreamGetU32(input, &version) || version != 6 || !StreamGetU32(input, &client_count) ||
      client_count > kMaxSnapshotEntries) {
    return false;
  }
  std::vector<std::pair<std::string, ClientDedup>> clients;
  clients.reserve(client_count);
  for (std::uint32_t i = 0; i < client_count; i++) {
    std::string client_id;
    std::uint64_t max_seq = 0;
    std::uint64_t watermark = 0;
    std::uint32_t recent_count = 0;
    if (!StreamGetString(input, client_id) || !StreamGetU64(input, &max_seq) || !StreamGetU64(input, &watermark) ||
        !StreamGetU32(input, &recent_count) || recent_count > kMaxSnapshotEntries) {
      return false;
    }
    ClientDedup client;
    client.max_seq = max_seq;
    client.watermark = watermark;
    client.recent.reserve(recent_count);
    for (std::uint32_t r = 0; r < recent_count; r++) {
      std::uint64_t request_id = 0;
      std::string output;
      if (!StreamGetU64(input, &request_id) || !StreamGetString(input, output)) {
        return false;
      }
      client.recent[request_id] = std::move(output);
    }
    clients.emplace_back(std::move(client_id), std::move(client));
  }
  std::vector<std::pair<std::string, bool>> completed;
  std::uint32_t completed_count = 0;
  if (!StreamGetU32(input, &completed_count) || completed_count > kMaxSnapshotEntries) {
    return false;
  }
  completed.reserve(completed_count);
  for (std::uint32_t i = 0; i < completed_count; i++) {
    std::string txn_id;
    bool committed = false;
    if (!StreamGetTxnVerdict(input, txn_id, committed)) {
      return false;
    }
    completed.emplace_back(std::move(txn_id), committed);
  }
  std::uint64_t database_size = 0;
  if (!StreamGetU64(input, &database_size)) {
    return false;
  }
  const auto temp_database = path + ".database.tmp";
  std::error_code remove_error;
  if (!StreamDatabaseTo(input, database_size, temp_database)) {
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

// SQP5 文件快照：旧格式没有 client 维度，恢复到空 client "" 下（迁移语义与内存路径一致）。
auto SqlCommandStateMachine::RestoreFromFileSqp5(const std::string &path) -> bool {
  std::ifstream input(path, std::ios::binary);
  char magic[kSnapshotMagicSize];
  if (!input || !input.read(magic, static_cast<std::streamsize>(kSnapshotMagicSize)) ||
      std::memcmp(magic, kSqp5Magic, kSnapshotMagicSize) != 0) {
    return false;
  }
  std::uint32_t version = 0;
  std::uint32_t request_count = 0;
  if (!StreamGetU32(input, &version) || version != 5 || !StreamGetU32(input, &request_count) ||
      request_count > kMaxSnapshotEntries) {
    return false;
  }
  std::vector<std::pair<std::uint64_t, std::string>> requests;
  requests.reserve(request_count);
  for (std::uint32_t i = 0; i < request_count; i++) {
    std::uint64_t request_id = 0;
    std::string output;
    if (!StreamGetU64(input, &request_id) || !StreamGetString(input, output)) {
      return false;
    }
    requests.emplace_back(request_id, std::move(output));
  }
  std::vector<std::pair<std::string, bool>> completed;
  std::uint32_t completed_count = 0;
  if (!StreamGetU32(input, &completed_count) || completed_count > kMaxSnapshotEntries) {
    return false;
  }
  for (std::uint32_t i = 0; i < completed_count; i++) {
    std::string txn_id;
    bool committed = false;
    if (!StreamGetTxnVerdict(input, txn_id, committed)) {
      return false;
    }
    completed.emplace_back(std::move(txn_id), committed);
  }
  std::uint64_t database_size = 0;
  if (!StreamGetU64(input, &database_size)) {
    return false;
  }
  const auto temp_database = path + ".database.tmp";
  std::error_code remove_error;
  if (!StreamDatabaseTo(input, database_size, temp_database)) {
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

// 更旧的格式（SQP3/SQP4/SQLS2/未知 magic）：整份读回内存，交给 Restore 的兼容分派。
auto SqlCommandStateMachine::RestoreFromFileLegacy(const std::string &path) -> bool {
  std::error_code error;
  const auto size = static_cast<std::size_t>(std::filesystem::file_size(path, error));
  if (error) {
    return false;
  }
  std::vector<char> bytes(size);
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
  }
  if (size != 0 && !input.read(bytes.data(), static_cast<std::streamsize>(size))) {
    return false;
  }
  return Restore(bytes.data(), bytes.size());
}

}  // namespace bustub::replica
