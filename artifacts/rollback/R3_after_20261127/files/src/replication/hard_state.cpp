//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hard_state.cpp
//
// Identification: src/replication/hard_state.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/hard_state.h"

#include <array>
#include <cstdio>
#include <cstring>

#include "replication/byte_order.h"
#include "replication/crc32.h"
#include "replication/file_util.h"

namespace bustub::replication {

namespace {

constexpr uint32_t kMagic = 0x31545348;  // 小端字节：'H' 'S' 'T' '1'
constexpr uint8_t kVersion = 1;
constexpr std::size_t kBytes = 20;  // magic4 + version1 + reserved3 + term4 + voted_for4 + crc4

using bytes::GetU32;
using bytes::PutU32;

}  // namespace

HardState::HardState(std::string path) : path_(std::move(path)) {}

auto HardState::Load(std::string *error) -> bool {
  std::FILE *file = std::fopen(path_.c_str(), "rb");
  if (file == nullptr) {
    term_ = 0;
    voted_for_ = -1;
    return true;  // 文件不存在 = 全新节点
  }
  std::array<char, kBytes> buffer{};
  const std::size_t read_bytes = std::fread(buffer.data(), 1, buffer.size(), file);
  std::fclose(file);
  if (read_bytes == 0) {
    term_ = 0;
    voted_for_ = -1;
    return true;
  }
  if (read_bytes != buffer.size() || GetU32(buffer.data(), 0) != kMagic ||
      static_cast<uint8_t>(buffer[4]) != kVersion || Crc32(buffer.data(), 16) != GetU32(buffer.data(), 16)) {
    if (error != nullptr) {
      *error = "corrupted hard state: " + path_;
    }
    return false;
  }
  term_ = static_cast<int>(GetU32(buffer.data(), 8));
  voted_for_ = static_cast<int>(GetU32(buffer.data(), 12));
  return true;
}

auto HardState::Save(int term, int voted_for, std::string *error) -> bool {
  std::array<char, kBytes> buffer{};
  PutU32(buffer.data(), 0, kMagic);
  buffer[4] = static_cast<char>(kVersion);
  PutU32(buffer.data(), 8, static_cast<uint32_t>(term));
  PutU32(buffer.data(), 12, static_cast<uint32_t>(voted_for));
  PutU32(buffer.data(), 16, Crc32(buffer.data(), 16));  // CRC 覆盖前 16 字节

  if (!file::WriteFileAtomic(path_, buffer.data(), buffer.size())) {
    if (error != nullptr) {
      *error = "cannot persist hard state: " + path_;
    }
    return false;
  }

  term_ = term;
  voted_for_ = voted_for;
  return true;
}

}  // namespace bustub::replication
