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
#include <cstdint>
#include <functional>  // NOLINT
#include <mutex>       // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replication/log_store.h"
#include "replication/metrics.h"
#include "replication/raft_state.h"

namespace bustub::replication {

class HardState;
class RaftTransport;
class ReplicaServer;
class SnapshotFile;
class SnapshotService;
class SnapshotStore;
class StateMachineHost;
class WalStorage;
class WalWriter;
struct AppendEntriesReply;
struct AppendEntriesRequest;
struct RequestVoteReply;
struct RequestVoteRequest;
struct SnapshotReply;
struct SnapshotRequest;
struct ProposeReply;
struct QueryReply;
struct QueryRequest;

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

  // ---- S5b：持久化 / GC / v1 安装 / 启动恢复方法体迁入后新增的借用依赖 ----
  //
  // 这些对象仍由 ReplicaServer 拥有（unique_ptr / 裸指针），RaftNode 只借用；
  // ReplicaServer 必须在原有装配 setter（SetWalStorage / SetStateMachine / SetSnapshotStore /
  // SetSnapshotFile）里同步本结构，保证"同一份依赖、同一生命周期"，不新增 double-write 窗口。
  /**
   * 组提交 writer（ReplicaServer 拥有 unique_ptr）：CompactWal / v1 InstallSnapshot /
   * RecoverFromWal（启动 writer）使用；nullptr = 不持久化。
   */
  WalWriter *wal_writer{nullptr};
  /** v1 单文件快照（ReplicaServer 借用）：v1 InstallSnapshot 落盘 / RecoverFromWal 读取。 */
  SnapshotFile *snapshot_file{nullptr};
  /** v2 世代快照存储（ReplicaServer 借用）：RecoverFromWal 优先用它恢复状态机。 */
  SnapshotStore *snapshot_store{nullptr};
  /** 快照服务（ReplicaServer 拥有 unique_ptr）：v1 安装 / 启动恢复收尾时 SetPosition。 */
  SnapshotService *snapshot_service{nullptr};
  /** 安装快照计数（指标注册在 ReplicaServer，地址稳定；v1 InstallSnapshot 里 Inc）。 */
  Counter *install_snapshots_total{nullptr};

  /**
   * 停机标志（S5c：follower 侧 AppendEntries 入口快速失败用）。
   *
   * 所有权仍在 ReplicaServer（生命周期字段，C15-6：Shutdown/Stop 一进来就置位）：RaftNode
   * 只读、不置位；nullptr 视为"未停机"（独立 RaftNode 单测不装配 Facade 时的内存语义）。
   */
  const std::atomic<bool> *stopping{nullptr};

  // ---- S5d：leader 循环 / 客户端路径 / Raft 线程方法体迁入后新增的借用钩子 ----
  //
  // 与 S5b/S5c 相同的所有权约定：实现仍由 ReplicaServer（tcp_transport.cpp）拥有，
  // RaftNode 只借用；全部允许 nullptr（独立 RaftNode / 单测不装配 Facade 的语义）。
  /** 快照发送一轮的耗时（ReplicaServer 注册的 Histogram，地址稳定；ReplicateOnce 锁外观测）。 */
  Histogram *snapshot_send_latency{nullptr};
  /**
   * 组一帧 AppendEntries 的 entries（wire 侧编码预算常量仍留在 tcp_transport.cpp，不迁）；
   * ReplicateOnce 在 latch_ 内组包时借用；nullptr = 不填 entries（退化为心跳）。
   */
  void (*fill_append_entries)(const LogStore &log, int from_index, AppendEntriesRequest *request){nullptr};
  /** B6/T05：Start/Stop/StartRaft/StopRaft/Shutdown 共用的生命周期互斥量（Facade 拥有）。 */
  std::mutex *lifecycle_latch{nullptr};
  /** B6/T05：当前线程是否属于本节点的后台线程（thread_local 归属标记；防 join 自己）。 */
  std::function<bool()> is_server_thread;
  /** B6/T05：RaftLoop 入口标记线程归属（等价于迁移前的 `tls_server_thread = this`）。 */
  std::function<void()> mark_server_thread;
  /**
   * B6/T05：StartRaft 的生命周期准入判断（调用方已持 lifecycle_latch_）。
   * false = 已进入 kStopping/kTerminated/shutdown_done（与迁移前的拒绝条件逐字一致）；
   * nullptr = 未装配 Facade（视为允许启动，独立 RaftNode 语义）。
   */
  std::function<bool()> raft_start_allowed;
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
 * S5e：Raft 指标对象的借用视图。
 *
 * Raft 指标对象常驻 RaftNode（不重建），这些 Counter / Histogram 的地址稳定；ReplicaServer::SetMetrics
 * 与构造期的 SnapshotMetrics 直接用这里的指针注册，注册的仍是原来 `&xxx_` 的同一对象。
 */
struct RaftMetricRefs {
  Counter *appends_total{nullptr};
  Counter *append_rejects_total{nullptr};
  Counter *elections_total{nullptr};
  Counter *leader_changes_total{nullptr};
  Histogram *propose_latency{nullptr};
  Counter *wal_compactions_total{nullptr};
  Counter *propose_failures_total{nullptr};
  Histogram *wal_append_latency{nullptr};
  Counter *lease_renewals_total{nullptr};
  Counter *lease_reads_total{nullptr};
  Counter *readindex_fallbacks_total{nullptr};
  std::atomic<int> *persist_errors{nullptr};
};

/**
 * RaftNode：Raft 状态的所有者 + 纯算法内核。
 *
 * S4b 起本类拥有全部 Raft 状态 / 唯一 Raft 锁 / Raft 指标对象；S6 删除过渡聚合结构后，这些
 * 字段直接是本类的私有成员（latch_ 是唯一保护 RaftState 的锁，全仓只有一份，doc15 C15-1）。
 * ReplicaServer 以 `RaftNode raft_node_;` 持有本类，只经本类的访问器 / 命令访问同一份内存与
 * 同一把 mutex——不存在第二份状态、第二把 Raft 锁。
 *
 * 本阶段进度：S4b 完成状态/锁/指标所有权迁移，S5a 完成观测/配置/lease 方法体迁移，
 * S5b 完成持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复方法体迁移，
 * S5c 完成 follower 入站（Vote / AppendEntries / StepDown·BecomeFollower 降级收口）方法体迁移，
 * S5d 完成 leader 循环与客户端路径（RaftLoop / StartElection / ReplicateOnce / Propose / Query）
 * 以及 Raft 线程启停（StartRaft / StopRaft）方法体迁移（线程对象 raft_thread_ 归本类）；
 * S5e 删除 ReplicaServer 的引用别名，Facade 访问全部收敛为本类的访问器 / 命令；
 * S6 把过渡聚合结构的字段直接并入本类，并删除 ReplicaServer 的 friend 与私有转发声明。
 * 纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）不依赖成员状态，可独立单测。
 *
 * 装配方式：
 *   - 默认构造：RaftNode 拥有日志 log_；ReplicaServer 用这一种；
 *   - `RaftNode(LogStore &, RaftDeps)`：日志由调用方借用（S2 单测 / 显式装配），
 *     其余 Raft 状态仍是本类直接成员。
 *
 * 线程 / 锁约定：
 *   - 本类除 atomic 外的 Raft 字段由 latch_ 保护；S5d 之后 leader 循环 / 客户端路径 /
 *     follower 入站的获取点都在本类方法里，S5e 之后 Facade 也只在装配 / SQL / 指标路径经
 *     访问器 / 命令进入同一把锁；ReplicaServer 只剩装配、网络与公有方法转发；
 *   - 持有该锁时禁止任何 RPC、WAL fsync、StateMachineHost 调用与文件 IO。
 */
class RaftNode {
 public:
  /** 默认构造：RaftNode 拥有日志 log_、全部 Raft 状态与唯一 Raft 锁 latch_。 */
  RaftNode();

  /**
   * 借用外部日志的装配：LogStore 必须比 RaftNode 活得久（RaftNode 只持指针，不拥有）；
   * 其余 Raft 状态仍是本类的直接成员。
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
   * R-INV-15：多数派阈值（quorum size）的**唯一来源**。
   *
   * 三处"多数派确认"此前各写一遍 `size/2 + 1`：lease 续约（ReplicateOnce）、
   * CheckQuorum 超时退位（RaftLoop）、ReadIndex 心跳确认（Query）。抽出来后
   * 选举 PreVote/正式投票也用同一个函数，避免"某处改了阈值语义、别处没跟上"。
   *
   * `node_count` = 集群节点数（含自己）；非法输入（<= 0）按 1 处理。
   */
  static auto QuorumSize(int node_count) -> int;

  /** R-INV-15：`acked_nodes` 个节点（含自己）是否已构成 `node_count` 的多数派。 */
  static auto HasQuorum(int acked_nodes, int node_count) -> bool;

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

  /** 本节点绑定的 RaftState（= raft_state_；role/term/votedFor 的唯一真相）。 */
  auto State() -> RaftState &;
  auto State() const -> const RaftState &;

  /** 本节点绑定的日志：默认构造时 = log_；借用构造时 = 外部日志（不拥有）。 */
  auto Log() -> LogStore &;
  auto Log() const -> const LogStore &;

  auto Deps() -> RaftDeps &;
  auto Deps() const -> const RaftDeps &;

  // S5a：CommitIndex / LastApplied 是跨线程观测，必须自己取 latch_（原 ReplicaServer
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
  //   - 观测方法自己取 latch_（临界区范围不变），调用方不得持锁调用；
  //   - 配置 setter 只做"启动前装配"语义：取 latch_ 写 Raft 字段，不做 RPC /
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

  /**
   * leader lease 读：默认关闭；打开前必须满足 L + clock_drift + RTT < election_timeout。
   *
   * R-INV-14：不满足安全边界时**拒绝开启**（保持关闭并打 `lease_reject` 告警），
   * 不再只是翻转开关；61 API 的 void 签名保持兼容，调用方用 LeaseValid() 判断是否生效。
   */
  void SetLeaseReadEnabled(bool enabled);
  /** lease 时长；R-INV-14 起改小 election_timeout 等使边界失效的写入会同步关闭 lease。 */
  void SetLeaseDurationMs(int ms);
  /** 最大时钟漂移（R-INV-14：该配置从"死配置"变为 lease 安全边界的一部分）。 */
  void SetMaxClockDriftMs(int ms);

  /** 当前 lease 是否可用于本地快照读（测试/指标用）。R-INV-14：附带运行时安全边界断言。 */
  auto LeaseValid() -> bool;

  /** 诊断：某个 peer 的 match/next 下标与最近一次成功通信的秒数（-1 = 从未）。 */
  auto PeerMatchIndex(int peer) -> int;
  auto PeerNextIndex(int peer) -> int;
  auto PeerLastAckSeconds(int peer) -> double;

  // ===== 持久化 / commit / apply / 日志 GC / v1 安装 / 启动恢复（S5b：方法体自 ReplicaServer 迁入）=====
  //
  // 公共约定（与 S5a 相同，锁结构 / 临界区范围 / 错误路径逐字保留）：
  //   - 状态访问 = 本类直接成员（S6 起不再有引用别名）；ReplicaServer 成员依赖 → deps_ 里借来的指针；
  //   - ReplicaServer 保留同名一行转发，测试/工具的调用面与锁时序都不变；
  //   - 后缀 *Locked 的方法要求调用方已经持有 latch_（契约与迁移前一致）；
  //   - 不新增锁、不合并临界区（C15-1/C15-2/C15-4/C15-5）。

  /** 节点 id（= ReplicaServer::id_）：只用于选举 deadline 偏置与多数派下标计算。 */
  void SetNodeId(int node_id);
  /** 观测节点 id（默认 0；ReplicaServer 在构造期注入）。 */
  auto NodeId() -> int;

  /**
   * 启动时把磁盘日志（快照 + WAL 尾部）装回内存（原 ReplicaServer::RecoverFromWal）。
   *
   * 必须在 Start()/StartRaft() 之前调用（现有调用点全在装配期）：会启动 deps_.wal_writer
   * 的组提交 IO 线程，并在 latch_ 内一次性写回 base / commit / last_applied / persisted。
   */
  auto RecoverFromWal(std::string *error) -> bool;
  /** 从磁盘恢复 currentTerm / votedFor（原 ReplicaServer::LoadHardState）。 */
  auto LoadHardState(std::string *error) -> bool;
  /** 回收 `<= upto_index` 的 WAL 段（原 ReplicaServer::CompactWal；不持 latch_，只做 WAL IO）。 */
  auto CompactWal(int upto_index) -> bool;
  /** 实际 fsync 次数（原 ReplicaServer::WalFsyncCount；组提交效果指标）。 */
  auto WalFsyncCount() const -> std::uint64_t;
  /** v1 全量安装快照（原 ReplicaServer::InstallSnapshot）：全程持 apply_latch_（C15-4 第 4 条）。 */
  auto InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply;
  /**
   * 把 last_applied_+1 .. commit_index_ 交给状态机（原 ReplicaServer::ApplyCommitted）。
   *
   * 结构逐字保留：apply_mutex_ 串行化 applier；latch_ 只包"读区间"和"写回
   * last_applied_"，ApplyBatch 在锁外执行（C15-4 第 1 条 / R-INV-08）。
   */
  void ApplyCommitted();

  // ===== follower 入站（S5c：方法体自 ReplicaServer 迁入）=====
  //
  // 公共约定与 S5a/S5b 相同：锁结构 / 临界区范围 / 错误路径逐字保留；ReplicaServer 保留
  // 同名方法一行转发（Vote / Apply），ServeConnection 的调用面与锁时序都不变。

  /** follower 侧投票（原 ReplicaServer::Vote；PreVote 分支与"落盘失败回滚 voted_for"逐字保留）。 */
  auto Vote(const RequestVoteRequest &request) -> RequestVoteReply;

  /**
   * follower 侧 AppendEntries（原 ReplicaServer::Apply；doc12 目标名 AppendEntries）。
   *
   * 全程持 apply_latch_，内部只短持 latch_；WAL 组提交在 latch_ 外，
   * 结尾 ApplyCommitted()（C15-4 第 3 条逐字保留）。调用方不得持 latch_/apply_latch_。
   */
  auto AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply;

  // ===== leader 循环与客户端路径（S5d：方法体自 ReplicaServer 迁入）=====
  //
  // 公共约定与 S5a/S5b/S5c 相同：锁结构 / 临界区范围 / 错误路径 / 时序常量逐字保留；
  // ReplicaServer 保留同名方法一行转发，测试/工具的调用面与锁时序都不变。
  // Raft 线程对象 raft_thread_ 仍由本类拥有：StartRaft 创建它，StopRaft 置停止标志后 join。

  /** 启动选举/心跳定时器（原 ReplicaServer::StartRaft；B6/T05 幂等 + 生命周期互斥不变）。 */
  void StartRaft();
  /** 停止选举/心跳定时器并 join raft 线程（原 ReplicaServer::StopRaft；幂等）。 */
  void StopRaft();

  /** 客户端写：只有 leader 接受；返回 index，失败时 reply 里带 leader 提示（原 ReplicaServer::Propose）。 */
  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;
  /**
   * 客户端读（ReadIndex + lease 快路径；原 ReplicaServer::Query）：
   * leader 记录当前 commit_index 作为读点，等 last_applied >= 读点 再读状态机。
   */
  auto Query(const QueryRequest &request) -> QueryReply;

  // ===== S5e：Facade 去别名后的访问器 / 命令（不移动方法体，只封装原有临界区）=====
  //
  // 背景：S4b–S5d 期间 ReplicaServer 用引用别名直接读写本类的 Raft 状态；S5e 删除该别名，
  // S6 把过渡聚合结构的字段直接并入本类后，Facade 只允许经下列方法触达同一份状态 / 同一把锁。
  // 所有方法都是原内联代码的等价封装：访问器自取 latch_（临界区范围与原实现一致，调用方不得
  // 持锁），命令自取对应锁并完成一次状态变更；带 *Locked 后缀的命令要求调用方已持
  // Latch() / ApplyLatch()。禁止借这些方法改写锁序、合并临界区，或绕过命令直接访问 Raft 字段。

  /** 唯一 Raft 锁借用访问器（本类 latch_ 的临界区）。 */
  auto Latch() -> std::mutex &;
  /** apply_latch_ 借用访问器（本类 apply_latch_ 的临界区；分块安装全程持锁）。 */
  auto ApplyLatch() -> std::mutex &;
  /**
   * R-SNAP-10：apply_mutex_ 借用访问器。
   *
   * 装配方（ReplicaServer 构造期）把它包进 `SnapshotContext::apply_guard`，让
   * `SnapshotService::TakeSnapshot` 的"读 last_applied/term → 序列化 → 落盘"与
   * `ApplyCommitted` 的 apply 串行。锁序只能是
   * `take_latch_ → apply_mutex_ → latch_ → StateMachineHost::latch_`（禁止反向）：
   * apply 路径不会去取 take_latch_，因此不会与快照形成环。
   */
  auto ApplyMutex() -> std::mutex &;

  /** 原 SnapshotContext::term_at 回调：base 下标返回 0，否则返回该下标日志 term（锁内）。 */
  auto SnapshotTermAt(int index) -> int;
  /** 原 SnapshotContext::base_index 回调（锁内）。 */
  auto SnapshotBaseIndex() -> int;
  /** 原 SnapshotContext::compact_raft_log 回调：锁内 CompactTo（回调本身恒返回 true）。 */
  void CompactRaftLog(int index);
  /** 原 SnapshotContext::peer_count 回调（锁内读 cluster_ports_ 大小）。 */
  auto ClusterSize() -> int;
  /** 原 SnapshotContext::on_higher_term 回调：锁内比较 term，更高则统一降级并落盘。 */
  auto OnHigherTerm(int term) -> bool;
  /** 原 SnapshotContext::on_snapshot_sent 回调：锁内推进 peer 的 match/next/last_ack。 */
  void OnSnapshotSent(int peer, int index);
  /** 原 SnapshotContext::adopt_leader 回调：锁内按 term 关系降级 / 认 leader 并落盘 hard state。 */
  auto AdoptLeader(int term, int leader_id) -> bool;
  /** 原 SnapshotContext::install_base 回调：WAL reset（锁外）成功后锁内推进 base/commit/applied。 */
  auto InstallBase(int index, int term) -> bool;

  /** 落盘失败次数（原 `persist_errors_.load()`；原子 load，不加锁）。 */
  auto PersistErrors() const -> int;
  /** WAL 已回收到下标（原 `wal_base_index_.load()`；原子 load，不加锁）。 */
  auto WalBaseIndex() const -> int;
  /** lease 读次数（原 `lease_reads_total_.Value()`；原子 load，不加锁）。 */
  auto LeaseReads() const -> std::uint64_t;
  /** ReadIndex 回退次数（原 `readindex_fallbacks_total_.Value()`；不加锁）。 */
  auto LeaseFallbacks() const -> std::uint64_t;
  /** 指标对象借用视图（地址稳定；SetMetrics / SnapshotMetrics 注册用）。 */
  auto MetricRefs() -> RaftMetricRefs;
  /** 集群端口表副本（原 SetMetrics 在锁内复制 cluster_ports_；锁内拷贝后返回）。 */
  auto ClusterPorts() -> std::vector<int>;
  /** peer 落后条目数（原 raft_follower_lag_entries gauge 的临界区；越界返回 0）。 */
  auto FollowerLagEntries(int peer) -> double;
  /** 出站 transport（装配期读取；与直接读取 transport_ 一样不加锁）。 */
  auto Transport() -> RaftTransport *;
  /** 装配命令：写入出站 transport（调用方必须持有 Latch()；原 SetTransport 的临界区不变）。 */
  void SetTransportLocked(RaftTransport *transport);

 private:
  // S6：ReplicaServer 的 friend 已删除；Facade 只允许经上面的访问器 / 命令触达 Raft 状态。
  // S5b–S5d 的私有转发声明（RaftLoop / StartElection / ReplicateOnce / *Locked 等）已随之删除，
  // 这些 private 方法只由本类内部调用。

  /** lease 失效（调用方必须持有 latch_）：lease_term_ = -1，与 ReplicaServer 原实现同义。 */
  void InvalidateLeaseLocked();

  // ===== S5d：leader 循环 / 客户端路径的私有主体 =====

  /** Raft 定时器线程主体（原 ReplicaServer::RaftLoop）：10ms 轮询 / CheckQuorum / 心跳节奏逐字保留。 */
  void RaftLoop();
  /** 两阶段选举（原 ReplicaServer::StartElection）：PreVote → 正式选举 → no-op 提交。 */
  auto StartElection() -> bool;
  /**
   * leader 侧一轮复制（原 ReplicaServer::ReplicateOnce）：latch_ 内组包 → 锁外逐 peer
   * RPC → 锁外 SendToPeer → 每回包重取 latch_；禁止合并临界区（C15-4 第 2 条）。
   */
  void ReplicateOnce();

  // ===== S5b：*Locked 辅助方法（调用方必须持有 latch_，与迁移前 ReplicaServer 契约一致）=====

  /**
   * 把 (currentTerm, votedFor) 落盘（原 ReplicaServer::PersistHardStateLocked）。
   *
   * 注意：这里保留"锁内 fsync"的历史例外 E1（C15-3）——Raft 的"先落盘再回 ACK"顺序依赖
   * 它在 latch_ 内与 term/vote 更新同临界区；不要顺手移到锁外。
   */
  auto PersistHardStateLocked() -> bool;
  /**
   * R-INV-04：所有"没有更高 term"的降级收口（原 ReplicaServer::BecomeFollowerLocked）。
   *
   * 调用方必须持有 latch_；语义逐字保留：role = FOLLOWER、leader_id = 传入值、
   * current_term_committed_ = false、lease 失效、重置选举 deadline；不落盘（term/votedFor 不变）。
   */
  void BecomeFollowerLocked(int leader_id);
  /**
   * 收到更高 term 的统一降级收口（原 ReplicaServer::StepDownLocked）：RaftState::StepDown +
   * BecomeFollowerLocked + hard-state fsync。调用方必须持有 latch_，term 必须严格大于
   * 当前 term；返回 false 表示没落盘，调用方绝不能把 granted=true / 成功回复发出去。
   */
  auto StepDownLocked(int term, int leader_id) -> bool;
  /** 重算选举 deadline（原 ReplicaServer::ResetElectionDeadlineLocked；S3 纯函数 + 写回 latch_ 保护的状态）。 */
  void ResetElectionDeadlineLocked();
  /** 多数派已复制到的最大下标（原 ReplicaServer::MajorityIndexLocked；S3 纯函数 + latch_ 保护的状态）。 */
  auto MajorityIndexLocked() -> int;
  /** 按多数派推进 commit / current_term_committed_（原 ReplicaServer::AdvanceCommitLocked）。 */
  void AdvanceCommitLocked();

  /**
   * R-INV-15：三处"当前任期多数派确认"共用的判据（调用方必须持有 latch_）。
   *
   * `term` 是被确认的任期，`acked_in_term` 是本轮在当前 term 内收到有效确认的节点数
   * （含自己）。语义：仍是对应 term 的 LEADER，且 ack 数达到该 term 的多数派。
   * 调用点：ReplicateOnce 的 lease 续约、RaftLoop 的 CheckQuorum、Query 的 ReadIndex。
   *
   * R-INV-11：ack 的**计入条件**必须同时看成功与 term（`reply.term == term && reply.success`），
   * 旧 reply（term 更小）和失败 reply 都不能当作"承认本任期领导权"，更不能推进 commit。
   */
  auto QuorumAckedInCurrentTermLocked(int term, int acked_in_term) -> bool;

  /**
   * R-INV-14：leader lease 的时钟安全边界（调用方必须持有 latch_）。
   *
   * 要求 `lease_duration + max_clock_drift + RTT <= election_timeout`（严格小于），
   * RTT 上界取 `heartbeat_ms_`（一轮心跳必须在心跳周期内完成）。不满足时：
   *   - `SetLeaseReadEnabled(true)` 直接拒绝开启（保持关闭并告警）；
   *   - `LeaseValid()` 恒 false，`ReplicateOnce` 不续约；
   * 否则 follower 可能在旧 leader 的 lease 未过期时选出新 leader，lease 读会返回过期值。
   */
  auto LeaseConfigSafeLocked() const -> bool;

  /**
   * R-INV-14：配置 setter 改动后重校验 lease；不安全则关闭 lease 并告警。
   * 调用方必须持有 latch_。
   */
  void RevalidateLeaseLocked();

  // ===== S6：Raft 状态 / 锁 / 指标字段（过渡聚合结构解散后直接归本类）=====
  //
  // S4a/S4b 用过渡聚合结构承载 Raft 状态 / 唯一 Raft 锁 / Raft 指标对象，S5e 删除 ReplicaServer
  // 的引用别名，S6 删除该聚合结构：以下字段直接是本类的私有成员，字段名 / 类型 / 初值与迁移前
  // ReplicaServer 成员完全一致，替换完整性由编译器验证。
  //
  // 单锁不变量（doc15 C15-1）：
  //   - 全仓只有一把保护 RaftState 的锁：本类的 latch_，它就是原来的 ReplicaServer::latch_
  //     （同一个 mutex 对象，不存在"新锁 + 旧锁"并存窗口）；
  //   - apply_latch_ / apply_mutex_ / log_append_latch_ 的分工与偏序见 tcp_transport.h 顶部
  //     C15-2；字段名与搬迁前 ReplicaServer 成员完全一致。
  //
  // 不进入本类：网络、装配、SQL、生命周期字段仍留在 ReplicaServer；S5d 起 raft_thread_ 的
  // 创建 / join 也由本类的 StartRaft/StopRaft 负责（线程对象始终在本类里，线程所有权不外移）。
  //
  // 注意：以下字段的声明顺序保持原聚合结构内的顺序（S6 只改归属，不改语义）。
  /** 唯一 Raft 锁（doc15 C15-1）：保护下面所有非原子字段；S5d 后获取点全部在 RaftNode 方法里。 */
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
  /**
   * 已经 fsync 到 WAL 的最后一条逻辑下标。
   *
   * R-INV-09：`MajorityIndexLocked` 里"自己的进度"必须取 `min(log_.LastIndex(), persisted_index_)`，
   * 不能用内存 `log_.LastIndex()`——刚 append 进内存、WAL 还没落盘的条目不能算作
   * "本节点已复制"，否则单节点/自回包场景 commit 会越过持久点，崩溃后已提交数据丢失。
   * 写入点：Propose WAL 成功、leader no-op WAL 成功、follower AppendEntries fsync 成功。
   */
  int persisted_index_{0};
  std::atomic<int> persist_errors_{0};
  /** 已被快照覆盖、可以从 WAL 里回收的最后一条下标（指标用）。 */
  std::atomic<int> wal_base_index_{0};
  Counter wal_compactions_total_;  // WAL 回收次数

  /**
   * R-INV-08：串行化"读 last_applied_ + 取 entries + ApplyBatch + 写回 last_applied_"。
   *
   * R-SNAP-10：同时是 `SnapshotService::TakeSnapshot` 的 apply_guard（经 `ApplyMutex()` 借用）：
   * 快照的"读标号 + 序列化 + 落盘"与 apply 持同一把锁，标号与内容才是同一个时刻。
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

  // ---- 对称 Raft 节点状态（S4a 自 ReplicaServer 原样搬入；S6 起直接是 RaftNode 成员）----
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

  // ---- Raft 指标（SetMetrics 注册时取地址；RaftNode 常驻，地址稳定）----
  Counter appends_total_;
  Counter append_rejects_total_;
  Counter elections_total_;
  Counter leader_changes_total_;
  Counter propose_failures_total_;
  Histogram propose_latency_{std::vector<double>{0.001, 0.005, 0.01, 0.05, 0.1, 0.5, 1.0, 2.0, 5.0}};
  /** 组提交等待 + fsync 的端到端耗时（Apply/Propose 路径）。 */
  Histogram wal_append_latency_;
  /** 节点 id（= ReplicaServer::id_）：装配期注入，只读；用于 election deadline 偏置与多数派计算。 */
  int node_id_{0};
  /** LogStore 绑定：默认 = &log_（本类拥有）；借用构造 = 外部日志（不拥有）。 */
  LogStore *bound_log_{nullptr};
  /** 借来的依赖指针（非拥有）；生命周期见 RaftDeps 注释。 */
  RaftDeps deps_;
};

}  // namespace bustub::replication
