//===----------------------------------------------------------------------===//
//                         State machine host
//===----------------------------------------------------------------------===//

#include "replication/state_machine_host.h"

#include <utility>

namespace bustub::replication {

void StateMachineHost::ApplyBatch(const std::vector<WalEntry> &entries) {
  std::scoped_lock lock(latch_);
  if (state_machine_ == nullptr) {
    return;
  }
  for (const auto &entry : entries) {
    state_machine_->Apply(entry);
  }
}

void StateMachineHost::Apply(const WalEntry &entry) {
  std::scoped_lock lock(latch_);
  if (state_machine_ != nullptr) {
    state_machine_->Apply(entry);
  }
}

auto StateMachineHost::Query(const std::string &key, std::string *value) -> bool {
  std::scoped_lock lock(latch_);
  return state_machine_ != nullptr && state_machine_->Query(key, value);
}

auto StateMachineHost::Serialize(std::vector<char> *state) -> bool {
  std::scoped_lock lock(latch_);
  return state_machine_ != nullptr && state_machine_->Serialize(state);
}

auto StateMachineHost::SerializeToFile(const std::string &path) -> bool {
  std::scoped_lock lock(latch_);
  return state_machine_ != nullptr && state_machine_->SerializeToFile(path);
}

auto StateMachineHost::Restore(const char *data, std::size_t size) -> bool {
  std::scoped_lock lock(latch_);
  return state_machine_ != nullptr && state_machine_->Restore(data, size);
}

auto StateMachineHost::RestoreFromFile(const std::string &path) -> bool {
  std::scoped_lock lock(latch_);
  return state_machine_ != nullptr && state_machine_->RestoreFromFile(path);
}

void StateMachineHost::Reset() {
  std::scoped_lock lock(latch_);
  if (state_machine_ != nullptr) {
    state_machine_->Reset();
  }
}

}  // namespace bustub::replication
