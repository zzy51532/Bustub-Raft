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
#include "replication/membership.h"
#include "replication/metrics.h"
#include "replication/raft_state.h"
#include "replication/raft_test_hooks.h"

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
struct JoinReply;
struct JoinRequest;
struct MembershipChangeReply;
struct MembershipChangeRequest;
struct MembershipStatusReply;
struct PeerProgress;
struct SnapshotSelection;
class DynamicTcpTransport;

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
   * 停机标志（follower 侧 AppendEntries 入口快速失败用，C15-6）。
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

  /**
   * 方向一 C2/C5：测试钩子集合（写路径崩溃点探针 + 可注入单调钟；默认全 nullptr = 生产零行为变化）。
   *
   * 只允许测试装配方设置；ReplicaBuilder / Replicationd 等生产入口永不设置
   * （C1 静态门禁检查 src/** 不存在非 nullptr 默认值 / 不 include crash_point.h）。
   * 类型定义见 replication/raft_test_hooks.h（P2-1a 从本头拆出，字段/契约原样搬移）。
   */
  RaftTestHooks test_hooks{};
  /** M1：成员模式的动态出站 transport（借来的指针；仅 --membership 时由 Builder 装配）。 */
  DynamicTcpTransport *dynamic_transport{nullptr};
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
 * 方向一 C4（恢复确定性，docs/整合/34 §8）：`RaftNode::RecoverFromWal` 的只读诊断。
 *
 * 恢复的失败语义是 **FENCE（拒绝启动）**：返回 false，且 `failure_reason` 非空；
 * 成功路径把每一步"实际做了什么"留在这里，供测试断言"确实回退了上一代快照 / 确实截断了
 * torn tail"以及运维排障。只在启动期（单线程、Start 之前）写，读侧拷贝。
 */
struct RecoveryDiagnostics {
  bool attempted{false};       ///< 是否调用过 RecoverFromWal
  bool succeeded{false};       ///< 是否成功
  std::string failure_reason;  ///< 失败原因（FENCE 理由；成功时为空）

  // ── 步骤 1：快照选择（最新完整代；损坏则回退上一代）──
  bool snapshot_used{false};
  int snapshot_index{0};
  int snapshot_term{0};
  std::size_t snapshot_generations_seen{0};
  std::size_t snapshot_generations_rejected{0};
  bool snapshot_fallback_used{false};  ///< 是否因最新代校验失败回退了更老一代

  // ── 步骤 2：WAL 扫描（从 snapshot+1；torn tail 截断 / 缺段空洞校验）──
  int wal_base_index{0};
  std::size_t wal_records_recovered{0};  ///< 从 snapshot+1 扫出的尾部条数
  std::uint64_t wal_truncated_bytes{0};  ///< WalLog 报告的尾部截断字节数（0 = 无截断）
  bool wal_contiguous{true};             ///< 下标连续 / 无空洞（WAL 侧）

  // ── 步骤 3：term 不回退校验（WAL 尾部 + HST1）──
  bool terms_monotonic{true};
  int last_log_term{0};

  // ── 步骤 4：commit/applied + 加载 HST1 ──
  int commit_index{0};
  int last_applied{0};
  bool hard_state_loaded{false};
  int hard_state_term{0};
};

/**
 * RaftNode：Raft 状态的所有者 + 纯算法内核。
 *
 * 职责：实现选举 / 复制 / commit / apply / 日志 GC / 快照安装 / 启动恢复，并拥有唯一 Raft 锁；
 * 网络、装配、SQL、生命周期仍留在 ReplicaServer。
 * 所有权：RaftState、日志、per-peer 进度、指标对象、raft 线程对象全部归本类，全仓唯一一份；
 * ReplicaServer 以成员持有本类，只经访问器 / 命令访问同一份内存，不存在第二份状态。
 * 锁约定：Raft 可变字段的受控读写路径由 latch_ 保护（全仓唯一，doc15 C15-1）；但与锁无关的访问器
 * 仍然存在：State()/Log()/Deps() 直接返回内部引用，NextIndex()/MatchIndex()/LastAck() 仅供诊断观测，
 * 测试用 SetCommitIndex()/SetLastApplied() 也不加锁，调用方需遵守各自约定。
 * 持锁时禁止 RPC / WAL fsync / StateMachineHost 调用 / 文件 IO（E1/E2 例外见 tcp_transport.h）。
 * WHY：状态与锁同属一个对象后，主要读写逻辑集中在 RaftNode；暴露的访问器由调用方遵守约定。
 * 装配：默认构造自己拥有 log_；`RaftNode(LogStore &, RaftDeps)` 借用外部日志（单测 / 显式装配）。
 * 纯函数（MajorityIndex / AdvanceCommitIndex / ResetElectionDeadline）不依赖成员状态，可独立单测。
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
  /** 只读版：直接返回成员引用，与可变版指向同一份状态，不加锁。 */
  auto State() const -> const RaftState &;

  /** 本节点绑定的日志：默认构造时 = log_；借用构造时 = 外部日志（不拥有）。 */
  auto Log() -> LogStore &;
  /** 只读版：返回 bound_log_ 指向的日志（借用构造时非成员对象），不加锁。 */
  auto Log() const -> const LogStore &;

  /** 返回构造时注入的依赖集合引用；不校验其中指针是否已装配。 */
  auto Deps() -> RaftDeps &;
  /** Deps() 的只读版：返回同一份依赖集合的 const 引用。 */
  auto Deps() const -> const RaftDeps &;

  // S5a：CommitIndex / LastApplied 是跨线程观测，必须自己取 latch_（原 ReplicaServer
  // 的同名 getter 就是这样加锁）；因此不能是 const（mutex 非 mutable），调用方不得持锁。
  /** 取已提交下标；方法自己取 latch_，调用方不得持锁调用。 */
  auto CommitIndex() -> int;
  /** 取已应用下标；方法自己取 latch_，调用方不得持锁调用。 */
  auto LastApplied() -> int;
  /** 取 per-peer 的 nextIndex 数组引用；不加锁，仅适合诊断观测。 */
  auto NextIndex() const -> const std::vector<int> &;
  /** 取 per-peer 的 matchIndex 数组引用；不加锁，仅适合诊断观测。 */
  auto MatchIndex() const -> const std::vector<int> &;
  /** 取 per-peer 最近成功通信的单调时钟时间点；不加锁，仅适合观测。 */
  auto LastAck() const -> const std::vector<std::chrono::steady_clock::time_point> &;

  void SetCommitIndex(int index);
  void SetLastApplied(int index);

  /**
   * 按集群规模 n 初始化 per-peer 进度容器（下标 = 节点 id）。
   * next = lastIndex + 1、match = 0、last_ack = now，与 ReplicaServer::SetClusterPorts 的初值一致。
   */
  void SetClusterSize(int size);

  // ===== M1/M2/M3：成员配置（learner-only simple + joint consensus promote/remove/replace）=====
  /** 启动期注入的成员引导参数：静态 bootstrap 成员、advertise 地址、join seed。 */
  struct MembershipBootstrap {
    std::vector<MembershipMember> members;  // 空 = 空盘 join 节点（还没有任何配置）
    std::string join_host;
    int join_port{0};
    std::string advertise_host;
    int advertise_port{0};
    /** M3: false = fabricated single-voter fallback (replicationd without --peers/--join). */
    bool explicit_bootstrap{true};
  };
  /** 开启成员模式并写入 bootstrap；必须在 RecoverFromWal/StartRaft 之前调用。 */
  void EnableMembership(const MembershipBootstrap &bootstrap, DynamicTcpTransport *dynamic_transport);
  auto MembershipEnabled() -> bool;
  /** M3: true when membership is enabled and latest config no longer contains self (retired). */
  auto IsRetired() -> bool;
  /** M4: true when membership is enabled and self is a member (voter or learner) of the latest config. */
  auto IsMember() -> bool;
  /** M4: true when started with a join seed, not retired, and not yet a member of the latest config. */
  auto IsJoining() -> bool;
  /** applied_config 的规范化字节（成员模式且已知配置时非空；供快照 CONFIG 使用）。 */
  auto AppliedConfigBytes() -> std::vector<char>;
  /**
   * 成员配置链推进失败后的 fatal fence 状态（进程内只增不减；重启即新对象）。
   *
   * 触发点是 committed/applied/latest 配置链无法解码或无法按 revision/index 推进
   * （正常路径有前置校验；这里是不可达分支的 fail-closed 收口）。
   */
  auto MembershipFenced() const -> bool;
  /** 成员配置 fence 原因（仅 fence 后非空；latch_ 内拷贝）。 */
  auto MembershipFenceReason() -> std::string;
  /** 已提交配置扫描水位（诊断/测试用；latch_ 内读取，调用方不得持锁）。 */
  auto CommittedConfigScanned() -> int;
  /** 已应用配置扫描水位（诊断/测试用；latch_ 内读取，调用方不得持锁）。 */
  auto AppliedConfigScanned() -> int;
  /** 管理 RPC：成员状态 / 成员变更（add_learner/promote/remove/replace）/ Join。 */
  auto HandleMembershipStatus() -> MembershipStatusReply;
  auto HandleMembershipChange(const MembershipChangeRequest &request) -> MembershipChangeReply;
  auto HandleJoin(const JoinRequest &request) -> JoinReply;
  /** 成员模式下快照不可用（无 CONFIG 代 / 未配置 store）时记录原因并计数。 */
  void OnSnapshotUnavailable(int peer, const std::string &reason);
  /** 带 CONFIG 的 v2 快照安装收尾：restore 成功后由 SnapshotService 回调。 */
  auto InstallBaseWithConfig(int index, int term, const std::string &config_bytes) -> bool;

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

  /**
   * 当前 lease 是否可用于本地快照读（测试/指标用）。
   *
   * 方向一 C5（I4/I5、R-INV-14）：判定统一走 `LeaseValidLocked`——单调时钟可注入（测试
   * 确定性），且到期边界包含 `max_clock_drift` 安全余量（漂移/跳变只能缩短 lease）。
   * 运行期安全边界不满足时恒 false。
   */
  auto LeaseValid() -> bool;

  /** 诊断：某个 peer 的 match/next 下标与最近一次成功通信的秒数（-1 = 从未）。 */
  auto PeerMatchIndex(int peer) -> int;
  /** 取某个 peer 的 nextIndex；peer 越界（未配置）返回 0。 */
  auto PeerNextIndex(int peer) -> int;
  /** 取某个 peer 距上次成功通信的秒数；peer 越界返回 -1。 */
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
   *
   * 方向一 C4（恢复确定性，docs/整合/34 §8）：固定顺序 =「WAL/CURRENT（装配方已 Open）→
   * 选最新**完整**快照代（MANIFEST+尺寸+CRC32，损坏回退上一代）→ 状态机 Restore →
   * 从 snapshot+1 扫 WAL（尾部半记录截断；缺段/空洞 FENCE）→ 校验下标连续 / term 不回退 →
   * 重放 → commit=last_applied=base → 加载 HST1（hard state）」。任一步失败都 fail-fast
   * （拒绝启动），原因见 `RecoveryDiag().failure_reason`；成功路径的可观测结果见
   * `RecoveryDiag()`（快照是否回退、WAL 截断字节数、HST1 term 等）。
   */
  auto RecoverFromWal(std::string *error) -> bool;
  /** 方向一 C4：最近一次 RecoverFromWal 的诊断快照（启动期写、读侧拷贝）。 */
  auto RecoveryDiag() -> RecoveryDiagnostics;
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
   *
   * 返回 false 有两种原因：
   *   - 方向一 C2（G1）**状态机 apply 失败**（ApplyBatch 抛异常）：不推进 last_applied_、
   *     `apply_errors_` 计数 + `apply_fail` 事件日志；`AppendEntries` / `ReplicateOnce`
   *     的复制 ACK 仍只看 WAL 落盘（Raft 语义），apply 失败不改变复制 ACK，只供健康检查观测；
   *   - **成员配置链非法**（或者节点已处于 install/membership fence）：不把任何业务条目交给
   *     状态机、不推进 applied_scanned_，置位成员 fence 并返回 false；`Propose` 不得返回
   *     success，`AppendEntries` 必须撤销复制 ACK。
   * "无状态机"（未装配 Host 或 Host 里没有状态机）视为无 apply 义务，返回 true。
   */
  auto ApplyCommitted() -> bool;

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
   *
   * 方向一 C2 写路径（W2/I7/I8）：
   *   - **只有 WAL 成功才 ACK**：`deps_.wal_writer != nullptr` 时，RewindTo/AppendBatch
   *     任一失败 → `reply.success=false` 且不推进任何进度（leader 侧不会推进 match/next，
   *     会重发），并且必须把内存日志回滚到请求之前（见 cpp 的 F-1/F-2 回滚分支）；
   *   - 回滚后 `persisted_index_` 不高于磁盘实际前缀（RewindTo 成功时夹到截断点之前），
   *     避免"内存/多数派认为已持久"的条目在崩溃后丢失；
   *   - 普通 apply 异常与复制 ACK 分离：ACK 只看落盘，apply_fail 只计数 + 告警；
   *     成员配置 fence 例外：ApplyCommitted 检测到非法配置或节点已 fence 时必须撤销 ACK。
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

  /**
   * P0-5：选举/心跳循环是否正在运行（`/readyz` 的"Raft 已启动"输入；原子读，不加锁）。
   *
   * 语义：`StartRaft` 成功创建线程后置 true；`StopRaft` 一进来就置 false（join 之前），
   * 因此停机中/已停机都不会被判定为 ready。StartRaft 被生命周期拒绝（after_stop /
   * from_own_thread）时保持 false。被动副本（Builder `WithStartRaft(false)`）从不置位，
   * 由上层按"App Start 成功"处理被动模式。
   */
  auto RaftStarted() const -> bool;

  /**
   * 客户端写：只有 leader 接受；返回 index，失败时 reply 里带 leader 提示（原 ReplicaServer::Propose）。
   *
   * 方向一 W1/W2 写路径 ACK 契约（docs/整合/32 §3.1）：返回 `success=true` **当且仅当**
   *   W1 本节点是该 term 的 LEADER；
   *   W2 该条已进内存日志且 leader WAL 已 write+fsync 成功（失败时回滚内存日志、
   *      夹回 match/next，`reply.index=0`）；
   *   W3 多数派 `match_index >= index`（自己只算 `min(LastIndex, persisted_index_)`）；
   *   W4 返回前状态机已 apply 到该下标（ApplyCommitted 失败则返回 success=false）。
   */
  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;
  /**
   * 客户端读（ReadIndex + lease 快路径；原 ReplicaServer::Query）：
   * leader 记录当前 commit_index 作为读点，等 last_applied >= 读点 再读状态机。
   *
   * 方向一 C3（G11）：**成功路径必须回填 `QueryReply.read_index`**（= 本次确认的 ReadIndex
   * 读点；wire 里该字段早已存在，本修复不改 wire 字节格式）。失败路径保持默认 -1，
   * 不得泄漏局部/旧读点。客户端两步 follower 读依赖该值（docs/整合/32 §5.4）。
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

  /**
   * 节点级 fatal fence（不可继续服务）状态。
   *
   * 触发条件：restore 已经成功（状态机内存里已是新快照状态）之后，`install_base` 里的
   * WAL reset 失败（doc34 I-5/I-7）；或成员配置链推进失败（`FenceMembershipLocked` 会同时
   * 置位本状态，以复用既有的 SQL / 快照 / Propose / Query / AppendEntries 拒绝入口，
   * 具体原因见 `MembershipFenceReason`）。本节点禁止继续服务，只能重启并由
   * `RecoverFromWal` 以磁盘为真相恢复，状态自洽后才重新对外服务。
   *
   * 语义与检查点写进 docs/整合/34 §5；不新增 ReplicaServer 公开 API（61 API 冻结）。
   */
  auto InstallFenced() const -> bool;
  /** fence 原因（仅 fence 后非空；加锁拷贝；首次失败原因优先）。 */
  auto InstallFenceReason() -> std::string;

  /** 落盘失败次数（原 `persist_errors_.load()`；原子 load，不加锁）。 */
  auto PersistErrors() const -> int;
  /**
   * 状态机 apply 失败次数（方向一 C2：内部计数，不注册 metrics；原子 load，不加锁）。
   *
   * 与 `PersistErrors()` 分开：apply 异常不是落盘失败，但同样意味着"本节点状态机
   * 不再与已提交日志同步"，需要健康检查/测试可见。
   */
  auto ApplyErrors() const -> int;
  /** WAL 已回收到下标（原 `wal_base_index_.load()`；原子 load，不加锁）。 */
  auto WalBaseIndex() const -> int;
  /** lease 读次数（原 `lease_reads_total_.Value()`；原子 load，不加锁）。 */
  auto LeaseReads() const -> std::uint64_t;
  /** ReadIndex 回退次数（原 `readindex_fallbacks_total_.Value()`；不加锁）。 */
  auto LeaseFallbacks() const -> std::uint64_t;
  /** 指标对象借用视图（地址稳定；SetMetrics / SnapshotMetrics 注册用）。 */
  auto MetricRefs() -> RaftMetricRefs;
  /** M4: membership gauges snapshot (locks latch_; do not call while holding it). */
  auto MembershipMetricSnapshot() -> MembershipMetrics;
  /** 集群端口表副本（原 SetMetrics 在锁内复制 cluster_ports_；锁内拷贝后返回）。 */
  auto ClusterPorts() -> std::vector<int>;
  /** peer 落后条目数（原 raft_follower_lag_entries gauge 的临界区；越界返回 0）。 */
  auto FollowerLagEntries(int peer) -> double;
  /** 出站 transport（装配期读取；与直接读取 transport_ 一样不加锁）。 */
  auto Transport() -> RaftTransport *;
  /** 装配命令：写入出站 transport（调用方必须持有 Latch()；原 SetTransport 的临界区不变）。 */
  void SetTransportLocked(RaftTransport *transport);

 private:
  // Facade（ReplicaServer）只能经上面的访问器 / 命令触达 Raft 状态；这些 private 方法只由本类
  // 内部调用，没有 friend、也没有转发声明。

  /** lease 失效（调用方必须持有 latch_）：lease_term_ = -1，与 ReplicaServer 原实现同义。 */
  void InvalidateLeaseLocked();
  /**
   * 方向一 C4（恢复确定性）：恢复失败收口。
   *
   * 填 `recovery_diag_`（succeeded=false / failure_reason）+ `recovery_fence` 事件日志 +
   * 返回 false。FENCE 语义 = **拒绝启动**：调用方（Builder / main）必须中止启动流程，
   * 不允许带着"磁盘还没装完"的内存状态进入服务（docs/整合/34 §8）。
   */
  auto FailRecovery(const std::string &reason, std::string *error) -> bool;
  /** 方向一 C4：恢复成功收口（填 succeeded + 事件日志）。 */
  void FinishRecovery();
  /**
   * 方向一 C3/C4：进入"安装失败 fence"（**调用方不得持 latch_**；幂等，只记录第一次原因）。
   *
   * 为什么需要：v2 `InstallChunk` 的收尾顺序是 restore → publish → install_base。restore 之后
   * 内存状态机已经是新快照状态，如果最后一步 WAL reset 失败，内存与磁盘 base 不再自洽；
   * 此时继续服务（继续 apply / 继续响应读）会产生错误状态或丢已 ACK 日志，因此必须显式
   * fence 到重启为止（重启由 RecoverFromWal 以磁盘为真相重建）。
   */
  void FenceInstall(const std::string &reason);

  // ===== M1：成员配置内部 helper（调用方必须持 latch_，除 AttemptJoinIfNeeded）=====
  auto VoterIdsLocked() const -> std::vector<int>;
  auto ReplicaIdsLocked() const -> std::vector<int>;
  auto VoterCountLocked() const -> int;
  auto IsVoterLocked(int id) const -> bool;
  auto IsMemberLocked(int id) const -> bool;
  auto CanCampaignLocked() const -> bool;
  auto EligibleVoterForRequestLocked(int candidate_id) const -> bool;
  auto RecentlyAckedIdsLocked(std::chrono::steady_clock::time_point now) const -> std::vector<int>;
  /** Majority check for the effective latest config (static mode: cluster ids). Caller holds latch_. */
  auto ElectionQuorumLocked(const std::vector<int> &granted_ids) const -> bool;
  /** Stable simple = latest == committed, non-joint, non-empty. Caller holds latch_. */
  auto HasStableSimpleConfigLocked() const -> bool;
  /** Final read-path gate for membership mode (stable simple, same revision, still leader/applied). */
  auto MembershipReadPathValid(int term, int read_index, int config_revision) -> bool;
  auto HasPendingConfigLocked() const -> bool;
  /** M3: self is retired (latest config known, self neither voter nor learner, not departing leader). */
  auto IsRetiredLocked() const -> bool;
  /** M3 catch-up gate for promote/replace: match reaches leader log end and no snapshot is pending. */
  auto PeerCaughtUpLocked(int id) const -> bool;
  auto LeaderEndpointLocked(std::string *host, int *port) const -> bool;
  auto AttemptJoinIfNeeded() -> bool;
  void ConfigureMembershipSlotsLocked();
  void SyncMembershipEndpointsLocked();
  auto RebuildLatestConfigLocked() -> bool;
  auto SyncCommittedConfigLocked() -> bool;
  auto SyncAppliedConfigLocked() -> bool;
  /**
   * 计算 applied 配置链推进到 target 的结果（不修改状态；调用方必须持 latch_）。
   *
   * 任一条目解码/推进失败返回 false，并通过 invalid_index / error 报告首个失败条目；
   * 成功时 next_config / next_scanned 为可提交的新状态（输出指针可为 nullptr）。
   */
  auto ComputeAppliedConfigLocked(int target, MembershipConfig *next_config, int *next_scanned, int *invalid_index,
                                  std::string *error) const -> bool;
  /**
   * 进入成员配置 fatal fence（调用方必须持 latch_；幂等，只记录第一次原因）。
   *
   * 置位 membership_fenced_ 与 install_fenced_（让不直接检查成员状态的 SQL / 快照入口
   * 同样 fail-closed），把 leader/candidate 降级为 follower，并作废 lease 与
   * current_term_committed_。之后所有写/读/投票/选举/成员管理入口都拒绝继续。
   */
  void FenceMembershipLocked(const std::string &reason);
  auto ValidateIncomingConfigEntriesLocked(const AppendEntriesRequest &request) const -> bool;
  void CollectApplyEntriesLocked(int from, int to, std::vector<WalEntry> *entries) const;
  auto RebuildConfigsFromV1PrefixLocked(const std::vector<WalEntry> &entries, int last_index) -> bool;
  auto AdvanceRecoveryMembershipLocked(const std::vector<WalEntry> &tail, int base_index) -> bool;
  auto AdvanceImplicitRecoveryMembershipLocked(const std::vector<WalEntry> &tail, int base_index) -> bool;
  auto AdoptRecoverySnapshotConfig(const std::string &config_path, int base_index, std::string *error) -> bool;
  auto BuildPeerProgressLocked(const MembershipMember &member, std::chrono::steady_clock::time_point now) const
      -> PeerProgress;
  auto BuildLearnerConfigLocked(int id, const std::string &host, int port, MembershipConfig *candidate,
                                std::string *error) const -> bool;
  auto BuildPromoteConfigLocked(const std::vector<int> &promote_ids, MembershipConfig *candidate, bool *already_voter,
                                std::string *error) const -> bool;
  auto BuildRemoveConfigLocked(const std::vector<int> &remove_ids, MembershipConfig *candidate,
                               MembershipChangeReply *reply) const -> bool;
  auto BuildReplaceConfigLocked(const std::vector<int> &old_ids, const std::vector<int> &new_ids,
                                MembershipConfig *candidate, MembershipChangeReply *reply) const -> bool;
  /** Admin RPC preparation helpers (caller holds latch_); split to keep handlers short. */
  auto PrepareMembershipChangeLocked(const MembershipChangeRequest &request,
                                     std::vector<MembershipMember> *probe_members, MembershipChangeReply *reply) const
      -> bool;
  auto ValidateAddLearnerRequestLocked(const MembershipChangeRequest &request, MembershipChangeReply *reply) const
      -> bool;
  auto BuildMembershipCandidateLocked(const MembershipChangeRequest &request, MembershipConfig *candidate,
                                      MembershipChangeReply *reply) const -> bool;
  /** Admin handler body (capability gate + atomic config append); use HandleMembershipChange for metrics. */
  auto HandleMembershipChangeInternal(const MembershipChangeRequest &request) -> MembershipChangeReply;
  /** Append a CONFIG entry with WAL persistence; caller holds latch_ and log_append_latch_ (see cpp). */
  auto AppendConfigEntryLocked(WalEntry *entry, const char *reason) -> bool;
  /** Leader only: if a committed joint config has no C_new appended yet, append it (one attempt). */
  auto MaybeAppendCNew() -> bool;
  auto WaitForCommitIndex(int index, int term, int timeout_ms) -> bool;
  auto QueueSnapshotLocked(int peer, std::vector<int> *need_snapshot) -> bool;
  void RecordSnapshotUnavailableLocked(int peer, const std::string &reason);
  auto RejectMembershipProposal(ProposeReply *reply, std::chrono::steady_clock::time_point started) -> ProposeReply;
  auto TryRestoreV1SnapshotForRecovery(int *base_index, int *base_term, bool *state_restored, std::string *error)
      -> bool;
  auto RestoreV2SnapshotForRecovery(const SnapshotSelection &selection, bool *state_restored, std::string *error)
      -> bool;

  // ===== S5d：leader 循环 / 客户端路径的私有主体 =====

  /** Raft 定时器线程主体（原 ReplicaServer::RaftLoop）：10ms 轮询 / CheckQuorum / 心跳节奏逐字保留。 */
  void RaftLoop();
  /** Leader tick helper (CheckQuorum + heartbeat + auto C_new flag); caller holds latch_. */
  void LeaderLoopTickLocked(std::chrono::steady_clock::time_point now, bool *replicate, bool *auto_complete_c_new);
  /** Send RequestVote (or PreVote) to all peers in voter_ids; false = abort election on higher term. */
  auto RequestVotesFromPeers(int term, int last_index, int last_term, bool pre_vote, const std::vector<int> &voter_ids,
                             std::vector<int> *granted) -> bool;
  /** Abort an election after a peer answered a vote/pre-vote with a higher term. */
  auto AbortElectionOnHigherVoteTerm(bool pre_vote, int term, int reply_term) -> void;
  /** 两阶段选举（原 ReplicaServer::StartElection）：PreVote → 正式选举 → no-op 提交。 */
  auto StartElection() -> bool;
  /**
   * leader 侧一轮复制（原 ReplicaServer::ReplicateOnce）：latch_ 内组包 → 锁外逐 peer
   * RPC → 锁外 SendToPeer → 每回包重取 latch_；禁止合并临界区（C15-4 第 2 条）。
   */
  void ReplicateOnce();

  // ===== S5b：*Locked 辅助方法（调用方必须持有 latch_，与迁移前 ReplicaServer 契约一致）=====

  /**
   * 方向一 C5：可注入单调时钟的读取点（生产 = steady_clock::now()）。
   *
   * 调用方**不得**持 latch_：注入实现（测试）可能取自己的锁；这里只做一次函数调用，
   * 不碰 RaftNode 状态，因此无锁调用是安全的。
   */
  auto MonotonicNow() const -> std::chrono::steady_clock::time_point;

  /**
   * 把点名指定的 (term, voted_for) 落盘（原 PersistHardStateLocked 的"落盘"一半）。
   *
   * 方向一 C5（I4/I5 先落盘再产生外部效果）：term/vote 变更路径**先**用目标值调用本函数，
   * 成功后才改内存 RaftState 并对外回复；失败则内存保持与磁盘一致（回滚语义），
   * 调用方不得发出 granted/ACK。`deps_.hard_state == nullptr`（纯内存语义）视为成功。
   * 调用方必须持有 latch_（E1 锁内 fsync 例外保持）。
   */
  auto PersistTermVoteLocked(int term, int voted_for) -> bool;
  /**
   * 把 (currentTerm, votedFor) 落盘（原 ReplicaServer::PersistHardStateLocked）。
   *
   * INVARIANT（E1）：hard-state fsync 在 latch_ 内完成——"先落盘再 ACK"依赖它与 term/vote
   * 更新同临界区；C15-3 的禁止清单在此有唯一例外，不得移到锁外。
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
   * 收到更高 term 的统一降级收口（I4：先落盘再产生外部效果）。
   *
   * 调用方必须持有 latch_：
   *   1) **先**把目标 (term, voted_for) 写入 HST1 并 fsync（失败 = 返回 false）；
   *   2) 成功后才把内存 RaftState 切到新任期（StepDown）并统一清理（BecomeFollowerLocked：
   *      current_term_committed_=false、lease 失效、重置选举 deadline）。
   * 落盘失败时**内存 term/vote 保持与磁盘一致**（不制造撕裂），但立即作废 leader 契约
   * （role→FOLLOWER、清 committed/lease）——宁可不服务也不当旧 leader；返回 false 表示没落盘，
   * 调用方绝不能把 granted=true / 成功回复 / 成功 ACK 发出去。
   * `voted_for` 默认 -1（抬 term 清票）；投票路径用 `voted_for = candidate` 把"抬 term + 记票"
   * 合并成一次 fsync（Batcher 语义不变，外部效果仍严格在落盘之后）。
   * 调用契约：term 必须严格大于当前 term；同 term 降级请用 BecomeFollowerLocked。
   */
  auto StepDownLocked(int term, int leader_id, int voted_for = -1) -> bool;
  /**
   * 方向一 C5：正式选举的"抬 term + 投自己"统一入口（调用方必须持有 latch_）。
   *
   * 与 StepDownLocked 同一套"先落盘再改内存"语义：先把 (term+1, self) fsync 到 HST1，
   * 成功后才把内存切成 CANDIDATE/新 term/自投票，并清 current_term_committed_、失效 lease、
   * 重置选举 deadline；落盘失败则**不抬内存 term**（与磁盘一致），退回 FOLLOWER 并作废
   * leader 契约后返回 false（调用方不得再发 RequestVote）。
   */
  auto BecomeCandidateLocked() -> bool;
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
  auto QuorumAckedInCurrentTermLocked(int term, const std::vector<int> &acked_ids) -> bool;
  /** Renew the leader lease only in a stable simple config with a voter-majority ack set. */
  void RenewLeaseIfQuorumLocked(int round_term, const std::vector<int> &round_acked);

  /**
   * R-INV-14：leader lease 的时钟安全边界（调用方必须持有 latch_）。
   *
   * 要求 `lease_duration + max_clock_drift + RTT < election_timeout`（严格小于），
   * RTT 上界取 `heartbeat_ms_`（一轮心跳必须在心跳周期内完成）。不满足时：
   *   - `SetLeaseReadEnabled(true)` 直接拒绝开启（保持关闭并告警）；
   *   - `LeaseValid()` 恒 false，`ReplicateOnce` 不续约；
   * 否则 follower 可能在旧 leader 的 lease 未过期时选出新 leader，lease 读会返回过期值。
   */
  auto LeaseConfigSafeLocked() const -> bool;

  /**
   * 方向一 C5：lease 有效性的**唯一判定**（调用方必须持有 latch_）。
   *
   * 条件：lease 已开启 && 配置安全 && role==LEADER && current_term_committed_ &&
   * `lease_term_ == current_term` && **`now + max_clock_drift_ms_ < lease_expiry_`**。
   *
   * 为什么到期判定要加 `max_clock_drift`：lease_expiry_ 是**本节点单调钟**口径，
   * 对端可能在真实时间 `L + drift` 后才判定本 lease 结束；本节点若恰好时钟偏慢，
   * 真实时间可能比自己以为的晚 drift。把漂移加在"已用时间"上（等价于提前 drift 到期）
   * 才能保证真实时间内 `now_real < renewal_real + L`，即新 leader 被选出之前本节点已停止
   * lease 读。单调钟只会被向前推进，因此漂移/跳变只可能**缩短** lease，不可能延长。
   */
  auto LeaseValidLocked() const -> bool;

  /**
   * R-INV-14：配置 setter 改动后重校验 lease；不安全则关闭 lease 并告警。
   * 调用方必须持有 latch_。
   */
  void RevalidateLeaseLocked();

  // ===== Raft 状态 / 锁 / 指标字段（唯一实例；声明顺序与原 ReplicaServer 成员一致）=====
  //
  // 单锁不变量（doc15 C15-1）：全仓只有一把保护 RaftState 的锁 latch_（同一 mutex 对象，
  // 不存在"新锁 + 旧锁"并存窗口）；apply_latch_ / apply_mutex_ / log_append_latch_ 的分工
  // 与偏序见 tcp_transport.h 顶部 C15-2。
  // 网络、装配、SQL、生命周期字段仍留在 ReplicaServer；但 raft_thread_ 的创建 / join 归本类
  // 的 StartRaft/StopRaft，线程对象与所有权都不外移。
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
  /**
   * 方向一 C2（G1）：状态机 apply 失败次数（内部计数，不注册 metrics）。
   *
   * 写入点只有 ApplyCommitted 的异常路径（apply_mutex_ 串行区），读取用于健康检查 /
   * 测试断言；与 persist_errors_ 分开，避免把"状态机异常"误报成"磁盘故障"。
   */
  std::atomic<int> apply_errors_{0};
  /**
   * 节点级 fatal fence（一旦置位，本进程内不再清除；重启即新对象）。
   *
   * 置位点：InstallBase / v1 InstallSnapshot 的 WAL reset 失败，以及成员配置链推进失败
   * （FenceMembershipLocked 同步置位，复用既有的 SQL/快照/复制检查）；读侧用 acquire load。
   */
  std::atomic<bool> install_fenced_{false};
  /** fence 原因（install_fenced_ 为 true 后只写一次；读侧在 latch_ 内拷贝）。 */
  std::string install_fence_reason_;
  /** 成员配置 fatal fence（只增不减；独立于安装 fence，便于区分原因）。 */
  std::atomic<bool> membership_fenced_{false};
  /** 成员配置 fence 原因（首次置位时在 latch_ 内写入；读侧在 latch_ 内拷贝）。 */
  std::string membership_fence_reason_;
  /** 已被快照覆盖、可以从 WAL 里回收的最后一条下标（指标用）。 */
  std::atomic<int> wal_base_index_{0};
  Counter wal_compactions_total_;  // WAL 回收次数

  /**
   * R-INV-08：串行化"读 last_applied_ + 取 entries + ApplyBatch + 写回 last_applied_"。
   * 三个调用点（raft 的 ReplicateOnce、客户端 Propose、worker 的 Apply/AppendEntries）没有它时
   * 会读到同一 last_applied_=k 并各自 Apply 同一批 (k,T] → 非幂等状态机重复生效。
   * R-SNAP-10：同时是 TakeSnapshot 的 apply_guard（经 ApplyMutex() 借用），保证快照标号与内容
   * 同刻，且与 ApplyCommitted 串行。
   * WHY 独立成锁：latch_ 必须把 ApplyBatch 留在锁外（apply 慢不能阻塞选举/心跳/复制）；
   * apply_latch_ 只覆盖 follower 的整条 AppendEntries 且 Apply() 内部已持有，再取会自死锁。
   * 锁序：apply_latch_ / apply_mutex_ → latch_ → StateMachineHost::latch_；持 apply_mutex_ 期间
   * 只有内存 apply + 两次极短 latch_ 区间，RPC / 快照发送一律在临界区外。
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
  /** P0-5：Raft 循环线程是否已启动（`/readyz` 用；只增删于 StartRaft/StopRaft）。 */
  std::atomic<bool> raft_started_{false};
  std::chrono::steady_clock::time_point election_deadline_{};
  std::chrono::steady_clock::time_point leader_since_{};
  std::chrono::steady_clock::time_point last_round_{};
  std::vector<std::chrono::steady_clock::time_point> last_ack_;
  std::vector<int> next_index_;
  std::vector<int> match_index_;
  /** leader 当选后先提交一条 no-op；提交前 commit_index 不能用于线性一致读。 */
  bool current_term_committed_{false};
  /**
   * 是否启用 leader lease 读快路径（默认关闭）；开启时经 LeaseConfigSafeLocked() 校验，
   * 有效性由 LeaseValidLocked() 判定。
   */
  bool lease_read_enabled_{false};
  int lease_duration_ms_{150};
  int max_clock_drift_ms_{20};
  std::chrono::steady_clock::time_point lease_expiry_{};
  int lease_term_{-1};
  /** Config revision at which the current lease was renewed (membership mode lease gate). */
  int lease_config_revision_{-1};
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
  /** M4 membership change outcome counters (registered by ReplicaServer::SetMetrics). */
  Counter membership_changes_total_;
  Counter membership_change_failures_total_;
  Counter membership_capability_rejects_total_;
  Histogram propose_latency_{std::vector<double>{0.001, 0.005, 0.01, 0.05, 0.1, 0.5, 1.0, 2.0, 5.0}};
  /** 组提交等待 + fsync 的端到端耗时（Apply/Propose 路径）。 */
  Histogram wal_append_latency_;
  /** 节点 id（= ReplicaServer::id_）：装配期注入，只读；用于 election deadline 偏置与多数派计算。 */
  int node_id_{0};
  /** LogStore 绑定：默认 = &log_（本类拥有）；借用构造 = 外部日志（不拥有）。 */
  LogStore *bound_log_{nullptr};
  /**
   * 方向一 C4（恢复确定性）：最近一次 RecoverFromWal 的只读诊断。
   *
   * 恢复在启动期单线程执行（Start 之前），写入不需要加锁；`RecoveryDiag()` 拷贝时持 latch_
   * 只是为了给"恢复之后再读"的调用方一个确定的 happens-before。
   */
  RecoveryDiagnostics recovery_diag_{};
  /** 借来的依赖指针（非拥有）；生命周期见 RaftDeps 注释。 */
  RaftDeps deps_;

  // ---- M1：成员配置（三态 latest/committed/applied；唯一真相 = 日志 + 快照 CONFIG）----
  bool membership_enabled_{false};
  bool bootstrap_explicit_{true};
  bool bootstrap_implicit_single_{false};
  bool ever_member_{false};
  MembershipConfig bootstrap_config_;
  MembershipConfig latest_config_;
  MembershipConfig committed_config_;
  MembershipConfig applied_config_;
  int committed_scanned_{0};
  int applied_scanned_{0};
  std::string join_host_;
  int join_port_{0};
  std::string advertise_host_;
  int advertise_port_{0};
  std::chrono::steady_clock::time_point next_join_attempt_{};
  std::uint64_t snapshot_unavailable_total_{0};
  std::string snapshot_unavailable_reason_;
};

}  // namespace bustub::replication
