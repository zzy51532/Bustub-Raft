//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_record.cpp
//
// Identification: src/replication/wal_record.cpp
//
//===----------------------------------------------------------------------===//

#include "replication/wal_record.h"

#include <cstring>

#include "replication/byte_order.h"
#include "replication/crc32.h"

namespace bustub::replication::wal {

auto EncodeRecord(const WalEntry &entry, RecordFormat format, std::vector<char> *out) -> bool {
  if (entry.payload.size() > kMaxPayloadBytes) {
    return false;
  }
  const auto start = out->size();
  out->resize(start + kHeaderBytes + entry.payload.size() + 4);
  char *buffer = out->data() + start;

  bytes::PutU32(buffer, 0, format.magic);
  buffer[4] = static_cast<char>(format.version);
  // reserved [5..7] 保持 0（resize 不保证清零，显式写）。
  buffer[5] = 0;
  buffer[6] = 0;
  buffer[7] = 0;
  bytes::PutU32(buffer, 8, static_cast<std::uint32_t>(entry.term));
  bytes::PutU64(buffer, 12, static_cast<std::uint64_t>(entry.lsn));
  bytes::PutU32(buffer, 20, static_cast<std::uint32_t>(entry.payload.size()));
  if (!entry.payload.empty()) {
    std::memcpy(buffer + kHeaderBytes, entry.payload.data(), entry.payload.size());
  }
  const auto record_bytes = kHeaderBytes + entry.payload.size();
  bytes::PutU32(buffer, record_bytes, Crc32(buffer, record_bytes));
  return true;
}

auto ParseRecordHeader(const char *data, std::size_t size, RecordFormat format, RecordHeader *header) -> bool {
  if (size < kHeaderBytes) {
    return false;
  }
  if (bytes::GetU32(data, 0) != format.magic || static_cast<std::uint8_t>(data[4]) != format.version) {
    return false;
  }
  const auto payload_size = bytes::GetU32(data, 20);
  if (payload_size > kMaxPayloadBytes) {
    return false;
  }
  header->term = static_cast<int>(bytes::GetU32(data, 8));
  header->lsn = static_cast<lsn_t>(bytes::GetU64(data, 12));
  header->payload_size = payload_size;
  return true;
}

auto DecodeRecord(const char *data, std::size_t size, RecordFormat format, WalEntry *entry) -> bool {
  RecordHeader header;
  if (!ParseRecordHeader(data, size, format, &header)) {
    return false;
  }
  const auto total = RecordBytes(header);
  if (size < total) {
    return false;
  }
  const auto record_bytes = total - 4;
  if (Crc32(data, record_bytes) != bytes::GetU32(data, record_bytes)) {
    return false;
  }
  entry->term = header.term;
  entry->lsn = header.lsn;
  entry->payload.assign(data + kHeaderBytes, data + kHeaderBytes + header.payload_size);
  return true;
}

}  // namespace bustub::replication::wal
