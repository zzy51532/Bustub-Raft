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

#include <atomic>  // NOLINT
#include <chrono>
#include <mutex>   // NOLINT
#include <thread>  // NOLINT
#include <vector>

#include "replication/log_store.h"
#include "replication/metrics.h"
#include "replication/raft_state.h"

namespace bustub::replication {

class HardState;
class RaftTransport;
class ReplicaServer;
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
 * Raft 状态集合：Raft 状态 / 唯一 Raft 锁 / Raft 指标对象的唯一宿主。
 *
 * 演进路径（doc12 §4a / §4b）：
 *   - S4a：把散落在 ReplicaServer 里的字段按**原名字、原类型、原初值**收进本结构，
 *     ReplicaServer 以 `raft_core_.x` 前缀继续读写同一份内存，方法体与控制流零变化；
 *   - S4b：定义与实例都搬进 RaftNode（`RaftNode::core_`），ReplicaServer 只持
 *     `RaftCore &raft_core_` 引用别名绑定它——全仓仍然只有一份状态、一支互斥量对象。
 *
 * 单锁不变量（doc15 C15-1）：
 *   - 全仓只有一把保护 RaftState 的锁：本结构的 latch_，它就是原来的
 *     `ReplicaServer::latch_`（同一个 mutex 对象，不存在"新锁 + 旧锁"并存窗口）；
 *   - apply_latch_ / apply_mutex_ / log_append_latch_ 的分工与偏序见 tcp_transport.h
 *     顶部 C15-2；字段名与搬迁前 ReplicaServer 成员完全一致，替换完整性靠编译器验证。
 *
 * 不进入本结构：网络、装配、SQL、生命周期字段仍留在 ReplicaServer；S4b 只搬状态 / 锁 /
 * 指标对象，不搬方法体、不搬线程所有权（raft_thread_ 的启停仍由 ReplicaServer 调用）。
 */
struct RaftCore {
  /** 唯一 Raft 锁（doc15 C15-1）：保护下面所有非原子字段；获取点全在 ReplicaServer 方法里。 */
  std::mutex latch_;
  /** 逻辑下标从 1 开始；安装快照后 base_index_ 之前的条目不占内存。 */
  LogStore log_;
  int commit_index_{0};

  /**
   * 串行化整条 AppendEntries（follower 只有一个 leader）。
   *
   * R-SNAP-01 起也串行化 v1/v2 快照安装（InstallSnapshot / InstallSnapshotChunk，见 cpp 注释）：
   * 安装快照与 Apply() 改写的是同一份 log_/commit_index_/last_applied_/状态机，必须互斥。
   * 锁序：apply_latch_ → apply_mutex_ → latch_ → StateMachineHost::latch_；快照安装路径为
   * apply_latch_ → snapshot_stage_latch_ → latch_（没有任何反向路径）。
   */
  std::mutex apply_latch_;
  /**
   * P0-2：leader 侧 "log_.Append + wal_writer_->Append" 的顺序临界区。
   *
   * WAL 记录不带 Raft index（恢复时下标 = base_index + 文件中的物理顺序），
   * 而 WalWriter 只保证"按入队顺序落盘"。两个并发 Propose 若各自在 latch_ 里
   * 拿到 index 5/6，却在释放锁后按抢 WalWriter 队列的顺序入队，重启后 index 5/6
   * 的 payload 会互换；同 term 不同 payload 的分叉又不会被冲突检测发现。
   *
   * 独立的一把锁，不能复用 apply_latch_（Apply() 已经持有它，并且会在这里形成
   * follower/leader 两套顺序互相阻塞）。
   */
  std::mutex log_append_latch_;
  int persisted_index_{0};
  std::atomic<int> persist_errors_{0};
  /** 已被快照覆盖、可以从 WAL 里回收的最后一条下标（指标用）。 */
  std::atomic<int> wal_base_index_{0};
  Counter wal_compactions_total_;  // WAL 回收次数

  /**
   * R-INV-08：串行化"读 last_applied_ + 取 entries + ApplyBatch + 写回 last_applied_"。
   *
   * 三个调用点都会进 ApplyCommitted()：raft 线程的 ReplicateOnce()、客户端 Propose() 线程、
   * 以及 worker 线程的 Apply()（AppendEntries）。没有串行化时，两个调用者会读到同一个
   * last_applied_ = k 和同一个 commit_index_ = T，然后各自 Apply 同一批 (k, T]。
   *
   * 必须是一把独立的锁，不能复用现有两把：
   *   - latch_：ApplyBatch 故意放在 latch_ 外（apply 慢不阻塞选举/心跳/复制）；把 latch_ 扩到
   *     整个 apply 临界区会把这个设计退化掉；
   *   - apply_latch_：它只覆盖 follower 的整条 AppendEntries，且 Apply() 内部已经持有它，
   *     再取会自死锁。
   *
   * 锁序（全程唯一，与 docs/整合/13 §1.2 的 L0→L1→L2 兼容）：
   *   apply_latch_ / apply_mutex_ → latch_ → StateMachineHost::latch_
   * 持 apply_mutex_ 期间只做内存 apply + 两次极短的 latch_ 区间，绝不调用会阻塞的
   * RPC / 快照发送：那些动作都在本临界区之外（见 tcp_transport.cpp 的 ApplyCommitted）。
   */
  std::mutex apply_mutex_;
  /**
   * 已 Apply 到状态机的最高下标。读写都在持有 latch_（且 ApplyCommitted 另持 apply_mutex_）时进行；
   * "Apply 与快照序列化不交错"由 StateMachineHost::latch_ 保证（ApplyBatch / Serialize 互斥）。
   */
  int last_applied_{0};

  // ---- 对称 Raft 节点状态（S4a 自 ReplicaServer 原样搬入；S4b 随 RaftCore 原样迁到 raft_node.h）----
  std::vector<int> cluster_ports_;
  /** 出站 RPC（索引按节点 id）；由 ReplicaServer::SetTransport 注入，本阶段仍是借来的指针。 */
  RaftTransport *transport_{nullptr};
  /**
   * role / currentTerm / votedFor / leaderId 的唯一真相。
   *
   * S1 单一真相化后不再保留字段副本。本类无内置锁：所有读写都必须在持有
   * latch_ 时进行，否则"读 term"与"读 vote"之间可能被其他线程插入。
   */
  RaftState raft_state_;
  std::thread raft_thread_;
  std::atomic<bool> raft_stop_{false};
  std::chrono::steady_clock::time_point election_deadline_{};
  std::chrono::steady_clock::time_point leader_since_{};
  std::chrono::steady_clock::time_point last_round_{};
  std::vector<std::chrono::steady_clock::time_point> last_ack_;
  std::vector<int> next_index_;
  std::vector<int> match_index_;
  /** leader 当选后先提交一条 no-op；提交前 commit_index 不能用于线性一致读。 */
  bool current_term_committed_{false};
  /** leader lease 读（默认关闭）：lease_valid = term 匹配且未过期且当前任期已提交。 */
  bool lease_read_enabled_{false};
  int lease_duration_ms_{150};
  int max_clock_drift_ms_{20};
  std::chrono::steady_clock::time_point lease_expiry_{};
  int lease_term_{-1};
  Counter lease_renewals_total_;
  Counter lease_reads_total_;
  Counter readindex_fallbacks_total_;
  int heartbeat_ms_{50};
  int election_timeout_ms_{300};

  // ---- Raft 指标（SetMetrics 注册时取地址；RaftCore 常驻，地址稳定）----
  Counter appends_total_;
  Counter append_rejects_total_;
  Counter elections_total_;
  Counter leader_changes_total_;
  Counter propose_failures_total_;
  Histogram propose_latency_{std::vector<double>{0.001, 0.005, 0.01, 0.05, 0.1, 0.5, 1.0, 2.0, 5.0}};
  /** 组提交等待 + fsync 的端到端耗时（Apply/Propose 路径）。 */
  Histogram wal_append_latency_;
};

/**
 * RaftNode：Raft 状态的所有者 + 纯算法内核。
 *
 * S4b 起本类拥有 `RaftCore core_`：Raft 状态集合、唯一 Raft 锁（core_.latch_）与 Raft
 * 指标对象都在这里。ReplicaServer 以 `RaftNode raft_node_;` 持有本类，并通过
 * `RaftCore &raft_core_` 引用别名访问同一份内存与同一把 mutex——不存在第二份状态、
 * 第二把 Raft 锁（doc15 C15-1）。
 *
 * 本阶段仍不做：ReplicaServer 的方法体 / 线程所有权迁移（那只在 S5 做）。纯函数
 * （MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）不依赖成员状态，可独立单测。
 *
 * 装配方式（S4b）：
 *   - 默认构造：RaftNode 拥有 `core_.log_`；ReplicaServer 用这一种；
 *   - `RaftNode(LogStore &, RaftDeps)`：日志由调用方借用（S2 单测 / 显式装配），
 *     其余 Raft 状态仍在 RaftNode 自己的 core_ 里。
 *
 * 线程 / 锁约定：
 *   - core_ 里除 atomic 外的字段由 core_.latch_ 保护；当前获取点全部在 ReplicaServer
 *     方法里（本类只提供装配 / 观测接口，按 S2 语义不加锁，由调用方保证）；
 *   - 持有该锁时禁止任何 RPC、WAL fsync、StateMachineHost 调用与文件 IO。
 */
class RaftNode {
 public:
  /** 默认构造：RaftNode 拥有 RaftCore（含日志 core_.log_ 与唯一 Raft 锁 core_.latch_）。 */
  RaftNode();

  /**
   * 借用外部日志的装配：LogStore 必须比 RaftNode 活得久（RaftNode 只持指针，不拥有）；
   * 其余 Raft 状态仍在 RaftNode 自己的 core_ 里。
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

  /** 本节点绑定的 RaftState（= core_.raft_state_；role/term/votedFor 的唯一真相）。 */
  auto State() -> RaftState &;
  auto State() const -> const RaftState &;

  /** 本节点绑定的日志：默认构造时 = core_.log_；借用构造时 = 外部日志（不拥有）。 */
  auto Log() -> LogStore &;
  auto Log() const -> const LogStore &;

  auto Deps() -> RaftDeps &;
  auto Deps() const -> const RaftDeps &;

  // S5a：CommitIndex / LastApplied 是跨线程观测，必须自己取 core_.latch_（原 ReplicaServer
  // 的同名 getter 就是这样加锁）；因此不能是 const（mutex 非 mutable），调用方不得持锁。
  auto CommitIndex() -> int;
  auto LastApplied() -> int;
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

  // ===== 观测 / 配置 / lease（S5a：方法体自 ReplicaServer 迁入）=====
  //
  // 公共约定（与迁移前的 ReplicaServer 实现逐字一致，只换了状态的所有者）：
  //   - 观测方法自己取 core_.latch_（临界区范围不变），调用方不得持锁调用；
  //   - 配置 setter 只做"启动前装配"语义：取 core_.latch_ 写 core_ 字段，不做 RPC /
  //     WAL / 文件 IO；Facade 侧的生命周期告警（setter_after_start）仍留在 ReplicaServer；
  //   - ReplicaServer 保留同名公有方法一行转发，测试/工具的调用面不变（doc12 §3）。

  /** 当前角色（原 ReplicaServer::GetRole）。 */
  auto GetRole() -> Role;
  /** 已知 leader 的节点 id（-1 = 未知；原 ReplicaServer::LeaderId）。 */
  auto LeaderId() -> int;
  /** 当前任期（原 ReplicaServer::Term）。 */
  auto Term() -> int;
  /** 日志最后一条的下标（含已快照覆盖的 base；原 ReplicaServer::LogSize）。 */
  auto LogSize() -> int;
  /** 内存里实际保留的日志条目数（压缩后应远小于 LogSize；原 ReplicaServer::InMemoryLogSize）。 */
  auto InMemoryLogSize() -> std::size_t;
  /** 本任期是否已经提交过一条日志（R-INV-04：只有 LEADER 且已提交才返回 true）。 */
  auto CurrentTermCommitted() -> bool;

  /**
   * 配置集群：ports[id] 是节点 id 的监听端口（自己那一项可以留空/填自己端口）。
   *
   * 与迁移前 ReplicaServer::SetClusterPorts 一致：重置 per-peer 进度容器、失效 lease、
   * 并把选举 deadline 重置为 now + election_timeout_ms（不是随机区间）。
   */
  void SetClusterPorts(std::vector<int> ports);

  /** 心跳周期（毫秒；C15-10 默认 50ms）。 */
  void SetHeartbeatMs(int ms);
  /** 选举超时（毫秒；C15-10 默认 300ms）。 */
  void SetElectionTimeoutMs(int ms);

  /** leader lease 读：默认关闭；打开前必须满足 L + clock_drift + RTT < election_timeout。 */
  void SetLeaseReadEnabled(bool enabled);
  void SetLeaseDurationMs(int ms);
  void SetMaxClockDriftMs(int ms);

  /** 当前 lease 是否可用于本地快照读（测试/指标用）。 */
  auto LeaseValid() -> bool;

  /** 诊断：某个 peer 的 match/next 下标与最近一次成功通信的秒数（-1 = 从未）。 */
  auto PeerMatchIndex(int peer) -> int;
  auto PeerNextIndex(int peer) -> int;
  auto PeerLastAckSeconds(int peer) -> double;

 private:
  /** S4b 装配点：ReplicaServer 通过引用别名绑定这里返回的同一份 RaftCore（S4b–S5d 过渡态）。 */
  friend class ReplicaServer;

  /** 返回本节点唯一的 RaftCore；仅供 ReplicaServer 在构造期绑定 `RaftCore &raft_core_`。 */
  auto MutableCore() -> RaftCore &;

  /** lease 失效（调用方必须持有 core_.latch_）：lease_term_ = -1，与 ReplicaServer 原实现同义。 */
  void InvalidateLeaseLocked();

  /** 本节点唯一的 RaftCore：Raft 状态 + 唯一 Raft 锁 + Raft 指标对象。 */
  RaftCore core_;
  /** LogStore 绑定：默认 = &core_.log_（拥有）；借用构造 = 外部日志（不拥有）。 */
  LogStore *log_{nullptr};
  /** 借来的依赖指针（非拥有）；生命周期见 RaftDeps 注释。 */
  RaftDeps deps_;
};

}  // namespace bustub::replication
