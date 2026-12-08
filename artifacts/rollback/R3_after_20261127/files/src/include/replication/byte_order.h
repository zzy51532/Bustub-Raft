//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// byte_order.h
//
// Identification: src/include/replication/byte_order.h
//
// 所有落盘/线协议共用的小端编解码。之前 wal_file/wal_log/snapshot_file/hard_state
// 各自手写了一份 PutU32/GetU32（共 4 份）、PutU64/GetU64（共 3 份），行为完全一致；
// 这里收敛成唯一实现，避免“改一处漏一处”的格式事故。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>

namespace bustub::replication::bytes {

/** 从 buffer[offset] 读 4 字节小端。调用方保证越界检查由上层完成。 */
inline auto GetU32(const char *buffer, std::size_t offset) -> std::uint32_t {
  std::uint32_t value = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(buffer[offset + static_cast<std::size_t>(shift / 8)]))
             << shift;
  }
  return value;
}

/** 从 buffer[offset] 读 8 字节小端。 */
inline auto GetU64(const char *buffer, std::size_t offset) -> std::uint64_t {
  std::uint64_t value = 0;
  for (int shift = 0; shift < 64; shift += 8) {
    value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(buffer[offset + static_cast<std::size_t>(shift / 8)]))
             << shift;
  }
  return value;
}

/** 把 value 以小端写进 buffer[offset..offset+4)。 */
inline void PutU32(char *buffer, std::size_t offset, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    buffer[offset + static_cast<std::size_t>(shift / 8)] = static_cast<char>((value >> shift) & 0xFFU);
  }
}

/** 把 value 以小端写进 buffer[offset..offset+8)。 */
inline void PutU64(char *buffer, std::size_t offset, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    buffer[offset + static_cast<std::size_t>(shift / 8)] = static_cast<char>((value >> shift) & 0xFFU);
  }
}

}  // namespace bustub::replication::bytes
