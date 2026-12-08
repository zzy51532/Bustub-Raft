//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_record_test.cpp
//
// Identification: test/recovery/wal_record_test.cpp
//
// C3 回归：记录格式单一实现后，WalFile（'WAL1'）与 WalLog（'WALR'）的字节必须与
// 重构前完全一致。golden fixture 是重构前用旧代码写出的十六进制（term=7、lsn=42、
// payload="hello"），重构后逐字节比对。
//
//===----------------------------------------------------------------------===//

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/wal_record.h"

namespace bustub::replication {

namespace {

auto ToHex(const std::vector<char> &bytes) -> std::string {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const char ch : bytes) {
    const auto value = static_cast<std::uint8_t>(ch);
    out.push_back(kDigits[value >> 4U]);
    out.push_back(kDigits[value & 0x0FU]);
  }
  return out;
}

auto MakeEntry() -> WalEntry {
  WalEntry entry;
  entry.term = 7;
  entry.lsn = 42;
  entry.payload = "hello";
  return entry;
}

}  // namespace

TEST(WalRecordTest, GoldenBytesWal1) {
  std::vector<char> out;
  ASSERT_TRUE(wal::EncodeRecord(MakeEntry(), wal::kFormatWal1, &out));
  EXPECT_EQ(ToHex(out), "57414c3101000000070000002a000000000000000500000068656c6c6fb1713dcc");
}

TEST(WalRecordTest, GoldenBytesWalR) {
  std::vector<char> out;
  ASSERT_TRUE(wal::EncodeRecord(MakeEntry(), wal::kFormatWalR, &out));
  EXPECT_EQ(ToHex(out), "57414c5201000000070000002a000000000000000500000068656c6c6fdb4b6575");
}

TEST(WalRecordTest, DecodeRoundTripAndCorruption) {
  std::vector<char> out;
  ASSERT_TRUE(wal::EncodeRecord(MakeEntry(), wal::kFormatWalR, &out));

  WalEntry decoded;
  ASSERT_TRUE(wal::DecodeRecord(out.data(), out.size(), wal::kFormatWalR, &decoded));
  EXPECT_EQ(decoded.term, 7);
  EXPECT_EQ(decoded.lsn, 42);
  EXPECT_EQ(decoded.payload, "hello");

  // magic 不匹配、payload 被篡改、截断：都必须拒绝。
  EXPECT_FALSE(wal::DecodeRecord(out.data(), out.size(), wal::kFormatWal1, &decoded));
  auto corrupted = out;
  corrupted[wal::kHeaderBytes] = 'x';
  EXPECT_FALSE(wal::DecodeRecord(corrupted.data(), corrupted.size(), wal::kFormatWalR, &decoded));
  EXPECT_FALSE(wal::DecodeRecord(out.data(), out.size() - 1, wal::kFormatWalR, &decoded));

  // payload 超限：编码失败，且不写入。
  WalEntry huge = MakeEntry();
  huge.payload.assign(wal::kMaxPayloadBytes + 1, 'x');
  std::vector<char> huge_out;
  EXPECT_FALSE(wal::EncodeRecord(huge, wal::kFormatWalR, &huge_out));
  EXPECT_TRUE(huge_out.empty());
}

}  // namespace bustub::replication
