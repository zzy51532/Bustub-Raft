//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crc32.h
//
// Identification: src/include/replication/crc32.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>

namespace bustub::replication {

/**
 * CRC32 (IEEE 802.3)。按位实现，足够小、足够快——落盘的瓶颈在 fsync，不在 CRC。
 * 用 inline 是为了让 wal_file / hard_state 共享同一份实现，避免两份多项式写岔。
 */
inline auto Crc32(const char *data, std::size_t length) -> uint32_t {
  uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t i = 0; i < length; ++i) {
    crc ^= static_cast<uint8_t>(data[i]);
    for (int bit = 0; bit < 8; ++bit) {
      const uint32_t mask = static_cast<uint32_t>(-(static_cast<int32_t>(crc & 1U)));
      crc = (crc >> 1U) ^ (0xEDB88320U & mask);
    }
  }
  return ~crc;
}

}  // namespace bustub::replication
