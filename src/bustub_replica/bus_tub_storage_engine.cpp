//===----------------------------------------------------------------------===//
//                         BusTub replication: BusTub storage adapter
//===----------------------------------------------------------------------===//

#include "bustub_replica/bus_tub_storage_engine.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

#include "catalog/catalog.h"
#include "common/bustub_instance.h"
#include "common/exception.h"
#include "concurrency/transaction_manager.h"
#include "recovery/checkpoint_manager.h"
#include "storage/table/table_heap.h"

namespace bustub::replica {
namespace {

constexpr char kDatMagic[4] = {'D', 'A', 'T', '1'};

void PutU32(std::vector<char> *out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}
void PutU64(std::vector<char> *out, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}
auto GetU32(const char *data, std::size_t size, std::size_t *offset, std::uint32_t *value) -> bool {
  if (*offset + 4 > size) {
    return false;
  }
  *value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    *value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[*offset + static_cast<std::size_t>(shift / 8)]))
              << shift;
  }
  *offset += 4;
  return true;
}
auto GetU64(const char *data, std::size_t size, std::size_t *offset, std::uint64_t *value) -> bool {
  if (*offset + 8 > size) {
    return false;
  }
  *value = 0;
  for (int shift = 0; shift < 64; shift += 8) {
    *value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(data[*offset + static_cast<std::size_t>(shift / 8)]))
              << shift;
  }
  *offset += 8;
  return true;
}

}  // namespace

BusTubStorageEngine::BusTubStorageEngine(std::string db_path) : db_path_(std::move(db_path)) {
  db_ = std::make_unique<BusTubInstance>(db_path_);
  db_->EnableManagedTxn();
}

BusTubStorageEngine::~BusTubStorageEngine() { AbortAllTxns(); }

auto BusTubStorageEngine::ExecuteLocal(const std::string &sql) -> SqlExecResult {
  if (db_ == nullptr) {
    return {false, "database is not initialized"};
  }
  std::ostringstream output;
  SimpleStreamWriter writer(output, true);
  try {
    db_->ExecuteSql(sql, writer);
  } catch (const Exception &ex) {
    return {false, ex.what()};
  } catch (const std::exception &ex) {
    return {false, ex.what()};
  }
  return {true, output.str()};
}

auto BusTubStorageEngine::ExecuteInTxn(const std::string &txn_id, const std::string &sql) -> SqlExecResult {
  const auto it = txns_.find(txn_id);
  if (it == txns_.end() || it->second == nullptr) {
    return {false, "transaction not found: " + txn_id};
  }
  std::ostringstream output;
  SimpleStreamWriter writer(output, true);
  try {
    const bool ok = db_->ExecuteSqlTxn(sql, writer, it->second);
    return {ok, ok ? output.str() : "transaction SQL failed"};
  } catch (const std::exception &ex) {
    return {false, ex.what()};
  }
}

auto BusTubStorageEngine::BeginTxn(const std::string &txn_id, timestamp_t read_ts) -> bool {
  if (txn_id.empty() || db_ == nullptr || db_->txn_manager_ == nullptr) {
    return false;
  }
  if (txns_.find(txn_id) != txns_.end()) {
    return true;
  }
  auto *txn = db_->txn_manager_->BeginAt(read_ts);
  if (txn == nullptr) {
    return false;
  }
  txns_[txn_id] = txn;
  return true;
}

auto BusTubStorageEngine::CommitTxn(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecResult {
  const auto it = txns_.find(txn_id);
  if (it == txns_.end() || it->second == nullptr) {
    return {false, "transaction not found: " + txn_id};
  }
  auto *txn = it->second;
  txns_.erase(it);
  try {
    const bool ok = db_->txn_manager_->CommitAt(txn, commit_ts);
    return {ok, ok ? "committed" : "commit failed"};
  } catch (const std::exception &ex) {
    return {false, ex.what()};
  }
}

auto BusTubStorageEngine::AbortTxn(const std::string &txn_id) -> SqlExecResult {
  const auto it = txns_.find(txn_id);
  if (it == txns_.end() || it->second == nullptr) {
    return {true, "aborted"};
  }
  auto *txn = it->second;
  txns_.erase(it);
  try {
    db_->txn_manager_->Abort(txn);
    return {true, "aborted"};
  } catch (const std::exception &ex) {
    return {false, ex.what()};
  }
}

void BusTubStorageEngine::AbortAllTxns() {
  std::vector<std::string> ids;
  ids.reserve(txns_.size());
  for (const auto &[id, txn] : txns_) {
    ids.push_back(id);
  }
  for (const auto &id : ids) {
    (void)AbortTxn(id);
  }
}

auto BusTubStorageEngine::HasTxn(const std::string &txn_id) const -> bool {
  return txns_.find(txn_id) != txns_.end();
}

auto BusTubStorageEngine::ActiveTxnIds() const -> std::vector<std::string> {
  std::vector<std::string> ids;
  ids.reserve(txns_.size());
  for (const auto &[id, txn] : txns_) {
    ids.push_back(id);
  }
  return ids;
}

auto BusTubStorageEngine::CurrentTxnId() const -> std::string {
  if (txns_.empty()) {
    return "";
  }
  return txns_.begin()->first;
}

auto BusTubStorageEngine::SerializeDatabase(std::vector<char> *out) -> bool {
  if (db_ == nullptr || db_->catalog_ == nullptr || db_->checkpoint_manager_ == nullptr) {
    return false;
  }
  std::vector<char> catalog;
  if (!db_->catalog_->SerializeCheckpoint(&catalog)) {
    return false;
  }
  db_->checkpoint_manager_->BeginCheckpoint();
  std::ifstream input(db_path_, std::ios::binary | std::ios::ate);
  if (!input) {
    db_->checkpoint_manager_->EndCheckpoint();
    return false;
  }
  const auto db_size = static_cast<std::uint64_t>(input.tellg());
  input.seekg(0);
  out->clear();
  out->insert(out->end(), kDatMagic, kDatMagic + sizeof(kDatMagic));
  PutU32(out, 1);
  PutU32(out, static_cast<std::uint32_t>(catalog.size()));
  out->insert(out->end(), catalog.begin(), catalog.end());
  PutU64(out, db_size);
  std::vector<char> buffer(1U << 20U);
  std::uint64_t copied = 0;
  while (copied < db_size) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), db_size - copied));
    input.read(buffer.data(), static_cast<std::streamsize>(want));
    if (input.gcount() != static_cast<std::streamsize>(want)) {
      db_->checkpoint_manager_->EndCheckpoint();
      return false;
    }
    out->insert(out->end(), buffer.data(), buffer.data() + want);
    copied += want;
  }
  db_->checkpoint_manager_->EndCheckpoint();
  return true;
}

auto BusTubStorageEngine::RestoreDatabase(const char *data, std::size_t size) -> bool {
  std::size_t offset = 0;
  std::uint32_t version = 0;
  std::uint32_t catalog_size = 0;
  std::uint64_t db_size = 0;
  if (size < 4 || std::memcmp(data, kDatMagic, 4) != 0) {
    return false;
  }
  offset = 4;
  if (!GetU32(data, size, &offset, &version) || version != 1 || !GetU32(data, size, &offset, &catalog_size) ||
      catalog_size > (1U << 30U) || offset + catalog_size > size) {
    return false;
  }
  const auto *catalog = data + offset;
  offset += catalog_size;
  if (!GetU64(data, size, &offset, &db_size) || offset + db_size != size) {
    return false;
  }
  const auto *db = data + offset;
  return RestoreDatabaseLocked(catalog, catalog_size, db, static_cast<std::size_t>(db_size), nullptr);
}

auto BusTubStorageEngine::SerializeDatabaseToFile(const std::string &path) -> bool {
  if (db_ == nullptr || db_->catalog_ == nullptr || db_->checkpoint_manager_ == nullptr) {
    return false;
  }
  std::vector<char> catalog;
  if (!db_->catalog_->SerializeCheckpoint(&catalog)) {
    return false;
  }
  db_->checkpoint_manager_->BeginCheckpoint();
  std::ifstream input(db_path_, std::ios::binary | std::ios::ate);
  if (!input) {
    db_->checkpoint_manager_->EndCheckpoint();
    return false;
  }
  const auto db_size = static_cast<std::uint64_t>(input.tellg());
  input.seekg(0);
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) {
    db_->checkpoint_manager_->EndCheckpoint();
    return false;
  }
  auto put_u32 = [&output](std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      output.put(static_cast<char>((value >> shift) & 0xFFU));
    }
  };
  auto put_u64 = [&output](std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      output.put(static_cast<char>((value >> shift) & 0xFFU));
    }
  };
  output.write(kDatMagic, 4);
  put_u32(1);
  put_u32(static_cast<std::uint32_t>(catalog.size()));
  output.write(catalog.data(), static_cast<std::streamsize>(catalog.size()));
  put_u64(db_size);
  std::vector<char> buffer(1U << 20U);
  std::uint64_t copied = 0;
  while (copied < db_size) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), db_size - copied));
    input.read(buffer.data(), static_cast<std::streamsize>(want));
    if (input.gcount() != static_cast<std::streamsize>(want)) {
      db_->checkpoint_manager_->EndCheckpoint();
      return false;
    }
    output.write(buffer.data(), static_cast<std::streamsize>(want));
    copied += want;
  }
  db_->checkpoint_manager_->EndCheckpoint();
  return static_cast<bool>(output);
}

auto BusTubStorageEngine::RestoreDatabaseFromFile(const std::string &path) -> bool {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return false;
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
  char magic[4];
  std::uint32_t version = 0;
  std::uint32_t catalog_size = 0;
  std::uint64_t db_size = 0;
  if (!input.read(magic, 4) || std::memcmp(magic, kDatMagic, 4) != 0 || !get_u32(&version) || version != 1 ||
      !get_u32(&catalog_size) || catalog_size > (1U << 30U)) {
    return false;
  }
  std::vector<char> catalog(catalog_size);
  if (catalog_size != 0 && !input.read(catalog.data(), static_cast<std::streamsize>(catalog_size))) {
    return false;
  }
  if (!get_u64(&db_size)) {
    return false;
  }
  AbortAllTxns();
  db_.reset();
  {
    std::ofstream out(db_path_, std::ios::binary | std::ios::trunc);
    if (!out) {
      return false;
    }
    std::vector<char> buffer(1U << 20U);
    std::uint64_t copied = 0;
    while (copied < db_size) {
      const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), db_size - copied));
      input.read(buffer.data(), static_cast<std::streamsize>(want));
      if (input.gcount() != static_cast<std::streamsize>(want)) {
        return false;
      }
      out.write(buffer.data(), static_cast<std::streamsize>(want));
      copied += want;
    }
  }
  db_ = std::make_unique<BusTubInstance>(db_path_);
  db_->EnableManagedTxn();
  std::string error;
  if (!db_->catalog_->RestoreCheckpoint(catalog.data(), catalog.size(), &error)) {
    return false;
  }
  RestoreCommitTsLocked();
  return true;
}

auto BusTubStorageEngine::RestoreLegacyDatabase(const std::vector<char> &catalog, const std::vector<char> &db_bytes,
                                                const std::vector<std::string> &index_ddl) -> bool {
  return RestoreDatabaseLocked(catalog.data(), catalog.size(), db_bytes.data(), db_bytes.size(), &index_ddl);
}

auto BusTubStorageEngine::RestoreDatabaseLocked(const char *catalog, std::size_t catalog_size, const char *db,
                                                std::size_t db_size, const std::vector<std::string> *index_ddl)
    -> bool {
  AbortAllTxns();
  db_.reset();
  {
    std::ofstream out(db_path_, std::ios::binary | std::ios::trunc);
    if (!out) {
      return false;
    }
    if (db_size != 0) {
      out.write(db, static_cast<std::streamsize>(db_size));
    }
  }
  db_ = std::make_unique<BusTubInstance>(db_path_);
  db_->EnableManagedTxn();
  std::string error;
  if (!db_->catalog_->RestoreCheckpoint(catalog, catalog_size, &error)) {
    return false;
  }
  if (index_ddl != nullptr) {
    for (const auto &ddl : *index_ddl) {
      std::ostringstream output;
      SimpleStreamWriter writer(output, true);
      try {
        db_->ExecuteSql(ddl, writer);
      } catch (const std::exception &ex) {
        return false;
      }
    }
  }
  RestoreCommitTsLocked();
  return true;
}

void BusTubStorageEngine::RestoreCommitTsLocked() {
  timestamp_t restored_commit_ts = 0;
  for (const auto &table_name : db_->catalog_->GetTableNames()) {
    auto table = db_->catalog_->GetTable(table_name);
    if (table == nullptr || table->table_ == nullptr) {
      continue;
    }
    auto iterator = table->table_->MakeIterator();
    while (!iterator.IsEnd()) {
      auto [meta, tuple] = iterator.GetTuple();
      (void)tuple;
      if (meta.ts_ > restored_commit_ts) {
        restored_commit_ts = meta.ts_ > 0 ? meta.ts_ : restored_commit_ts;
      }
      ++iterator;
    }
  }
  db_->txn_manager_->last_commit_ts_.store(restored_commit_ts);
}

void BusTubStorageEngine::Reset() {
  AbortAllTxns();
  db_.reset();
  std::error_code error;
  const auto parent = std::filesystem::path(db_path_).parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, error);
  }
  std::filesystem::remove(db_path_, error);
  db_ = std::make_unique<BusTubInstance>(db_path_);
  db_->EnableManagedTxn();
}

}  // namespace bustub::replica
