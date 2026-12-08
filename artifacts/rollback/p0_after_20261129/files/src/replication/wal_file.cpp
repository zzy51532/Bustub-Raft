//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_file.cpp
//
// Identification: src/replication/wal_file.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/wal_file.h"

#include <array>
#include <cstring>
#include <utility>

#include "replication/byte_order.h"
#include "replication/file_util.h"
#include "replication/wal_record.h"

namespace bustub::replication {

namespace {

using file::ReadExact;
using file::WriteExact;

}  // namespace

WalFile::WalFile(std::string path) : path_(std::move(path)) {}

WalFile::~WalFile() { Close(); }

auto WalFile::Open(std::string *error) -> bool {
  if (file_ != nullptr) {
    return true;
  }
  file_ = std::fopen(path_.c_str(), "r+b");
  if (file_ == nullptr) {
    file_ = std::fopen(path_.c_str(), "w+b");  // 不存在就创建
  }
  if (file_ == nullptr) {
    if (error != nullptr) {
      *error = "cannot open " + path_;
    }
    return false;
  }
  std::fseek(file_, 0, SEEK_END);
  const long size = std::ftell(file_);
  size_bytes_ = size > 0 ? static_cast<std::uint64_t>(size) : 0;
  return true;
}

void WalFile::Close() {
  if (file_ == nullptr) {
    return;
  }
  std::fclose(file_);
  file_ = nullptr;
}

auto WalFile::Sync() -> bool {
  if (file_ == nullptr) {
    return false;
  }
  fsync_count_++;
  if (std::fflush(file_) != 0) {
    return false;
  }
  return file::SyncFile(file_);
}

auto WalFile::TruncateAt(std::uint64_t offset) -> bool {
  if (file_ == nullptr) {
    return false;
  }
  std::fflush(file_);
  if (!file::TruncateFile(file_, offset)) {
    return false;
  }
  size_bytes_ = offset;
  std::fseek(file_, 0, SEEK_END);
  return true;
}

auto WalFile::Append(const WalEntry &entry, std::string *error) -> bool {
  return AppendBatch(std::vector<WalEntry>{entry}, error);
}

auto WalFile::AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool {
  if (entries.empty()) {
    return true;
  }
  if (file_ == nullptr) {
    if (error != nullptr) {
      *error = "wal file is not open";
    }
    return false;
  }

  // 先把整批记录拼进一个缓冲区：一次 write、一次 fsync。
  std::vector<char> buffer;
  buffer.reserve(entries.size() * (wal::kHeaderBytes + 4));
  for (const auto &entry : entries) {
    std::vector<char> record;
    if (!wal::EncodeRecord(entry, wal::kFormatWal1, &record)) {
      if (error != nullptr) {
        *error = "payload too large";
      }
      return false;
    }
    buffer.insert(buffer.end(), record.begin(), record.end());
  }

  if (!WriteExact(file_, buffer.data(), buffer.size()) || !Sync()) {
    if (error != nullptr) {
      *error = "write/fsync failed for " + path_;
    }
    return false;
  }
  size_bytes_ += buffer.size();
  record_count_ += entries.size();
  last_lsn_ = entries.back().lsn;
  return true;
}

auto WalFile::Reset(std::string *error) -> bool {
  Close();
  std::remove(path_.c_str());
  record_count_ = 0;
  last_lsn_ = INVALID_LSN;
  size_bytes_ = 0;
  return Open(error);
}

auto WalFile::Recover(std::vector<WalEntry> *entries, std::string *error) -> bool {
  if (file_ == nullptr) {
    if (error != nullptr) {
      *error = "wal file is not open";
    }
    return false;
  }
  entries->clear();
  std::fseek(file_, 0, SEEK_SET);

  std::uint64_t offset = 0;
  while (true) {
    std::array<char, wal::kHeaderBytes> header{};
    const std::size_t read_bytes = std::fread(header.data(), 1, header.size(), file_);
    if (read_bytes == 0) {
      break;  // 正好在记录边界结束
    }
    wal::RecordHeader meta;
    if (read_bytes != header.size() || !wal::ParseRecordHeader(header.data(), header.size(), wal::kFormatWal1, &meta)) {
      // 头部只写了一半 / magic/version/长度非法：崩溃现场，截掉。
      if (!TruncateAt(offset)) {
        if (error != nullptr) {
          *error = "truncate failed at " + std::to_string(offset);
        }
        return false;
      }
      break;
    }

    std::vector<char> record(header.begin(), header.end());
    record.resize(wal::RecordBytes(meta));
    if (!ReadExact(file_, record.data() + wal::kHeaderBytes, meta.payload_size + 4)) {
      if (!TruncateAt(offset)) {
        return false;
      }
      break;
    }

    WalEntry entry;
    if (!wal::DecodeRecord(record.data(), record.size(), wal::kFormatWal1, &entry)) {
      if (!TruncateAt(offset)) {  // CRC 不对 = 这条记录没写完或坏了
        return false;
      }
      break;
    }

    offset += record.size();
    entries->push_back(std::move(entry));
  }

  record_count_ = entries->size();
  last_lsn_ = entries->empty() ? INVALID_LSN : entries->back().lsn;
  size_bytes_ = offset;
  std::fseek(file_, 0, SEEK_END);
  return true;
}

auto WalFile::RewindTo(std::size_t records, std::string *error) -> bool {
  if (file_ == nullptr) {
    if (error != nullptr) {
      *error = "wal file is not open";
    }
    return false;
  }
  std::fseek(file_, 0, SEEK_SET);
  std::uint64_t offset = 0;
  std::size_t count = 0;
  lsn_t last_lsn = INVALID_LSN;
  // 只扫描头部（跳过 payload），冲突回退不常见，O(n) 可以接受；CRC 在 Recover 时才校验。
  while (count < records) {
    std::array<char, wal::kHeaderBytes> header{};
    if (std::fread(header.data(), 1, header.size(), file_) != header.size()) {
      if (error != nullptr) {
        *error = "fewer records than requested";
      }
      return false;
    }
    wal::RecordHeader meta;
    if (!wal::ParseRecordHeader(header.data(), header.size(), wal::kFormatWal1, &meta)) {
      if (error != nullptr) {
        *error = "bad record header during rewind";
      }
      return false;
    }
    const long next = std::ftell(file_) + static_cast<long>(meta.payload_size) + 4;
    if (next < 0 || std::fseek(file_, next, SEEK_SET) != 0) {
      if (error != nullptr) {
        *error = "seek failed during rewind";
      }
      return false;
    }
    offset = static_cast<std::uint64_t>(next);
    last_lsn = meta.lsn;
    count++;
  }
  if (!TruncateAt(offset)) {
    if (error != nullptr) {
      *error = "truncate failed during rewind";
    }
    return false;
  }
  record_count_ = count;
  last_lsn_ = last_lsn;
  return true;
}

}  // namespace bustub::replication
