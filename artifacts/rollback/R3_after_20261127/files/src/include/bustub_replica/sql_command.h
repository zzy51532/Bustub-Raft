//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL command envelope
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace bustub::replica {

inline constexpr std::uint32_t kSqlCommandVersion = 3;
inline constexpr std::size_t kSqlCommandMaxBytes = 4U * 1024U * 1024U;

/**
 * 一条被 Raft 复制的 SQL 命令。
 *
 * 这是 Phase 0 的“日志格式”最小版本：命令级复制，而不是复制 SQL 文本之外的
 * 优化器/执行器行为。payload 是自描述的定长头 + SQL 字节 + CRC。
 */
enum class SqlCommandKind : std::uint8_t {
  kSql = 1,
  kFence = 2,
};

enum class SqlTxnOp : std::uint8_t {
  kNone = 0,
  kBegin = 1,
  kCommit = 2,
  kAbort = 3,
};

struct SqlCommand {
  std::uint32_t version{kSqlCommandVersion};
  SqlCommandKind kind{SqlCommandKind::kSql};
  std::int32_t origin_node{0};
  std::uint64_t request_id{0};
  SqlTxnOp txn_op{SqlTxnOp::kNone};
  std::string txn_id;
  std::string client_id;
  std::string sql;  // kSql: SQL; kFence: reason

  auto Encode() const -> std::string;
  static auto Decode(std::string_view data) -> std::optional<SqlCommand>;
};

/** 判断一条 SQL 是否只读（只读命令不进入 Raft 日志，直接本地执行）。 */
auto IsReadOnlySql(std::string_view sql) -> bool;

}  // namespace bustub::replica
