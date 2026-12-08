//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// tcp_transport.h
//
// Identification: src/include/replication/tcp_transport.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <array>
#include <atomic>   // NOLINT
#include <chrono>   // NOLINT
#include <cstddef>  // NOLINT
#include <cstdint>
#include <functional>
#include <string>
#include <memory>  // NOLINT
#include <mutex>   // NOLINT
#include <thread>  // NOLINT
#include <vector>

#include "replication/log_store.h"
#include "replication/metrics.h"
#include "replication/raft_messages.h"
#include "replication/raft_state.h"
#include "replication/raft_types.h"
#include "replication/state_machine_host.h"
#include "replication/snapshot_service.h"
#include "replication/raft_transport.h"
#include "replication/rpc_metrics.h"
#include "replication/wal_entry.h"

namespace bustub::replication {

class WalFile;
class WalStorage;
class StateMachine;
class SnapshotStore;
class HardState;
class WalWriter;
class SnapshotFile;
class TcpTransport;  // ReplicaServer 只持有指针；完整定义在本头文件后半部分

/** 客户端写请求：把一条记录提交给当前 leader。 */
struct ProposeRequest {
  std::string payload;
  lsn_t lsn{INVALID_LSN};
};

struct ProposeReply {
  int term{0};
  bool success{false};
  int index{-1};
  int leader_id{-1};
};

/** 线性一致性读：只由 leader 回答，且要等 state machine 追上读点。 */
struct QueryRequest {
  int term{0};
  std::string key;
};

struct QueryReply {
  int term{0};
  bool success{false};
  bool found{false};
  std::string value;
  int leader_id{-1};
  int read_index{-1};
};

/**
 * 演示/测试用：让收到请求的节点修改自己 transport 上“发往某个 peer 方向”的故障注入。
 * 只影响该节点的出站 RPC；调用方（raftctl/控制台）到该节点的入站连接不受影响，方便恢复。
 */
struct PeerFaultsRequest {
  int peer{-1};
  bool partition{false};
  int drop_every_nth{0};
  int delay_ms{0};
};

struct PeerFaultsReply {
  bool success{false};
  std::uint64_t dropped{0};  // 该 transport 累计被注入丢掉的 RPC 数
};

/** 管理 RPC：让目标节点立刻打一代快照（在线备份用），返回 index/bytes。 */
struct TakeSnapshotReply {
  int term{0};
  int index{0};
  std::uint64_t bytes{0};
  bool success{false};
};

/** SQL 查询/写入 RPC（bustub-replica 用；普通 Raft 不依赖它）。 */
enum class SqlReadPolicy : std::uint8_t {
  kLeaderReadIndex = 0,   // 默认：leader + 严格 ReadIndex
  kLeaderStale = 1,       // 显式旧读
  kFollowerReadIndex = 2, // follower + min_apply_index
};

struct SqlRequest {
  std::uint64_t request_id{0};
  bool allow_follower_read{false};
  bool request_read_index{false};
  bool request_txn_status{false};
  SqlReadPolicy read_policy{SqlReadPolicy::kLeaderReadIndex};
  std::uint64_t min_apply_index{0};
  std::string client_id;
  std::string txn_id;
  std::string sql;
};

struct SqlReply {
  bool success{false};
  bool not_leader{false};
  bool not_ready{false};
  bool stale{false};
  int leader_id{-1};
  int term{0};
  std::uint64_t read_index{0};
  std::uint64_t applied_index{0};
  int txn_status{0};
  std::string txn_id;
  std::string output;
  std::string error;
};

/**
 * RAII 包装：析构时自动关闭 socket。
 *
 * 值用 uintptr_t 存，避免把平台相关的 Socket 类型（int / SOCKET）暴露到头文件。
 * 禁止拷贝、允许移动：socket 是独占资源，拷贝会导致 double close。
 */
class SocketHandle {
 public:
  SocketHandle() = default;
  explicit SocketHandle(std::uintptr_t value) : value_(value) {}
  ~SocketHandle();

  SocketHandle(const SocketHandle &) = delete;
  auto operator=(const SocketHandle &) -> SocketHandle & = delete;

  SocketHandle(SocketHandle &&other) noexcept;
  auto operator=(SocketHandle &&other) noexcept -> SocketHandle &;

  auto Get() const -> std::uintptr_t { return value_; }
  auto Valid() const -> bool { return value_ != 0; }

  /** 放弃所有权：返回原始值，析构时不再关闭。 */
  auto Release() -> std::uintptr_t;

  /** 关闭当前 socket（如果有），接管新值。 */
  void Reset(std::uintptr_t value = 0);

 private:
  std::uintptr_t value_{0};
};

/** 服务端自报的状态（观测用：日志/提交/任期 + 连接与请求计数 + 运行时长）。 */
struct ReplicaStats {
  int log_size{0};
  int commit_index{0};
  int term{0};
  std::uint32_t connections{0};
  std::uint64_t requests{0};
  std::uint64_t rejected{0};
  std::uint64_t uptime_ms{0};
  // v4 追加字段：老节点不返回时保持 -1（解码器对尾部字段是"有就读、没有就默认"）。
  int leader_id{-1};
  int role{-1};  // 0 follower / 1 candidate / 2 leader
};

/**
 * A replica that owns its log and serves AppendEntries over TCP.
 *
 * Each instance listens on its own loopback port and runs a server thread, so
 * replication traffic really goes through the socket stack (serialization +
 * syscalls + latency) instead of touching another object's memory.
 *
 * To run replicas as separate processes, this class only needs to be moved into
 * its own executable: the protocol is already byte-oriented.
 */
class ReplicaServer {
 public:
  ReplicaServer(int id, int port);
  ~ReplicaServer();

  ReplicaServer(const ReplicaServer &) = delete;
  auto operator=(const ReplicaServer &) -> ReplicaServer & = delete;

  /** Bind + listen + start the serve thread. Returns false if the port cannot be bound. */
  auto Start() -> bool;
  void Stop();

  auto LogSize() -> int;
  auto CommitIndex() -> int;
  auto Term() -> int;
  auto Id() const -> int { return id_; }
  auto Port() const -> int { return port_; }

  /** 当前仍在服务的连接数（诊断用：短连接查询必须被回收，不能越攒越多）。 */
  auto ConnectionCount() -> size_t;

  /** 内存里实际保留的日志条目数（压缩后应远小于 LogSize）。 */
  auto InMemoryLogSize() -> std::size_t;

  /** 同时服务的连接上限（超过时回 busy + 关闭，形成背压而不是无限建线程）。 */
  void SetMaxConnections(std::size_t max_connections) { max_connections_ = max_connections; }
  auto MaxConnections() const -> std::size_t { return max_connections_; }

  /** 被背压拒绝的连接数。 */
  auto RejectedCount() const -> std::uint64_t { return rejected_.load(); }

  /** 处理过的请求帧数（AppendEntries + 状态查询）。 */
  auto RequestCount() const -> std::uint64_t { return requests_.load(); }

  /** 一次性取走全部状态（demo/测试/排障用）。 */
  auto Stats() -> ReplicaStats;

  // ---- P0-1：日志持久化（先 fsync 再回 ACK）----
  /** 挂上落盘后端并创建组提交 writer；nullptr = 不持久化（默认，测试/内存模式）。 */
  void SetWalStorage(WalStorage *wal_storage);
  /** 兼容单文件实现：等价于 SetWalStorage(wal_file)。 */
  void SetWalFile(WalFile *wal_file);
  /** 启动时把磁盘日志（快照 + WAL 尾部）装回内存；必须在 Start() 之前调用。 */
  auto RecoverFromWal(std::string *error) -> bool;

  /**
   * 回收 WAL：`<= upto_index` 的日志已经进了快照，整段删除即可。
   * 与写操作串行，重复调用安全。
   */
  auto CompactWal(int upto_index) -> bool;

  /** 挂上快照文件：安装快照时把前缀写到这里，重启时先读它。 */
  void SetSnapshotFile(SnapshotFile *snapshot_file) { snapshot_file_ = snapshot_file; }

  // ---- P3：状态机快照 ----
  /** 挂上状态机：已提交的日志会按顺序 Apply 到这里。 */
  using SqlHandler = std::function<SqlReply(const SqlRequest &)>;
  /** 挂上 SQL 处理器；只有 bustub-replica 会设置。 */
  void SetSqlHandler(SqlHandler handler) { sql_handler_ = std::move(handler); }

  void SetStateMachine(StateMachine *state_machine);
  /** 挂上快照存储（v2 世代目录）；与状态机同时挂上才启用"真快照"。 */
  void SetSnapshotStore(SnapshotStore *snapshot_store);
  /**
   * 打一份快照：stop-the-world 序列化状态 → 落盘 → 回收 WAL。
   * 返回快照覆盖到的下标；-1 表示没打（没挂状态机/存储、或序列化失败）。
   */
  auto TakeSnapshot() -> int;
  /** 已经 Apply 到状态机的最后一条下标。 */
  auto LastApplied() -> int;
  /**
   * 当前任期是否已经提交过一条日志（leader no-op）；未提交前不允许线性一致读。
   * R-INV-04 契约：只有"本节点是 LEADER 且本任期已提交"才返回 true；
   * follower / candidate 恒为 false（降级后即使内部清理有遗漏也不外泄脏状态）。
   */
  auto CurrentTermCommitted() -> bool;
  /** 最新快照覆盖到的下标（0 = 没有快照）。 */
  auto SnapshotIndex() -> int;
  /** 快照字节数（指标用）。 */
  auto SnapshotBytes() -> std::uint64_t;
  /**
   * 每轮复制最多发几块快照（默认 8 ≈ 512 KiB）。
   * 发不完不会阻塞：进度记在 per-peer offset 上，下一轮续传。
   */
  void SetSnapshotChunkBudget(int chunks) { snapshot_service_->SetChunkBudget(chunks); }
  /** 落盘失败次数（>0 说明磁盘路径不健康）。 */
  auto PersistErrors() const -> int { return persist_errors_.load(); }

  /** 实际 fsync 次数（组提交效果指标）。 */
  auto WalFsyncCount() const -> std::uint64_t;

  // ---- P0-2：Raft hard state（term + voted_for，投票前先落盘）----
  void SetHardState(HardState *hard_state) { hard_state_ = hard_state; }
  auto LoadHardState(std::string *error) -> bool;
  /** follower 侧投票；返回 granted=true 之前一定已经 fsync 过投票记录。 */
  auto Vote(const RequestVoteRequest &request) -> RequestVoteReply;

  /** follower 侧安装快照：用前缀替换本地日志，并原子重写 WAL 文件（全程持 apply_latch_）。 */
  auto InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply;

  /**
   * follower 侧分块安装（P3-B）：追加一块，最后一块时恢复状态机 + publish 快照 + 推进 base。
   *
   * R-SNAP-01 契约：与 v1 InstallSnapshot 一致，整条分块安装（含 SnapshotService::InstallChunk
   * 内的 RestoreFromFile/SaveFromFile/install_base/SetPosition）都在 apply_latch_ 下执行，
   * 因此与 follower 的 AppendEntries/Apply 串行；install_base 只允许把 commit/applied 往前推。
   *
   * 收尾顺序（R-SNAP-04/R-SNAP-03）：restore 先校验状态机能接受 payload，再 publish 一代快照，
   * 最后才 install_base 推进 log/WAL base（Reset WAL 是破坏性步骤）。任一步失败都
   * reply.success=false 且不推进 SetPosition；restore 失败不会在 SnapshotStore 里留下
   * "装不上"的快照，WAL reset 失败会持久化计数（persist_errors）并让 leader 重试。
   *
   * R-SNAP-02：adopt_leader（hard-state fsync）只在 stage 起点或块 term 变化时调用；
   * adopt 失败时 reply.term 一定带出本节点当前 term（B4 残留 / C5）。
   */
  auto InstallSnapshotChunk(const SnapshotChunkRequest &request) -> SnapshotChunkReply;

  // ---- 对称 Raft 节点 ----
  /** 配置集群：ports[id] 是节点 id 的监听端口（自己那一项可以留空/填自己端口）。 */
  void SetClusterPorts(std::vector<int> ports);
  /** 出站 RPC 用的 transport（索引按节点 id）。 */
  void SetTransport(RaftTransport *transport);

  /** 共享密钥认证；空表示关闭认证（测试/旧协议兼容）。 */
  void SetAuthToken(std::string token);

  /** 故障注入 RPC 默认关闭；只有显式打开才允许远程调用 SetPeerFaults。 */
  void SetFaultInjectionEnabled(bool enabled) { fault_injection_enabled_ = enabled; }

  /** leader lease 读：默认关闭；打开前必须满足 L + clock_drift + RTT < election_timeout。 */
  void SetLeaseReadEnabled(bool enabled);
  void SetLeaseDurationMs(int ms);
  void SetMaxClockDriftMs(int ms);

  /** 当前 lease 是否可用于本地快照读（测试/指标用）。 */
  auto LeaseValid() -> bool;
  auto LeaseReads() -> std::uint64_t { return lease_reads_total_.Value(); }
  auto LeaseFallbacks() -> std::uint64_t { return readindex_fallbacks_total_.Value(); }
  /**
   * 绑定的本地地址（默认 127.0.0.1）。
   * 跨机部署时改成 0.0.0.0 或节点自己的内网地址；必须在 Start() 之前调用。
   */
  void SetBindAddress(std::string address) { bind_address_ = std::move(address); }
  /** 启动选举/心跳定时器（所有节点都跑，没有"只当 leader"的特殊进程）。 */
  void StartRaft();

  /** 注册 Prometheus 指标（在 SetClusterPorts 之后调用，peer 标签才齐）。 */
  void SetMetrics(MetricsRegistry *metrics);

  void SetHeartbeatMs(int ms) { heartbeat_ms_ = ms; }
  void SetElectionTimeoutMs(int ms) { election_timeout_ms_ = ms; }

  /** 诊断：某个 peer 的 match/next 下标与最近一次成功通信的秒数（-1 = 从未）。 */
  auto PeerMatchIndex(int peer) -> int;
  auto PeerNextIndex(int peer) -> int;
  auto PeerLastAckSeconds(int peer) -> double;
  void StopRaft();

  /**
   * 优雅停机：停选举/心跳 → 关监听与连接 → 排空并停组提交线程。
   * 幂等；返回后不会再有任何后台线程碰 WAL。
   */
  void Shutdown();

  auto GetRole() -> Role;
  auto LeaderId() -> int;

  /** 客户端写：只有 leader 接受；返回 index，失败时 reply 里带 leader 提示。 */
  auto Propose(const std::string &payload, lsn_t lsn) -> ProposeReply;

  /**
   * 客户端读（线性一致性读的简化版 ReadIndex）：
   * leader 记录当前 commit_index 作为读点，等 `last_applied >= 读点` 再读状态机。
   */
  auto Query(const QueryRequest &request) -> QueryReply;

  /** SQL 请求：交给 SetSqlHandler 注册的处理器；未注册时返回 not_leader。 */
  auto HandleSql(const SqlRequest &request) -> SqlReply;

  /** 设置本节点 transport 上某个 peer 方向的故障注入（演示/测试 RPC，无认证）。 */
  auto SetPeerFaults(const PeerFaultsRequest &request) -> PeerFaultsReply;

 private:
  void ServeLoop();
  void ServeConnection(std::uintptr_t connection);
  auto Apply(const AppendEntriesRequest &request) -> AppendEntriesReply;
  /** 把 `last_applied_+1 .. commit_index_` 交给状态机（调用方不持 latch_）。 */
  void ApplyCommitted();
  /** leader 侧：把本地最新快照分块发给某个 follower；返回 false 表示这次没发完。 */
  auto SendSnapshotToPeer(int peer) -> bool;
  /** 读本地最新快照（没有就先打一份）；返回 false 表示没有可发的快照。 */
  auto LoadSnapshotForSend(int *index, int *term, std::string *state_path, std::uint64_t *state_size) -> bool;

  int id_;
  int port_;
  std::string bind_address_{"127.0.0.1"};
  std::mutex latch_;
  LogStore log_;  // 逻辑下标从 1 开始；安装快照后 base_index_ 之前的条目不占内存
  int commit_index_{0};

  WalStorage *wal_storage_{nullptr};
  SnapshotFile *snapshot_file_{nullptr};
  HardState *hard_state_{nullptr};
  std::unique_ptr<WalWriter> wal_writer_;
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

  // ---- P3：状态机 + 快照 ----
  std::unique_ptr<StateMachineHost> state_machine_host_;
  std::unique_ptr<SnapshotService> snapshot_service_;
  /** SQL 处理器（bustub-replica 专用；普通 replicationd 为 nullptr）。 */
  SqlHandler sql_handler_;
  SnapshotStore *snapshot_store_{nullptr};
  /**
   * R-INV-08：串行化"读 last_applied_ + 取 entries + ApplyBatch + 写回 last_applied_"。
   *
   * 三个调用点都会进 ApplyCommitted()：raft 线程的 ReplicateOnce()、客户端 Propose() 线程、
   * 以及 worker 线程的 Apply()（AppendEntries）。没有串行化时，两个调用者会读到同一个
   * last_applied_ = k 和同一个 commit_index_ = T，然后各自 Apply 同一批 (k, T]；非幂等
   * 状态机（计数器 / LogPrefixStateMachine）就会重复生效，LastApplied 也会抖动。
   *
   * 必须是一把独立的锁，不能复用现有两把：
   *   - latch_：ApplyBatch 故意放在 latch_ 外（apply 慢不阻塞选举/心跳/复制）；把 latch_ 扩到
   *     整个 apply 临界区会把这个设计退化掉，而且 Propose/ReplicateOnce 的其它区间也要 latch_；
   *   - apply_latch_：它只覆盖 follower 的整条 AppendEntries（leader 侧的 Propose/ReplicateOnce
   *     完全不受它保护），且 Apply() 内部已经持有它，再取会自死锁。
   *
   * 锁序（全程唯一，与 docs/整合/13 §1.2 的 L0→L1→L2 兼容）：
   *   apply_latch_ / apply_mutex_ → latch_ → StateMachineHost::latch_
   *   （Apply() 的嵌套方向固定为 apply_latch_ → apply_mutex_；没有反方向路径。）
   *
   * 持 apply_mutex_ 期间只做内存 apply + 两次极短的 latch_ 区间，绝不调用会阻塞的
   * RPC / 快照发送：那些动作都在本临界区之外（见 tcp_transport.cpp 的 ApplyCommitted）。
   */
  std::mutex apply_mutex_;

  /**
   * 已 Apply 到状态机的最高下标。读写都在持有 latch_（且 ApplyCommitted 另持 apply_mutex_）时进行；
   * "Apply 与快照序列化不交错"由 StateMachineHost::latch_ 保证（ApplyBatch / Serialize 互斥）。
   */
  int last_applied_{0};
  Counter snapshots_total_;
  Counter install_snapshots_total_;

  // ---- P3-B：快照指标存储（SnapshotService 通过 SnapshotMetrics 借用同一份计数器）----
  Counter snapshot_chunks_total_;
  Counter snapshot_bytes_sent_total_;
  Histogram install_snapshot_latency_{std::vector<double>{0.005, 0.01, 0.05, 0.1, 0.5, 1.0, 5.0}};

  /**
   * R-INV-04：所有"没有更高 term"的降级收口（调用方必须持有 latch_）。
   *
   * 与 StepDownLocked 的区别：term / votedFor 不变，所以不落盘；但 leader 相关的
   * 易失状态必须一起清理，避免 follower 上残留 leader 契约：
   *   - role = FOLLOWER（candidate / leader 一律退回 follower）；
   *   - leader_id = 传入值（-1 = 未知 leader）；
   *   - current_term_committed_ = false（本任期不再代表"已提交过日志"）；
   *   - lease 失效（lease_term_ = -1）；
   *   - 重置选举 deadline（给新 leader 留出第一轮心跳的时间）。
   *
   * 使用路径：CheckQuorum 退位、PreVote / 正式投票失败、选举 hard-state 落盘失败、
   * no-op 落盘失败、同 term AppendEntries 让位、同 term 快照 adopt 等。
   */
  void BecomeFollowerLocked(int leader_id);

  /**
   * P0-1：收到更高 term 时统一的降级收口（调用方必须持有 latch_）。
   *
   * 做齐 Raft Figure 2 的 term 变更语义：raft_state_.StepDown(term, leader_id)
   * 一次收口 currentTerm/votedFor/role/leaderId（votedFor 清 -1、role 降 FOLLOWER），
   * 再清 current_term_committed_、失效 lease、重置选举 deadline；返回 false 表示
   * hard state 没落盘——调用方绝不能把 granted=true / 成功回复发出去。
   *
   * 调用契约：term 必须严格大于当前 term；同 term 降级请用 BecomeFollowerLocked。
   */
  auto StepDownLocked(int term, int leader_id) -> bool;

  auto PersistHardStateLocked() -> bool;

  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::mutex stop_latch_;
  bool stopped_{false};
  std::chrono::steady_clock::time_point started_at_{};
  std::atomic<std::size_t> max_connections_{128};
  std::atomic<std::uint64_t> requests_{0};
  std::atomic<std::uint64_t> rejected_{0};
  Counter requests_total_;
  Counter rejected_total_;
  SocketHandle listen_socket_;

  // 并发连接支持：leader 的长连接 + 状态查询的短连接可以同时服务
  std::mutex connections_latch_;
  std::vector<SocketHandle> connections_;

  /** 一条连接对应一个 worker；done 让 ServeLoop 能回收已经退出的线程（长跑服务端不能只建不收）。 */
  struct Worker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };
  std::vector<Worker> workers_;
  void ReapWorkers();

  // ---- 对称 Raft 节点状态 ----
  std::vector<int> cluster_ports_;
  RaftTransport *transport_{nullptr};
  std::string auth_token_;
  bool fault_injection_enabled_{false};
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

  auto InvalidateLeaseLocked() -> void { lease_term_ = -1; }
  int heartbeat_ms_{50};
  int election_timeout_ms_{300};

  // ---- metrics ----
  MetricsRegistry *metrics_{nullptr};
  Counter appends_total_;
  Counter append_rejects_total_;
  Counter elections_total_;
  Counter leader_changes_total_;
  Counter propose_failures_total_;
  Histogram propose_latency_{std::vector<double>{0.001, 0.005, 0.01, 0.05, 0.1, 0.5, 1.0, 2.0, 5.0}};
  /** 组提交等待 + fsync 的端到端耗时（Apply/Propose 路径）。 */
  Histogram wal_append_latency_;
  /** SendSnapshotToPeer 一轮（预算内若发不完就是一轮）的耗时。 */
  Histogram snapshot_send_latency_;

  void RaftLoop();
  void ResetElectionDeadlineLocked();
  auto StartElection() -> bool;
  void ReplicateOnce();
  void AdvanceCommitLocked();
  auto MajorityIndexLocked() -> int;
};

/** Client side: sends AppendEntries to remote replicas over TCP. */
class TcpTransport : public RaftTransport, public RpcMetricsPort {
 public:
  explicit TcpTransport(std::vector<int> ports);
  ~TcpTransport() override;

  TcpTransport(const TcpTransport &) = delete;
  auto operator=(const TcpTransport &) -> TcpTransport & = delete;

  /** Returns false on connection/send/receive failure (treated like a dropped RPC). */
  auto SendAppendEntries(int follower, const AppendEntriesRequest &request, AppendEntriesReply *reply)
      -> bool override;

  /** Ask a remote replica for its log size / commit index (used by demos and diagnostics). */
  auto QueryStatus(int follower, int *log_size, int *commit_index) -> bool;

  /** 取完整状态（QueryStatus 的老三样 + 连接/请求/拒绝/uptime）。 */
  auto QueryStats(int follower, ReplicaStats *stats) -> bool;

  /** 向某个副本拉票（RequestVote RPC）。 */
  auto RequestVote(int follower, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool override;

  /** 发一个快照给某个落后太多的副本（InstallSnapshot RPC）。 */
  auto InstallSnapshot(int follower, const SnapshotRequest &request, SnapshotReply *reply) -> bool override;

  /** 分块发快照：一次一块，失败时按 reply.next_offset 续传。 */
  auto InstallSnapshotChunk(int follower, const SnapshotChunkRequest &request, SnapshotChunkReply *reply)
      -> bool override;

  /** 客户端写：把记录提交给某个节点（不是 leader 时 reply 里带 leader 提示）。 */
  auto Propose(int node, const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool;

  /** SQL 请求（bustub-sql-client 用）。 */
  auto SqlQuery(int node, const SqlRequest &request, SqlReply *reply) -> bool;

  /** 客户端读：问某个节点要 key 的当前值（只有 leader 会成功）。 */
  auto Query(int node, const QueryRequest &request, QueryReply *reply) -> bool;

  /** 管理 RPC：让目标节点立刻打一代快照，返回 index/bytes。 */
  auto TakeSnapshot(int node, TakeSnapshotReply *reply) -> bool;

  /** 出站 RPC 的共享密钥；非空时每条新连接先发 kAuth 握手。 */
  void SetAuthToken(std::string token) { auth_token_ = std::move(token); }

  /** 让节点 `node` 修改它发往 `request.peer` 方向的故障注入（演示/测试用）。 */
  auto SetPeerFaults(int node, const PeerFaultsRequest &request, PeerFaultsReply *reply) -> bool;

  /** Pre-establish connections so that timing measurements exclude connect cost. */
  void Warmup();

  /** Try to connect to 127.0.0.1:port until it accepts or the timeout expires. */
  static auto Probe(int port, int timeout_ms) -> bool;

  /**
   * 覆盖某个节点的目标地址（默认 127.0.0.1）。
   * 跨机部署时用 host 或 DNS 名；端口仍以 SetClusterPorts/构造参数为准。
   */
  void SetPeerAddress(int node, std::string host, int port);

  /** 故障注入：影响本节点 → `peer` 方向的 RPC（线程安全，可随时改）。 */
  void SetNetworkFaults(int peer, const NetworkFaults &faults) override;
  void ClearNetworkFaults() override;
  /** 被注入丢掉的 RPC 数（测试断言用）。 */
  auto DroppedCount() const -> std::uint64_t override { return dropped_.load(); }

  auto SendCount() const -> int { return sends_.load(); }

  // ---- RPC 观测：调用次数/失败次数/延迟（metrics 用；线程安全） ----
  struct RpcStat {
    Counter calls;
    Counter errors;
    Histogram latency;
  };

  /** RAII：进入客户端方法时计数，失败路径调 Fail()，析构时记录延迟。 */
  class RpcScope {
   public:
    RpcScope(TcpTransport *transport, RpcKind kind)
        : transport_(transport), kind_(kind), started_(std::chrono::steady_clock::now()) {}
    ~RpcScope();
    RpcScope(const RpcScope &) = delete;
    auto operator=(const RpcScope &) -> RpcScope & = delete;
    void Fail() { failed_ = true; }

   private:
    TcpTransport *transport_;
    RpcKind kind_;
    std::chrono::steady_clock::time_point started_;
    bool failed_{false};
  };

  auto RpcCalls(RpcKind kind) const -> std::uint64_t override;
  auto RpcErrors(RpcKind kind) const -> std::uint64_t override;
  auto RpcCallsCounter(RpcKind kind) -> const Counter * override;
  auto RpcErrorsCounter(RpcKind kind) -> const Counter * override;
  auto RpcLatency(RpcKind kind) -> Histogram * override;

  auto RpcMetrics() -> RpcMetricsPort * override { return this; }

 private:
  void RecordRpc(RpcKind kind, bool ok, double seconds);
  auto Connect(int follower) -> std::uintptr_t;
  auto ShouldDrop(int peer) -> bool;

  std::array<RpcStat, kRpcKindCount> rpc_stats_;

  std::vector<int> ports_;
  std::vector<std::string> hosts_;  // 与 ports_ 一一对应；默认回环
  std::vector<SocketHandle> sockets_;
  std::vector<std::mutex> locks_;
  std::mutex fault_latch_;
  std::vector<NetworkFaults> faults_;
  std::vector<std::uint64_t> fault_counters_;
  std::atomic<std::uint64_t> dropped_{0};
  std::string auth_token_;
  // 多个 ReplicaServer（或 RaftLoop/Propose 两个线程）会共用同一个 TcpTransport，
  // SendAppendEntries 的计数必须原子，否则 TSan 会报 data race。
  std::atomic<int> sends_{0};
};

}  // namespace bustub::replication
