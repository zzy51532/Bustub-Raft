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

#include "replication/client_messages.h"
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

//===----------------------------------------------------------------------===//
// B6 生命周期契约 + C15 锁序契约（T05 落地；原文 docs/整合/15_Raft锁序与线程契约.md）
//
// 本文件目前仍把 Raft 状态、网络服务、线程生命周期放在同一个 Facade 里；S4a/S4b
// 会把这些字段/线程搬进 RaftNode，但下面几条契约在搬运时必须逐条保持（doc15 §7）。
//
// ── C15-1 唯一 Raft 锁对象 ────────────────────────────────────────────────
// 全仓只有一把保护 RaftState 的锁（raft_core_.latch_，69 处获取）；字段与锁必须"同一 commit
// 原子搬迁"，禁止"先加新锁、再删旧锁"的双锁窗口（S4a 只做聚合 + 引用别名）。
//
// ── C15-2 锁偏序：4 条有序边 + 7 条禁止反向边 ────────────────────────────
// 合法边（只能按这个方向嵌套）：
//   1) raft_core_.apply_latch_       → raft_core_.latch_     （follower AppendEntries / v1 InstallSnapshot）
//   2) raft_core_.log_append_latch_  → raft_core_.latch_     （leader Propose / StartElection 写日志）
//   3) SnapshotService 三把锁（take_latch_ / snapshot_stage_latch_ / send_latch_）→ raft_core_.latch_
//      只能经 SnapshotContext 的 13 个回调进入（doc15 §3.4）；send_latch_ 是叶子
//   4) 持 raft_core_.latch_ 时只允许再取 Logger::sink_latch_（B1 修完后 registry 边也禁止）
// 禁止的反向边（全部是自锁或 ABBA）：
//   F1 raft_core_.latch_ → raft_core_.apply_latch_              F2 raft_core_.latch_ → raft_core_.log_append_latch_
//   F3 raft_core_.latch_ → snapshot service 锁        F4 raft_core_.latch_ → StateMachineHost 锁
//   F5 raft_core_.latch_ → TcpTransport locks_[i]     F6 service 锁 → 另一把 service 锁
//   F7 两把 locks_[i] 嵌套（禁止双持，批量发送必须逐 peer 加解锁）
//
// ── C15-3 raft_core_.latch_ 临界区禁止清单（2 条历史例外）────────────────────────────
// 持 raft_core_.latch_ 时禁止：任何 RPC/raft_core_.transport_ 调用、snapshot_service_ 公有方法、
// state_machine_host_ 方法（inline HasStateMachine() 只读布尔除外）、WAL 写入、
// 文件 IO、std::this_thread::sleep。
// 例外（性能取舍，S4/S5 必须原样保留，不得撤锁）：
//   E1 PersistHardStateLocked() 的 hard-state fsync（Vote/StepDown/选举路径在锁内调用）；
//   E2 Propose/StartElection 在 raft_core_.log_append_latch_（注意：不是 raft_core_.latch_）内等 WAL 组提交。
//
// ── C15-4 "释放后重取"结构（9 条路径，禁止合并临界区）─────────────────────
//  1 ApplyCommitted：raft_core_.latch_ 取区间 → 锁外 host ApplyBatch → raft_core_.latch_ 写回 raft_core_.last_applied_
//  2 ReplicateOnce：raft_core_.latch_ 组包 → 锁外逐 peer RPC / SendSnapshotToPeer → 每回包重取 raft_core_.latch_
//  3 Apply：raft_core_.apply_latch_ 全程；raft_core_.latch_ 只包日志状态 → 锁外 WAL 组提交 → 重取 raft_core_.latch_ 回 ACK
//  4 v1 InstallSnapshot：raft_core_.latch_ 校验/ResetToBase → 锁外文件+WAL → 重取 raft_core_.latch_ → 锁外 host 重建
//  5 Query：raft_core_.latch_ 读快照 → 锁外 ReadIndex 心跳 → 每回包重取 raft_core_.latch_
//  6 Propose：raft_core_.log_append_latch_ → raft_core_.latch_ append/index → 锁外 WAL fsync（仍持
//    raft_core_.log_append_latch_）→ 等待循环每 1ms 重取 raft_core_.latch_
//  7 StartElection：4 段 raft_core_.latch_ + 2 段锁外 RPC + no-op 的 raft_core_.log_append_latch_→WAL
//  8 TakeSnapshot：take_latch_ 全程，回调各自短取 raft_core_.latch_/host/store/WAL
//  9 SendToPeer：send_latch_ 只包纯内存短段；RPC/回调/文件读全部锁外
//
// ── C15-5 两把外层日志锁分工 ─────────────────────────────────────────────
// raft_core_.apply_latch_（follower AE/install）与 raft_core_.log_append_latch_（leader 写日志）互不嵌套、
// 禁止合并成一把"日志大锁"；ApplyCommitted 不得取 raft_core_.apply_latch_（F1，Apply 已持有）。
//
// ── C15-6 线程所有权与生命周期（B6/T05 已落地）───────────────────────────
// 线程：thread_ = accept（ServeLoop）、workers_ = 每连接 worker、raft_core_.raft_thread_ =
// RaftLoop、WalWriter::thread_ = 组提交 IO、HttpServer::thread_ = HTTP。
// 网络侧状态机（生命周期见文件末尾 Lifecycle；lifecycle_latch_ 串行化迁移）：
//   kStopped --Start()--> kStarting --成功--> kRunning --Stop()--> kStopping --> kTerminated
//   * Start() 只允许一次：运行中/重复 Start 返回 false + 告警，绝不 terminate；
//     Start 失败（端口占用）回到 kStopped 允许重试；Stop() 之后不可再 Start。
//   * Stop() 幂等；旧实现 stop_ 不复位，二次 Start 会"假启动"（线程立刻退出）。
//   * StartRaft() 幂等，允许 StartRaft/StopRaft 反复（测试依赖：StopRaft 冻住后台
//     循环后再断言；worker 内不得调用）；Stop/Shutdown 之后调用被拒绝并记录。
//   * Shutdown() 幂等，且被 shutdown_latch_ 串行化：并发第二个调用等第一个跑完直接返回，
//     不会 double join / double close。
//   * 以上 5 个入口禁止在本 server 自己的线程（accept/worker/raft）内调用：用 thread_local
//     归属标记检测，记录 kError 后拒绝，绝不 join 自己（doc15 LK15-12 / doc13 R-TH-01/02）。
//   * 停机顺序固定：外部写线程先停 → HTTP 停 → StopRaft（不再选举/心跳）→ Stop（join
//     accept/worker）→ WalWriter::Stop（排空队列 + join IO 线程）。依赖对象
//     （transport/hard_state/wal/snapshot store/host）必须比 server 的全部线程活得久
//     （R-TH-07；bustub-replica main 的启动失败早退路径已在 T05 显式 Shutdown）。
//   * Shutdown/Stop 一进来就置 stopping_：Propose/Query/ReplicateOnce/Apply 入口快速失败，
//     不再发 RPC、不再写 WAL，不会把停机拖到 Propose 10s / Query 2s 超时（LK15-15/R-TH-03）。
//
// ── C15-7/9 回调与指标 ───────────────────────────────────────────────────
// SnapshotContext 的 13 个回调只做"短临界区读写 raft_core_.latch_"，不得回调 service 公有方法、
// 发 RPC、做与下标无关的文件 IO、sleep（详见 snapshot_service.h / doc15 §3.4）；
// SetMetrics 必须在 raft_core_.latch_ 外 Register*（B1），HTTP 必须先 Stop 再 Shutdown server，
// registry 生命周期包住 server（C15-9）。
//
// ── C15-8 配置冻结（setter 只允许启动前调用）──────────────────────────────
// 推荐顺序：装配 Set* → RecoverFromWal（顺带启动 WalWriter）→ LoadHardState →
//   SetClusterPorts/SetTransport/超时参数 → Start() → StartRaft() → SetMetrics() → HTTP::Start()。
// 运行期 setter 目前只做"兼容 + 告警"（不做 assert-only：chunked_snapshot_test 有
// Start 后 SetTransport 的既有用法），S4b 改为构造注入后 S6 再收紧。
//
// ── C15-10 时序常量（迁移时不得逐字改）───────────────────────────────────
// accept 轮询 20ms；socket 默认 3000ms；connect 500ms；vote 200ms；AE 500ms；
// heartbeat 50ms / election 300ms；lease 150ms / drift 20ms；RaftLoop 10ms；
// Propose deadline 10s；Query ReadIndex 2s；快照 64KiB/块、8 块/轮、500ms 节流；
// CheckQuorum 宽限 3×election_timeout；Stop 的 accept/worker join 以这些超时为上限。
//
// 迁移动作：S4a/S4b 只允许改前缀（raft_node_->），不得合并相邻临界区、不得改常量。
//===----------------------------------------------------------------------===//

/**
 * S4a 过渡聚合：ReplicaServer 里全部 Raft 状态 / Raft 锁 / Raft 指标的唯一宿主。
 *
 * 为什么先做这一步（doc12 §4a / doc17 T07）：S4 的"字段 + 唯一 Raft 锁"是一个不可分割的
 * 原子边界。先只把字段按**原名字、原类型、原初值**收进 RaftCore，ReplicaServer 以
 * `raft_core_.x` 前缀继续读写同一份内存、方法体与控制流零变化；S4b 再把所有权交给
 * RaftNode（ReplicaServer 改持 `RaftCore &raft_core_` 引用别名绑定 RaftNode 的 core）。
 *
 * 单锁不变量（doc15 C15-1，S4a 不得破坏）：
 *   - 全仓只有一把保护 RaftState 的锁：本结构的 latch_，它就是原来的
 *     `ReplicaServer::latch_`（同一个 mutex 对象，不存在"新锁 + 旧锁"并存窗口）；
 *   - apply_latch_ / apply_mutex_ / log_append_latch_ 的分工与偏序见 tcp_transport.h
 *     顶部 C15-2；字段名与搬迁前 ReplicaServer 成员完全一致，替换完整性靠编译器验证。
 *
 * 本阶段仍由 ReplicaServer 按值持有（`RaftCore raft_core_;`），不涉及任何方法所有权 /
 * 线程所有权迁移；网络、装配、SQL、生命周期字段不进入本结构。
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

  // ---- 对称 Raft 节点状态（自 ReplicaServer 原样搬入；定义 S4b 时原样搬进 raft_node.h）----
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

  /**
   * Bind + listen + start the serve thread. Returns false if the port cannot be bound.
   *
   * B6/T05 生命周期契约：只允许成功调用一次。
   *   - 重复 Start（kStarting/kRunning）返回 false + 告警，不会 terminate（旧实现靠
   *     bind 失败"碰巧"不崩，但没有任何状态保护）；
   *   - Start 失败（端口占用等）回到 kStopped，允许换配置后重试；
   *   - Stop() 之后不可再 Start（stop_/stopped_ 不复位，旧实现会"假启动"）。
   */
  auto Start() -> bool;

  /**
   * 关闭监听 + join accept/worker 线程；幂等（重复/并发调用安全）。
   *
   * B6/T05 契约：Stop() 一进来就置 stopping_（Propose/Query/Apply 快速失败），之后
   * 状态迁移到 kTerminated，不可再 Start。禁止在本 server 自己的线程内调用（检测日志）。
   */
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
  auto PersistErrors() const -> int { return raft_core_.persist_errors_.load(); }

  /** 实际 fsync 次数（组提交效果指标）。 */
  auto WalFsyncCount() const -> std::uint64_t;

  // ---- P0-2：Raft hard state（term + voted_for，投票前先落盘）----
  void SetHardState(HardState *hard_state) { hard_state_ = hard_state; }
  auto LoadHardState(std::string *error) -> bool;
  /** follower 侧投票；返回 granted=true 之前一定已经 fsync 过投票记录。 */
  auto Vote(const RequestVoteRequest &request) -> RequestVoteReply;

  /** follower 侧安装快照：用前缀替换本地日志，并原子重写 WAL 文件（全程持 raft_core_.apply_latch_）。 */
  auto InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply;

  /**
   * follower 侧分块安装（P3-B）：追加一块，最后一块时恢复状态机 + publish 快照 + 推进 base。
   *
   * R-SNAP-01 契约：与 v1 InstallSnapshot 一致，整条分块安装（含 SnapshotService::InstallChunk
   * 内的 RestoreFromFile/SaveFromFile/install_base/SetPosition）都在 raft_core_.apply_latch_ 下执行，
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
  auto LeaseReads() -> std::uint64_t { return raft_core_.lease_reads_total_.Value(); }
  auto LeaseFallbacks() -> std::uint64_t { return raft_core_.readindex_fallbacks_total_.Value(); }
  /**
   * 绑定的本地地址（默认 127.0.0.1）。
   * 跨机部署时改成 0.0.0.0 或节点自己的内网地址；必须在 Start() 之前调用。
   */
  void SetBindAddress(std::string address) { bind_address_ = std::move(address); }
  /**
   * 启动选举/心跳定时器（所有节点都跑，没有"只当 leader"的特殊进程）。
   *
   * B6/T05 契约：幂等（已在运行则 no-op），允许 StartRaft/StopRaft 反复用于
   * "冻住后台循环再断言"的测试；与 Start/Stop/Shutdown 通过 lifecycle_latch_ 互斥。
   * Stop/Shutdown 之后调用会被拒绝并记录；禁止在 raft 线程内自调用。
   */
  void StartRaft();

  /** 注册 Prometheus 指标（在 SetClusterPorts 之后调用，peer 标签才齐）。 */
  void SetMetrics(MetricsRegistry *metrics);

  void SetHeartbeatMs(int ms) { raft_core_.heartbeat_ms_ = ms; }
  void SetElectionTimeoutMs(int ms) { raft_core_.election_timeout_ms_ = ms; }

  /** 诊断：某个 peer 的 match/next 下标与最近一次成功通信的秒数（-1 = 从未）。 */
  auto PeerMatchIndex(int peer) -> int;
  auto PeerNextIndex(int peer) -> int;
  auto PeerLastAckSeconds(int peer) -> double;
  /** 停止选举/心跳定时器并 join raft 线程；幂等，可与 StartRaft 反复配对调用。 */
  void StopRaft();

  /**
   * 优雅停机：停选举/心跳 → 关监听与连接 → 排空并停组提交线程。
   *
   * B6/T05：幂等且被 shutdown_latch_ 串行化（并发第二次等第一次完成后直接返回）。
   * 顺序固定：StopRaft → Stop → WalWriter::Stop，保证返回后不会再有任何后台线程碰
   * WAL / hard state / snapshot store（C15-6）。入口先置 stopping_，停机中的
   * Propose/Query/ReplicateOnce/Apply 立即失败返回而不是等满 10s/2s 超时。
   * 禁止在本 server 自己的线程内调用（检测到会记录 kError 并拒绝）。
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
  /** 把 `raft_core_.last_applied_+1 .. raft_core_.commit_index_` 交给状态机（调用方不持 raft_core_.latch_）。 */
  void ApplyCommitted();
  /** leader 侧：把本地最新快照分块发给某个 follower；返回 false 表示这次没发完。 */
  auto SendSnapshotToPeer(int peer) -> bool;
  /** 读本地最新快照（没有就先打一份）；返回 false 表示没有可发的快照。 */
  auto LoadSnapshotForSend(int *index, int *term, std::string *state_path, std::uint64_t *state_size) -> bool;

  int id_;
  int port_;
  std::string bind_address_{"127.0.0.1"};
  /**
   * S4a 过渡聚合：本类全部 Raft 状态 / Raft 锁 / Raft 指标都在 raft_core_ 里
   * （字段名与搬迁前完全一致；仍然是同一个 mutex 对象，没有第二把锁）。
   * 方法体仍属本类，只把访问前缀改成 raft_core_.；S4b 再把所有权交给 RaftNode。
   */
  RaftCore raft_core_;

  WalStorage *wal_storage_{nullptr};
  SnapshotFile *snapshot_file_{nullptr};
  HardState *hard_state_{nullptr};
  std::unique_ptr<WalWriter> wal_writer_;

  // ---- P3：状态机 + 快照 ----
  std::unique_ptr<StateMachineHost> state_machine_host_;
  std::unique_ptr<SnapshotService> snapshot_service_;
  /** SQL 处理器（bustub-replica 专用；普通 replicationd 为 nullptr）。 */
  SqlHandler sql_handler_;
  SnapshotStore *snapshot_store_{nullptr};

  Counter snapshots_total_;
  Counter install_snapshots_total_;

  // ---- P3-B：快照指标存储（SnapshotService 通过 SnapshotMetrics 借用同一份计数器）----
  Counter snapshot_chunks_total_;
  Counter snapshot_bytes_sent_total_;
  Histogram install_snapshot_latency_{std::vector<double>{0.005, 0.01, 0.05, 0.1, 0.5, 1.0, 5.0}};

  /**
   * R-INV-04：所有"没有更高 term"的降级收口（调用方必须持有 raft_core_.latch_）。
   *
   * 与 StepDownLocked 的区别：term / votedFor 不变，所以不落盘；但 leader 相关的
   * 易失状态必须一起清理，避免 follower 上残留 leader 契约：
   *   - role = FOLLOWER（candidate / leader 一律退回 follower）；
   *   - leader_id = 传入值（-1 = 未知 leader）；
   *   - raft_core_.current_term_committed_ = false（本任期不再代表"已提交过日志"）；
   *   - lease 失效（raft_core_.lease_term_ = -1）；
   *   - 重置选举 deadline（给新 leader 留出第一轮心跳的时间）。
   *
   * 使用路径：CheckQuorum 退位、PreVote / 正式投票失败、选举 hard-state 落盘失败、
   * no-op 落盘失败、同 term AppendEntries 让位、同 term 快照 adopt 等。
   */
  void BecomeFollowerLocked(int leader_id);

  /**
   * P0-1：收到更高 term 时统一的降级收口（调用方必须持有 raft_core_.latch_）。
   *
   * 做齐 Raft Figure 2 的 term 变更语义：raft_core_.raft_state_.StepDown(term, leader_id)
   * 一次收口 currentTerm/votedFor/role/leaderId（votedFor 清 -1、role 降 FOLLOWER），
   * 再清 raft_core_.current_term_committed_、失效 lease、重置选举 deadline；返回 false 表示
   * hard state 没落盘——调用方绝不能把 granted=true / 成功回复发出去。
   *
   * 调用契约：term 必须严格大于当前 term；同 term 降级请用 BecomeFollowerLocked。
   */
  auto StepDownLocked(int term, int leader_id) -> bool;

  auto PersistHardStateLocked() -> bool;

  // ---- B6/T05：生命周期状态机（契约见文件头 C15-6）----
  /**
   * C15-8/C3（S4-B0-1/A-25）：运行期 setter 兼容 + 告警，不改行为。
   *
   * 装配顺序要求 5 个 Set* 在 Start() 之前完成；若 lifecycle 已到 kRunning 还在改配置，
   * 打一条 warn（event=setter_after_start）便于排障，但不改变 setter 的返回值/语义
   * （chunked_snapshot_test 等既有用例依赖 Start 后 SetTransport 仍生效）。
   */
  void WarnSetterAfterStart(const char *setter);
  /**
   * 网络侧（Start/Stop）生命周期。只允许由持有 lifecycle_latch_ 的线程迁移：
   *   kStopped --Start()--> kStarting --成功--> kRunning --Stop()--> kStopping --> kTerminated
   * Start 失败从 kStarting 回到 kStopped（可重试）；kTerminated 之后 Start 一律拒绝。
   */
  enum class Lifecycle : std::uint8_t {
    kStopped = 0,  // 从未成功 Start（或 Start 失败，可重试）
    kStarting,     // Start() 正在 bind/listen
    kRunning,      // accept 线程在跑
    kStopping,     // Stop() 正在 join 线程
    kTerminated,   // Stop/Shutdown 已完成；不可再 Start
  };
  /** 串行化 Start/Stop/StartRaft/StopRaft 的状态迁移（范围严格限定为状态读写，不跨 join 逻辑以外的业务锁）。 */
  std::mutex lifecycle_latch_;
  Lifecycle lifecycle_{Lifecycle::kStopped};
  /** 串行化并发 Shutdown：第二个调用等第一个跑完后直接返回，不会 double join/double close。 */
  std::mutex shutdown_latch_;
  /**
   * Shutdown 已经完整跑完；析构里再次调用时直接返回，不再碰（可能已析构的）依赖对象。
   *
   * S4-B0-1/A-23：StartRaft() 在 lifecycle_latch_ 下读它、Shutdown() 在 shutdown_latch_
   * 下写它——两把不同的锁，普通 bool 构成数据竞争（TSan 可报/UB）。改成 atomic：
   * 读写不再依赖"两把锁恰好串行"的隐含假设，语义不变（true 之后 StartRaft 一律拒绝）。
   */
  std::atomic<bool> shutdown_done_{false};
  /**
   * 停机标志：Shutdown()/Stop() 一开始就置位。Propose/Query/ReplicateOnce/Apply 在入口
   * 快速失败，避免停机期间继续发 RPC / 写 WAL / 等满 10s 超时（C15-6 / LK15-15）。
   */
  std::atomic<bool> stopping_{false};

  std::thread thread_;
  std::atomic<bool> stop_{false};
  /** Stop 已完成（受 lifecycle_latch_ 保护；供幂等判断）。 */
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

  std::string auth_token_;
  bool fault_injection_enabled_{false};

  auto InvalidateLeaseLocked() -> void { raft_core_.lease_term_ = -1; }

  // ---- metrics ----
  MetricsRegistry *metrics_{nullptr};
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
