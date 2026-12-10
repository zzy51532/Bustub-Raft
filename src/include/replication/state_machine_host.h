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
  /** 绑定状态机实例；传 nullptr 表示该节点未装配状态机（HasStateMachine() 为 false）。 */
  explicit StateMachineHost(StateMachine *state_machine) : state_machine_(state_machine) {}

  auto HasStateMachine() const -> bool { return state_machine_ != nullptr; }
  auto Machine() -> StateMachine * { return state_machine_; }

  /** 持锁批量交付已提交日志；未装配状态机时直接返回。 */
  void ApplyBatch(const std::vector<WalEntry> &entries);
  /** 持锁交付一条已提交日志；未装配状态机时静默忽略。 */
  auto Apply(const WalEntry &entry) -> void;

  /** 持锁读状态机；未装配或不支持读时返回 false。 */
  auto Query(const std::string &key, std::string *value) -> bool;

  /** 持锁把当前状态序列化进 state；未装配状态机返回 false。 */
  auto Serialize(std::vector<char> *state) -> bool;
  /** 持锁把状态流式写文件；未装配或实现不支持时返回 false。 */
  auto SerializeToFile(const std::string &path) -> bool;
  /** 持锁用快照内容替换状态；未装配或内容非法返回 false。 */
  auto Restore(const char *data, std::size_t size) -> bool;
  /** 持锁从文件恢复状态；未装配或实现不支持时返回 false。 */
  auto RestoreFromFile(const std::string &path) -> bool;
  /** 持锁清空状态；未装配状态机时无操作。 */
  void Reset();

 private:
  StateMachine *state_machine_{nullptr};
  mutable std::mutex latch_;
};

}  // namespace bustub::replication
