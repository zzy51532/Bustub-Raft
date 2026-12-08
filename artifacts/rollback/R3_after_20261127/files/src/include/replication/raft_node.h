//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_node.h
//
// Identification: src/include/replication/raft_node.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <vector>

#include "replication/log_store.h"
#include "replication/raft_state.h"

namespace bustub::replication {

class HardState;
class StateMachineHost;
class WalStorage;

/**
 * RaftNode 的外部依赖集合：全部是借来的指针（不拥有）。
 *
 * 生命周期约束：被指向的对象必须比 RaftNode 活得久，由上层装配者保证。
 * nullptr 表示该依赖未装配：调用方跳过对应动作，而不是崩溃（与 ReplicaServer 现有语义一致）。
 */
struct RaftDeps {
  /** WAL 落盘后端（replication/wal_storage.h）：日志持久化 / 恢复。 */
  WalStorage *wal_storage{nullptr};
  /** Hard state（term + voted_for）持久化（replication/hard_state.h）：nullptr = 不持久化。 */
  HardState *hard_state{nullptr};
  /** 状态机宿主（replication/state_machine_host.h）：nullptr = 不 Apply 状态机。 */
  StateMachineHost *state_machine_host{nullptr};
};

/**
 * commit 进度的一致性组合：commitIndex 与 "当前任期是否已提交"。
 *
 * AdvanceCommitIndex 输入旧值、返回新值；两个字段必须一起推进，避免调用方只更新其中一个。
 */
struct CommitAdvance {
  int commit_index{0};
  bool current_term_committed{false};
};

/**
 * RaftNode：S2 阶段的骨架 + 纯算法内核。
 *
 * 本阶段只建立三样东西：
 *   1) Raft 状态集合（RaftState / LogStore 引用 / commit 与各 peer 的复制进度 / 借来的依赖指针）；
 *   2) 三个与成员状态无关的纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）；
 *   3) 供后续步骤复用的最小装配 / 观测接口。
 *
 * 明确不做：线程、锁、RPC、WAL 写入、状态机 Apply；不 include tcp_transport.h，也不依赖
 * ReplicaServer。这样纯函数可以独立单测，后续 S4/S5 再把 ReplicaServer 的算法迁进来。
 *
 * 线程 / 锁约定（S2 无锁，先把约定钉在头文件里，迁移时必须保持）：
 *   - 所有字段都应当由未来的唯一 Raft 锁保护；
 *   - 持有该锁时禁止任何 RPC、WAL fsync、StateMachineHost 调用与文件 IO。
 */
class RaftNode {
 public:
  /**
   * 绑定日志：LogStore 是引用，构造后归属不变，且必须比 RaftNode 活得久。
   * deps 里的指针同样只是借用（可以为 nullptr，表示未装配）。
   */
  explicit RaftNode(LogStore &log, RaftDeps deps = {});

  RaftNode(const RaftNode &) = delete;
  auto operator=(const RaftNode &) -> RaftNode & = delete;

  // ===== 纯函数（不读、不写 RaftNode 成员，可直接单测）=====

  /**
   * 多数派已经复制到的最大下标（Raft 论文 §5.3 里 commitIndex 的候选值）。
   *
   * `match_index[peer]` 是各节点已知复制到的下标；本节点的进度取自 `self_last_index`
   * （match_index 里自己不维护进度）。把 n 个值降序排序后取第 n/2 个（0-based）：
   * 有 n - n/2 = ceil(n/2) 个节点 >= 它，也就是多数派都复制到了这个下标。
   *
   * 契约：`node_id` 在 [0, match_index.size()) 内（与 ReplicaServer 的节点 id 约定一致）。
   * 特例：`match_index` 为空（n == 0）时返回 `self_last_index`，等价于单节点自己就是多数派。
   */
  static auto MajorityIndex(int node_id, int self_last_index, const std::vector<int> &match_index) -> int;

  /**
   * 依据多数派候选下标推进 commit（Raft 论文 §5.4.2：只能提交当前任期的条目）。
   *
   * 算法与 ReplicaServer::AdvanceCommitLocked 一致：
   *   1) 从 candidate 往下扫描，找到第一条 term == current_term 的条目就推进 commit；
   *   2) 若 commit 严格大于 base 且该下标 term == current_term，则 current_term_committed = true。
   * 第二段只置真、不清零（清零由降级 / 重新选举路径负责），输入 progress 原样带到输出。
   *
   * 边界：candidate 可能因 follower 回包 match 虚高而超过本地日志末尾，此时把扫描起点夹到
   * lastIndex，避免 TermAt() 越界；正常输入（candidate <= lastIndex）下与原子实现等价。
   */
  static auto AdvanceCommitIndex(const LogStore &log, int current_term, int candidate, CommitAdvance progress)
      -> CommitAdvance;

  /**
   * 计算新的选举 deadline：`now + uniform[election_timeout + id*47, 2*election_timeout + id*47]`。
   *
   * 用线程局部 RNG，语义与 ReplicaServer::ResetElectionDeadlineLocked 相同。每个节点带
   * `id * 47ms` 的固定偏置：某些平台上 std::random_device 会退化成常量，纯随机区间可能让
   * 两个节点拿到同一个超时、一直同票分裂（Windows 上踩过）；固定偏置保证不同节点的区间错开。
   *
   * 非法配置（timeout <= 0、node_id < 0）退化为最小合法区间 / 零偏置，避免
   * uniform_int_distribution(low > high) 的未定义行为。
   */
  static auto ResetElectionDeadline(std::chrono::steady_clock::time_point now, int node_id, int election_timeout_ms)
      -> std::chrono::steady_clock::time_point;

  // ===== 最小装配 / 观测（S2 骨架；后续步骤替换为完整接口）=====

  auto State() -> RaftState &;
  auto State() const -> const RaftState &;

  /** 本节点绑定的日志（引用）；日志内容由上层写入 / 恢复。 */
  auto Log() -> LogStore &;
  auto Log() const -> const LogStore &;

  auto Deps() -> RaftDeps &;
  auto Deps() const -> const RaftDeps &;

  auto CommitIndex() const -> int;
  auto LastApplied() const -> int;
  auto NextIndex() const -> const std::vector<int> &;
  auto MatchIndex() const -> const std::vector<int> &;
  auto LastAck() const -> const std::vector<std::chrono::steady_clock::time_point> &;

  void SetCommitIndex(int index);
  void SetLastApplied(int index);

  /**
   * 按集群规模 n 初始化 per-peer 进度容器（下标 = 节点 id）。
   * next = lastIndex + 1、match = 0、last_ack = now，与 ReplicaServer::SetClusterPorts 的初值一致。
   */
  void SetClusterSize(int size);

 private:
  /** role / currentTerm / votedFor / leaderId 的唯一真相（S1 已收敛到 RaftState）。 */
  RaftState state_;
  /** 逻辑下标从 1 开始、支持前缀压缩的日志。引用：由上层（未来 RaftNode 的拥有者）持有。 */
  LogStore &log_;
  /** 已知被多数派复制的最大下标。 */
  int commit_index_{0};
  /** 已经 Apply 到状态机的最后下标。 */
  int last_applied_{0};
  /** 各 peer 下一次 AppendEntries 的起点（下标 = 节点 id）。 */
  std::vector<int> next_index_;
  /** 各 peer 已知复制到的下标（下标 = 节点 id）。 */
  std::vector<int> match_index_;
  /** 各 peer 最近一次成功通信的时间（check quorum / lease 用；下标 = 节点 id）。 */
  std::vector<std::chrono::steady_clock::time_point> last_ack_;
  /** 借来的依赖指针（非拥有）；生命周期见 RaftDeps 注释。 */
  RaftDeps deps_;
};

}  // namespace bustub::replication
