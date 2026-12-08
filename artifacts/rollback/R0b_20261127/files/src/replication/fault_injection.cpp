//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// fault_injection.cpp
//
// Identification: src/replication/fault_injection.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/fault_injection.h"

#include <cstdlib>

namespace bustub::replication {

auto FaultyWalStorage::Append(const WalEntry &entry, std::string *error) -> bool {
  return AppendBatch(std::vector<WalEntry>{entry}, error);
}

auto FaultyWalStorage::AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool {
  append_calls_++;
  if (plan_.crash_before_append_at > 0 && append_calls_ == plan_.crash_before_append_at) {
    std::_Exit(9);  // 模拟掉电：不 flush、不析构、不 close
  }
  if (plan_.fail_append_at > 0 && append_calls_ == plan_.fail_append_at) {
    injected_failures_++;
    if (error != nullptr) {
      *error = "injected append failure";
    }
    return false;
  }
  const bool ok = inner_->AppendBatch(entries, error);
  if (plan_.crash_after_append_at > 0 && append_calls_ == plan_.crash_after_append_at) {
    std::_Exit(9);  // 记录已经 fsync：恢复后它必须还在
  }
  return ok;
}

auto FaultyWalStorage::Recover(std::vector<WalEntry> *entries, std::string *error) -> bool {
  recover_calls_++;
  if (plan_.fail_recover_at > 0 && recover_calls_ == plan_.fail_recover_at) {
    injected_failures_++;
    if (error != nullptr) {
      *error = "injected recover failure";
    }
    return false;
  }
  return inner_->Recover(entries, error);
}

auto FaultyWalStorage::RewindTo(std::size_t records, std::string *error) -> bool {
  rewind_calls_++;
  if (plan_.fail_rewind_at > 0 && rewind_calls_ == plan_.fail_rewind_at) {
    injected_failures_++;
    if (error != nullptr) {
      *error = "injected rewind failure";
    }
    return false;
  }
  return inner_->RewindTo(records, error);
}

auto FaultyWalStorage::Reset(std::string *error) -> bool {
  reset_calls_++;
  if (plan_.fail_reset_at > 0 && reset_calls_ == plan_.fail_reset_at) {
    injected_failures_++;
    if (error != nullptr) {
      *error = "injected reset failure";
    }
    return false;
  }
  return inner_->Reset(error);
}

}  // namespace bustub::replication
