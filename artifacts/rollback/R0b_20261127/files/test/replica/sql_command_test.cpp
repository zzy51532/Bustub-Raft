#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "bustub_replica/sql_command.h"
#include "replication/crc32.h"

namespace bustub::replica {

TEST(SqlCommandTest, RoundTrip) {
  SqlCommand command;
  command.origin_node = 3;
  command.request_id = 42;
  command.sql = "INSERT INTO t VALUES (1, 10);";

  const auto encoded = command.Encode();
  ASSERT_FALSE(encoded.empty());

  const auto decoded = SqlCommand::Decode(encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->origin_node, 3);
  EXPECT_EQ(decoded->request_id, 42U);
  EXPECT_EQ(decoded->sql, command.sql);
}

TEST(SqlCommandTest, DecodesV2LegacyCommand) {
  auto put_u32 = [](std::string *out, std::uint32_t v) {
    for (int shift = 0; shift < 32; shift += 8) {
      out->push_back(static_cast<char>((v >> shift) & 0xFFU));
    }
  };
  auto put_u64 = [](std::string *out, std::uint64_t v) {
    for (int shift = 0; shift < 64; shift += 8) {
      out->push_back(static_cast<char>((v >> shift) & 0xFFU));
    }
  };
  const std::string sql = "CREATE TABLE t(id INT);";
  std::string legacy = "SQLC";
  put_u32(&legacy, 2);
  legacy.push_back(static_cast<char>(SqlCommandKind::kSql));
  put_u32(&legacy, 7);
  put_u64(&legacy, 99);
  put_u32(&legacy, static_cast<std::uint32_t>(sql.size()));
  put_u32(&legacy, replication::Crc32(sql.data(), sql.size()));
  legacy.append(sql);

  const auto decoded = SqlCommand::Decode(legacy);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->version, 2U);
  EXPECT_EQ(decoded->origin_node, 7);
  EXPECT_EQ(decoded->request_id, 99U);
  EXPECT_EQ(decoded->sql, sql);
  EXPECT_EQ(decoded->txn_op, SqlTxnOp::kNone);
}

TEST(SqlCommandTest, RejectsCorruption) {
  SqlCommand command;
  command.origin_node = 0;
  command.request_id = 1;
  command.sql = "CREATE TABLE t(id INT);";
  auto encoded = command.Encode();
  ASSERT_GT(encoded.size(), 4U);
  encoded.back() = '!';
  EXPECT_FALSE(SqlCommand::Decode(encoded).has_value());
}

TEST(SqlCommandTest, RejectsTruncated) {
  SqlCommand command;
  command.sql = "SELECT 1;";
  auto encoded = command.Encode();
  encoded.resize(encoded.size() - 1);
  EXPECT_FALSE(SqlCommand::Decode(encoded).has_value());
}

TEST(SqlCommandTest, ReadOnlyDetection) {
  EXPECT_TRUE(IsReadOnlySql("SELECT * FROM t;"));
  EXPECT_TRUE(IsReadOnlySql("  show tables;"));
  EXPECT_TRUE(IsReadOnlySql("EXPLAIN SELECT 1;"));
  EXPECT_FALSE(IsReadOnlySql("INSERT INTO t VALUES (1);"));
  EXPECT_FALSE(IsReadOnlySql("CREATE TABLE t(id INT);"));
}

}  // namespace bustub::replica
