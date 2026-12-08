//===----------------------------------------------------------------------===//
//                         State machine host
//===----------------------------------------------------------------------===//

#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "replication/state_machine.h"

namespace bustub::replication {

/**
 * StateMachineHost 统一 Apply / Snapshot / Restore 的锁。
 *
 * ApplyCommitted 与 TakeSnapshot 必须互斥：快照只能拍在某个确定下标的完整状态。
 * 如果把锁拆给 RaftNode 和 SnapshotService 各自持有，就会出现“快照读到半批 apply”。
 */
class StateMachineHost {
 public:
  explicit StateMachineHost(StateMachine *state_machine) : state_machine_(state_machine) {}

  auto HasStateMachine() const -> bool { return state_machine_ != nullptr; }
  auto Machine() -> StateMachine * { return state_machine_; }

  void ApplyBatch(const std::vector<WalEntry> &entries);
  auto Apply(const WalEntry &entry) -> void;

  auto Query(const std::string &key, std::string *value) -> bool;

  auto Serialize(std::vector<char> *state) -> bool;
  auto SerializeToFile(const std::string &path) -> bool;
  auto Restore(const char *data, std::size_t size) -> bool;
  auto RestoreFromFile(const std::string &path) -> bool;
  void Reset();

 private:
  StateMachine *state_machine_{nullptr};
  mutable std::mutex latch_;
};

}  // namespace bustub::replication
