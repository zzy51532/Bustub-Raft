//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL command envelope
//===----------------------------------------------------------------------===//

#include "bustub_replica/sql_command.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>

#include "replication/crc32.h"

namespace bustub::replica {
namespace {

constexpr char kMagic[4] = {'S', 'Q', 'L', 'C'};
constexpr std::size_t kHeaderBytes = 4 + 4 + 1 + 1 + 4 + 8 + 4 + 4 + 4;  // magic/version/kind/txn_op/origin/request/txn_len/sql_len/crc

void PutU32(std::string *out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

void PutU64(std::string *out, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

auto GetU32(std::string_view data, std::size_t *offset, std::uint32_t *value) -> bool {
  if (*offset + 4 > data.size()) {
    return false;
  }
  std::uint32_t result = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    result |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[*offset + static_cast<std::size_t>(shift / 8)]))
              << shift;
  }
  *offset += 4;
  *value = result;
  return true;
}

auto GetU64(std::string_view data, std::size_t *offset, std::uint64_t *value) -> bool {
  if (*offset + 8 > data.size()) {
    return false;
  }
  std::uint64_t result = 0;
  for (int shift = 0; shift < 64; shift += 8) {
    result |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(data[*offset + static_cast<std::size_t>(shift / 8)]))
              << shift;
  }
  *offset += 8;
  *value = result;
  return true;
}

}  // namespace

auto SqlCommand::Encode() const -> std::string {
  if (sql.size() > kSqlCommandMaxBytes) {
    return {};
  }
  if (txn_id.size() > 4096) {
    return {};
  }
  std::string out;
  out.reserve(kHeaderBytes + txn_id.size() + sql.size());
  out.append(kMagic, sizeof(kMagic));
  PutU32(&out, version);
  out.push_back(static_cast<char>(kind));
  out.push_back(static_cast<char>(txn_op));
  PutU32(&out, static_cast<std::uint32_t>(origin_node));
  PutU64(&out, request_id);
  PutU32(&out, static_cast<std::uint32_t>(txn_id.size()));
  out.append(txn_id);
  PutU32(&out, static_cast<std::uint32_t>(client_id.size()));
  out.append(client_id);
  std::string crc_input = txn_id;
  crc_input.push_back('\0');
  crc_input.append(sql);
  PutU32(&out, static_cast<std::uint32_t>(sql.size()));
  PutU32(&out, replication::Crc32(crc_input.data(), crc_input.size()));
  out.append(sql);
  return out;
}

auto SqlCommand::Decode(std::string_view data) -> std::optional<SqlCommand> {
  if (data.size() < sizeof(kMagic) + 5 || std::memcmp(data.data(), kMagic, sizeof(kMagic)) != 0) {
    return std::nullopt;
  }
  std::size_t offset = sizeof(kMagic);
  SqlCommand command;
  std::uint32_t version = 0;
  if (!GetU32(data, &offset, &version) || offset >= data.size()) {
    return std::nullopt;
  }
  command.kind = static_cast<SqlCommandKind>(static_cast<std::uint8_t>(data[offset++]));

  // v2: magic | version | kind | origin | request | sql_len | crc | sql
  // (no txn_op / txn_id / client_id). Keep decoding old WAL commands so an
  // upgrade does not fence every replica on replay.
  if (version == 2) {
    std::uint32_t origin = 0;
    std::uint32_t length = 0;
    std::uint32_t crc = 0;
    if (!GetU32(data, &offset, &origin) || !GetU64(data, &offset, &command.request_id) ||
        !GetU32(data, &offset, &length) || !GetU32(data, &offset, &crc) || length > kSqlCommandMaxBytes ||
        offset + length != data.size()) {
      return std::nullopt;
    }
    command.version = 2;
    command.origin_node = static_cast<std::int32_t>(origin);
    command.sql.assign(data.data() + offset, length);
    if (replication::Crc32(command.sql.data(), command.sql.size()) != crc) {
      return std::nullopt;
    }
    return command;
  }

  if (version != kSqlCommandVersion || offset >= data.size()) {
    return std::nullopt;
  }
  command.txn_op = static_cast<SqlTxnOp>(static_cast<std::uint8_t>(data[offset++]));
  std::uint32_t origin = 0;
  std::uint32_t txn_length = 0;
  std::uint32_t length = 0;
  std::uint32_t crc = 0;
  if (!GetU32(data, &offset, &origin) || !GetU64(data, &offset, &command.request_id) ||
      !GetU32(data, &offset, &txn_length) || txn_length > 4096 || offset + txn_length > data.size()) {
    return std::nullopt;
  }
  command.txn_id.assign(data.data() + offset, txn_length);
  offset += txn_length;
  std::uint32_t client_length = 0;
  if (!GetU32(data, &offset, &client_length) || client_length > 4096 || offset + client_length > data.size()) {
    return std::nullopt;
  }
  command.client_id.assign(data.data() + offset, client_length);
  offset += client_length;
  if (!GetU32(data, &offset, &length) || !GetU32(data, &offset, &crc) || length > kSqlCommandMaxBytes ||
      offset + length != data.size()) {
    return std::nullopt;
  }
  command.version = version;
  command.origin_node = static_cast<std::int32_t>(origin);
  command.sql.assign(data.data() + offset, length);
  std::string crc_input = command.txn_id;
  crc_input.push_back('\0');
  crc_input.append(command.sql);
  if (replication::Crc32(crc_input.data(), crc_input.size()) != crc) {
    return std::nullopt;
  }
  return command;
}

auto IsReadOnlySql(std::string_view sql) -> bool {
  std::size_t begin = 0;
  while (begin < sql.size() && std::isspace(static_cast<unsigned char>(sql[begin])) != 0) {
    begin++;
  }
  std::size_t end = begin;
  while (end < sql.size() && std::isalpha(static_cast<unsigned char>(sql[end])) != 0) {
    end++;
  }
  std::string keyword{sql.substr(begin, end - begin)};
  std::transform(keyword.begin(), keyword.end(), keyword.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return keyword == "SELECT" || keyword == "SHOW" || keyword == "EXPLAIN" || keyword == "DESCRIBE" ||
         keyword == "DESC" || keyword == "VALUES" || keyword == "WITH";
}

}  // namespace bustub::replica
