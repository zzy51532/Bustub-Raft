//===----------------------------------------------------------------------===//
//                    Raft state (single source of truth)
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>

#include "replication/raft_types.h"

namespace bustub::replication {

/**
 * Raft 的纯状态集合（role / currentTerm / votedFor / leaderId）。
 *
 * 本类已是 ReplicaServer 这四个状态的唯一真相：S1 单一真相化后，ReplicaServer
 * 不再保留 role_/current_term_/voted_for_/leader_id_ 字段副本，读写都走这里的
 * 访问器/Setter（读路径用 getter，写路径用 Setter 或 StepDown）。
 *
 * 约定：
 *   - 本类不加锁、不做 IO；调用方（ReplicaServer）必须在持有自身 latch 时读写，
 *     否则 "读 term" 和 "读 vote" 之间可能被别的线程插入，拿到不一致的组合。
 *   - 默认值就是 Raft Figure 2 的初始状态：FOLLOWER、term=0、没投过票、没有 leader。
 */
class RaftState {
 public:
  /**
   * PersistHardState 用的只读快照：论文 Figure 2 要求落盘的 currentTerm + votedFor。
   *
   * 必须返回值拷贝：PersistHardStateLocked 拿到快照后可以安全地走 fsync，
   * 即使期间状态又被推进，也不会写出 "新 term 配旧 vote" 的撕裂组合。
   */
  struct HardStateSnapshot {
    /** 快照时刻的 currentTerm。 */
    int current_term{0};
    /** 快照时刻的 votedFor；-1 表示该任期还没投票。 */
    int voted_for{-1};
  };

  auto RoleValue() const -> Role { return role_; }
  auto CurrentTerm() const -> int { return current_term_; }
  auto VotedFor() const -> int { return voted_for_; }
  auto LeaderId() const -> int { return leader_id_; }

  /**
   * 一次取回 (currentTerm, votedFor) 的只读快照。
   *
   * PersistHardStateLocked 直接把它交给 HardState::Save(snapshot.current_term,
   * snapshot.voted_for, error)，避免分两次读 getter 时被并发推进打断。
   */
  auto SnapshotHardState() const -> HardStateSnapshot { return {current_term_, voted_for_}; }

  void SetRole(Role role) { role_ = role; }
  void SetCurrentTerm(int term) { current_term_ = term; }
  void SetVotedFor(int voted_for) { voted_for_ = voted_for; }
  void SetLeaderId(int leader_id) { leader_id_ = leader_id; }

  /**
   * 收到更高 term 时的标准降级：变 follower、清掉本任期投票、记录新 term 与 leader。
   *
   * 只改内存；是否/何时落盘由调用方决定——投票、心跳失败等路径必须先
   * PersistHardStateLocked 成功，才允许把回复发出去。
   */
  void StepDown(int term, int leader_id) {
    current_term_ = term;
    voted_for_ = -1;
    role_ = Role::FOLLOWER;
    leader_id_ = leader_id;
  }

 private:
  Role role_{Role::FOLLOWER};
  int current_term_{0};
  int voted_for_{-1};
  int leader_id_{-1};
};

}  // namespace bustub::replication
