//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_record.h
//
// Identification: src/include/replication/wal_record.h
//
// 记录格式的单一实现。之前 WalFile（magic 'WAL1'）与 WalLog（magic 'WALR'）各自手写
// 一套 24B 头 + payload + CRC 的编码/解析/校验；两者布局相同、magic 不同。
// 这里把“布局”收敛到一处，用 RecordFormat 参数区分两种 magic，磁盘字节完全不变。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "replication/wal_entry.h"

namespace bustub::replication::wal {

inline constexpr std::size_t kHeaderBytes = 24;  // magic4 + version1 + reserved3 + term4 + lsn8 + len4
inline constexpr std::uint32_t kMaxPayloadBytes = 1U * 1024U * 1024U;

/** 两套 WAL 各自的记录格式（magic 不同，其余字节布局相同）。 */
struct RecordFormat {
  std::uint32_t magic;
  std::uint8_t version;
};

inline constexpr RecordFormat kFormatWal1{0x314C4157, 1};  // WalFile 现行格式（'WAL1'）
inline constexpr RecordFormat kFormatWalR{0x524C4157, 1};  // WalLog 现行格式（'WALR'）

struct RecordHeader {
  int term{0};
  lsn_t lsn{INVALID_LSN};
  std::uint32_t payload_size{0};
};

inline auto RecordBytes(const RecordHeader &header) -> std::size_t {
  return kHeaderBytes + static_cast<std::size_t>(header.payload_size) + 4;
}

/**
 * 把一条记录（头 + payload + CRC）**追加**到 out 末尾。
 * payload 超限返回 false；out 可能已被写入部分内容，调用方应按“整批失败”处理。
 */
auto EncodeRecord(const WalEntry &entry, RecordFormat format, std::vector<char> *out) -> bool;

/** 只解析 24B 头；magic/version/payload 长度非法返回 false。 */
auto ParseRecordHeader(const char *data, std::size_t size, RecordFormat format, RecordHeader *header) -> bool;

/** 解析完整记录（头 + payload + CRC），校验 CRC 后填充 entry。 */
auto DecodeRecord(const char *data, std::size_t size, RecordFormat format, WalEntry *entry) -> bool;

}  // namespace bustub::replication::wal
