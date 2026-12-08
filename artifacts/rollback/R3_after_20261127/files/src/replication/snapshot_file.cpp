//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_file.cpp
//
// Identification: src/replication/snapshot_file.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/snapshot_file.h"

#include <array>
#include <cstdio>
#include <cstring>

#include "replication/byte_order.h"
#include "replication/crc32.h"
#include "replication/file_util.h"

namespace bustub::replication {

namespace {

constexpr uint32_t kMagic = 0x31504E53;  // 小端：'S' 'N' 'P' '1'
constexpr uint8_t kVersion = 1;
constexpr std::size_t kHeaderBytes = 20;  // magic4 + version1 + reserved3 + last_index4 + last_term4 + count4
constexpr uint32_t kMaxEntries = 1000000;
constexpr uint32_t kMaxPayloadBytes = 1U * 1024U * 1024U;

using bytes::GetU32;
using bytes::GetU64;
using bytes::PutU32;
using bytes::PutU64;

}  // namespace

SnapshotFile::SnapshotFile(std::string path) : path_(std::move(path)) {}

auto SnapshotFile::Exists() const -> bool {
  std::FILE *file = std::fopen(path_.c_str(), "rb");
  if (file == nullptr) {
    return false;
  }
  std::fclose(file);
  return true;
}

auto SnapshotFile::Write(int last_index, int last_term, const std::vector<WalEntry> &entries, std::string *error)
    -> bool {
  if (entries.size() > kMaxEntries) {
    if (error != nullptr) {
      *error = "snapshot too large";
    }
    return false;
  }

  std::vector<char> buffer;
  std::array<char, kHeaderBytes> header{};
  PutU32(header.data(), 0, kMagic);
  header[4] = static_cast<char>(kVersion);
  PutU32(header.data(), 8, static_cast<uint32_t>(last_index));
  PutU32(header.data(), 12, static_cast<uint32_t>(last_term));
  PutU32(header.data(), 16, static_cast<uint32_t>(entries.size()));
  buffer.insert(buffer.end(), header.begin(), header.end());

  for (const auto &entry : entries) {
    if (entry.payload.size() > kMaxPayloadBytes) {
      if (error != nullptr) {
        *error = "snapshot payload too large";
      }
      return false;
    }
    std::array<char, 16> entry_header{};  // term4 + lsn8 + len4
    PutU32(entry_header.data(), 0, static_cast<uint32_t>(entry.term));
    PutU64(entry_header.data(), 4, static_cast<uint64_t>(entry.lsn));
    PutU32(entry_header.data(), 12, static_cast<uint32_t>(entry.payload.size()));
    buffer.insert(buffer.end(), entry_header.begin(), entry_header.end());
    buffer.insert(buffer.end(), entry.payload.begin(), entry.payload.end());
  }
  std::array<char, 4> crc_bytes{};
  PutU32(crc_bytes.data(), 0, Crc32(buffer.data(), buffer.size()));
  buffer.insert(buffer.end(), crc_bytes.begin(), crc_bytes.end());

  if (!file::WriteFileAtomic(path_, buffer.data(), buffer.size())) {
    if (error != nullptr) {
      *error = "write/fsync/rename failed: " + path_;
    }
    return false;
  }
  return true;
}

auto SnapshotFile::Read(int *last_index, int *last_term, std::vector<WalEntry> *entries, std::string *error) -> bool {
  std::FILE *file = std::fopen(path_.c_str(), "rb");
  if (file == nullptr) {
    if (error != nullptr) {
      *error = "cannot open " + path_;
    }
    return false;
  }
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size < static_cast<long>(kHeaderBytes + 4)) {
    std::fclose(file);
    if (error != nullptr) {
      *error = "snapshot truncated";
    }
    return false;
  }
  std::vector<char> buffer(static_cast<std::size_t>(size));
  const std::size_t read_bytes = std::fread(buffer.data(), 1, buffer.size(), file);
  std::fclose(file);
  if (read_bytes != buffer.size()) {
    if (error != nullptr) {
      *error = "short read";
    }
    return false;
  }
  if (GetU32(buffer.data(), 0) != kMagic || static_cast<uint8_t>(buffer[4]) != kVersion) {
    if (error != nullptr) {
      *error = "bad snapshot magic/version";
    }
    return false;
  }
  const auto crc_expected = GetU32(buffer.data(), buffer.size() - 4);
  if (Crc32(buffer.data(), buffer.size() - 4) != crc_expected) {
    if (error != nullptr) {
      *error = "snapshot crc mismatch";
    }
    return false;
  }

  *last_index = static_cast<int>(GetU32(buffer.data(), 8));
  *last_term = static_cast<int>(GetU32(buffer.data(), 12));
  const auto count = GetU32(buffer.data(), 16);
  if (count > kMaxEntries) {
    return false;
  }
  entries->clear();
  entries->reserve(count);
  std::size_t offset = kHeaderBytes;
  for (uint32_t i = 0; i < count; i++) {
    if (offset + 16 > buffer.size() - 4) {
      return false;
    }
    WalEntry entry;
    entry.term = static_cast<int>(GetU32(buffer.data(), offset));
    entry.lsn = static_cast<lsn_t>(GetU64(buffer.data(), offset + 4));
    const auto payload_length = GetU32(buffer.data(), offset + 12);
    offset += 16;
    if (payload_length > kMaxPayloadBytes || offset + payload_length > buffer.size() - 4) {
      return false;
    }
    entry.payload.assign(buffer.data() + offset, payload_length);
    offset += payload_length;
    entries->push_back(std::move(entry));
  }
  return true;
}

}  // namespace bustub::replication
