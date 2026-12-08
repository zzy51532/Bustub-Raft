//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replicated_wal.h
//
// Identification: src/include/legacy/replication/replicated_wal.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

//
// P2-4（2026-12-02）：本头文件从 src/include/replication/ 迁移到
// src/include/legacy/replication/，由构建开关 BUSTUB_ENABLE_LEGACY_REPLICATION 控制
// 是否编译 legacy 库与 legacy 测试；生产 target bustub 在任何构建下都不包含本头文件与
// 其实现（OFF 构建不编译 legacy 源、不链接 legacy 库）。
// 历史：docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md、
// docs/整合/_drafts/49c_readability_p2.md §5。
//
#pragma once

#include <algorithm>
#include <atomic>              // NOLINT
#include <chrono>              // NOLINT
#include <condition_variable>  // NOLINT
#include <cstdint>
#include <memory>  // NOLINT
#include <mutex>   // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <unordered_map>
#include <vector>

#include "common/config.h"
#include "replication/log_store.h"
#include "replication/raft_types.h"
#include "replication/replicated_log_port.h"
#include "replication/wal_entry.h"

namespace bustub::replication {

/** Forward declaration: TCP transport lives in tcp_transport.h. */
class TcpTransport;
class RaftTransport;

/** Forward declaration: durable log file lives in wal_file.h. */
class WalFile;

/** Forward declaration: durable log backend (single file or segmented) lives in wal_storage.h. */
class WalStorage;

/** Forward declaration: group-commit writer lives in wal_writer.h. */
class WalWriter;

/** Forward declaration: Raft hard state lives in hard_state.h. */
class HardState;

/** Forward declaration: snapshot file lives in snapshot_file.h. */
class SnapshotFile;

/**
 * 快照：把"截至 last_index 的完整日志前缀"打包。
 *
 * 这是最小可用的快照实现：传输层一次 RPC 把前缀发给落后太多的副本，
 * 让它可以跳过逐条 AppendEntries。日志压缩（丢掉 leader 上的旧前缀）还没做，
 * 见 docs/落地改造建议.md 的 P0-5 说明。
 */
struct Snapshot {
  int last_index{0};
  int last_term{0};
  std::vector<WalEntry> entries;  // index 1..last_index
};

/** Raft role 定义在 raft_types.h（生产核心与 harness 共用）。 */

/**
 * Per-replica Raft state (paper Figure 2), simulated in process.
 * `log[0]` is a dummy entry, so valid entries start at index 1.
 */
struct ReplicaState {
  int current_term{0};
  int voted_for{-1};
  LogStore log;  // 逻辑下标从 1 开始；压缩后 base 之前的条目不在内存里
  lsn_t compacted_lsn{INVALID_LSN};
  int commit_index{0};
  bool alive{true};
  Role role{Role::FOLLOWER};

  std::vector<int> next_index;
  std::vector<int> match_index;

  auto LastLogIndex() const -> int { return log.LastIndex(); }
  auto LastLogTerm() const -> int { return log.LastTerm(); }
};

/**
 * 一轮 AppendEntries 的"锁外发送"快照。
 *
 * 两阶段复制：锁内把请求内容拷出来（Prepare），放锁发送（Send），
 * 再锁内根据回复更新 nextIndex / matchIndex（Apply）。
 * 这样网络 RTT 不再计入 latch_ 的持有时间。
 */
struct PendingAppend {
  int leader{-1};
  int follower{-1};
  int leader_term{0};  // 发送时的任期，用于丢弃过期回复
  int prev_log_index{0};
  int prev_log_term{0};
  int leader_commit{0};
  std::vector<WalEntry> entries;

  // 发送结果
  bool ok{false};
  int reply_term{0};
  bool reply_success{false};
  int x_term{0};
  int x_index{0};
  int x_len{0};
  int match_index{0};
};

/**
 * A miniature, in-process Raft that replicates BusTub's WAL records.
 *
 * It implements the pieces the MVP needs:
 *   - leader election with terms, votes and the §5.4.1 up-to-date check;
 *   - AppendEntries with the log-matching check and conflict truncation;
 *   - majority commit, and follower catch-up after a restart.
 *
 * It is deliberately NOT production grade: replication is synchronous (the
 * caller drives one round per follower), there is no network, no snapshot and
 * the Raft state itself is not persisted.
 *
 * ── P4b：DEPRECATED / legacy harness（仅测试保留）───────────────────────────
 *
 * 本类是 P0 阶段的**进程内 Raft 模拟 harness**，不是生产路径。生产装配一律走
 * `ReplicaServer` + `ReplicaBuilder`/`ReplicaApp`（`bustub_replica/replica_builder.h`）；
 * 生产侧（`LogManager`）只需要 `ReplicatedLogPort`，见 `replicated_log_port.h`。
 *
 * P4b 起：
 *   - 类标 [[deprecated]]：新代码不得再使用；现存使用点只有 test/recovery 的 legacy
 *     回归（在各自 TU 内局部关闭告警并注明 —— 这些用例验证的是进程内同步复制语义，
 *     无法机械迁移到 ReplicaServer 的 socket 语义）；
 *   - 实现文件移入独立静态库 `bustub_legacy_replication`（见 src/CMakeLists.txt）：
 *     生产 target `bustub` 不编译、不链接它；只有用到本类的测试目标显式链接；
 *   - 原非测试使用者 `tools/replication-demo` 已迁到 ClientTransport + replicationd
 *     （ReplicaApp 工具路径），不再依赖本类。
 *
 * 本次拆分**不改**任何 wire（帧格式/版本）、disk（WAL/快照字节布局）与
 * ReplicaServer 的 61 个公有 API：只是把 legacy harness 从生产链接图里摘出去。
 */
class [[deprecated(
    "legacy in-process Raft harness: test-only; production uses ReplicaServer/ReplicaBuilder")]] ReplicatedWal
    : public ReplicatedLogPort {
 public:
  explicit ReplicatedWal(int num_replicas = 3);
  ~ReplicatedWal() override;

  ReplicatedWal(const ReplicatedWal &) = delete;
  auto operator=(const ReplicatedWal &) -> ReplicatedWal & = delete;

  /**
   * Append a serialized WAL record. In synchronous mode (default) it blocks until
   * a majority stores the entry. In asynchronous mode it only enqueues the entry
   * on the leader and returns immediately; durability is then observed through
   * WaitCommittedLsn().
   * @return the log index of the entry, or -1 if it could not be committed.
   */
  auto Append(const std::string &payload, lsn_t lsn) -> int override;

  /**
   * 幂等追加：同一个 (client_id, seq) 重复提交时直接返回第一次的日志下标，
   * 不会在日志里产生第二条记录。这是"客户端超时重试"场景的去重键。
   *
   * 注意：去重表在内存里，重启后清空——真实系统要把它放进状态机快照。
   */
  auto AppendWithSeq(std::int64_t client_id, std::int64_t seq, const std::string &payload, lsn_t lsn) -> int;

  /**
   * Switch between synchronous replication (default) and asynchronous
   * replication with a background worker (commit queue).
   * Asynchronous mode batches many appends into one replication round, which is
   * how production systems get throughput; the price is that Append no longer
   * implies durability.
   */
  void SetAsync(bool async);
  auto IsAsync() const -> bool { return async_; }

  /** Block until the entry carrying `lsn` is committed on a majority, or timeout. */
  auto WaitCommittedLsn(lsn_t lsn, int timeout_ms) -> bool;

  /** Largest LSN among committed entries of the live replicas. */
  auto CommittedLsn() -> lsn_t override;

  auto LeaderId() -> int;
  auto CurrentTerm() -> int;
  auto LogSize(int replica) -> int;
  auto CommitIndex(int replica) -> int;
  auto NumReplicas() const -> int { return num_replicas_; }
  auto AliveCount() -> int;

  /** Number of elections held so far (statistics for tests/demos). */
  auto Elections() -> int;

  /** Number of AppendEntries round-trips performed (batching metric: lower is better). */
  auto ReplicationRounds() -> int;

  // ---- fault injection ----
  void KillReplica(int id);
  void RestartReplica(int id);
  void KillLeader();

  /** How long Append waits for a majority before giving up. */
  void SetTimeoutMs(int ms) { timeout_ms_ = ms; }

  /**
   * Route AppendEntries through a real TCP transport instead of touching the
   * follower replica in memory. The leader still keeps term / nextIndex /
   * matchIndex locally; the follower's log then lives in a ReplicaServer.
   */
  void SetRaftTransport(RaftTransport *transport);

  /**
   * TCP 模式下的选举：向其他副本发 RequestVote RPC，拿到多数派才成为 leader。
   * 候选人是本地副本（id = 0）；返回 leader id，失败返回 -1。
   */
  auto ElectLeaderOverRpc() -> int;

  /** 本地副本的 hard state（term/votedFor）：投票前先落盘。 */
  void SetHardState(HardState *hard_state) { hard_state_ = hard_state; }

  /** 打开/关闭 PreVote（默认开）。关闭后选举会先抬任期再拉票，测试里可关。 */
  void SetPreVote(bool enabled) { pre_vote_ = enabled; }
  auto PreVoteEnabled() const -> bool { return pre_vote_; }

  /** 最近一次收到某副本成功回复的时间（CheckQuorum 用；返回毫秒，-1 表示从未）。 */
  auto LastAckAgeMs(int replica) -> long;

  /** 打一个快照（压缩后用快照文件补前缀）：取本地副本已提交前缀（index 1..commitIndex）。 */
  auto CreateSnapshot() -> Snapshot;

  /** 挂上快照文件；nullptr = 不做 leader 端压缩（默认）。 */
  void SetSnapshotFile(SnapshotFile *snapshot_file) { snapshot_file_ = snapshot_file; }

  /**
   * 启动恢复：先读快照文件（1..S），再把 WAL 里的尾部（S+1..）接上。
   * 压缩后的重启走这条路径，内存里只装尾部，不会把整份历史读回来。
   */
  auto RecoverFromStorage(std::string *error) -> bool;

  /**
   * 把已提交前缀压缩进快照文件，并从内存日志里丢掉它们。
   * 返回压缩到的下标；-1 表示没有可压缩的（或没挂快照文件）。
   */
  auto CompactCommitted() -> int;

  /** leader 内存里实际保留的日志条数（压缩后应远小于 LogSize）。 */
  auto InMemoryLogSize() -> std::size_t;

  /** 当前压缩点（base index）。 */
  auto CompactedIndex() -> int;

  /** 把一个快照通过 InstallSnapshot RPC 发给某个 follower。 */
  auto SendSnapshotTo(int follower) -> bool;

  /**
   * 停掉后台 ticker。**必须在销毁 TcpTransport 之前调用**（或者保证 wal 先于 transport 析构），
   * 否则定时器线程会拿到已经释放的 transport。
   */
  void Shutdown();

  /** 心跳间隔 / 选举超时（测试可调小）。 */
  void SetHeartbeatMs(int ms) { heartbeat_ms_ = ms; }
  void SetElectionTimeoutMs(int ms) { election_timeout_ms_ = ms; }

  /**
   * 把"已提交"的条目追加到磁盘（每条 fsync）。nullptr = 关闭持久化（默认）。
   * 持久化发生在多数派确认之后、Append 返回之前，所以"Append 返回成功"意味着
   * 这条记录既被多数派接受、也已经在本地 WAL 文件里。
   */
  void SetWalStorage(WalStorage *wal_storage);

  /** 兼容单文件实现：等价于 SetWalStorage(wal_file)。 */
  void SetWalFile(WalFile *wal_file);

  /**
   * 把"已提交但还没落盘"的前缀通过组提交刷盘。可以在锁外调用；
   * 单次只付一次 fsync（不管这一批有多少条）。
   */
  void FlushCommitted();

  /** 实际 fsync 次数（组提交效果指标）。 */
  auto WalFsyncCount() -> std::uint64_t;

  /**
   * 崩溃恢复：把磁盘上恢复出来的 entries 装进所有副本的日志，
   * commitIndex 直接推到末尾（它们本来就是已提交的），并让下一次 Append 从这里继续。
   */
  void RestoreFrom(const std::vector<WalEntry> &entries);

  /** 落盘失败次数（0 = 磁盘路径健康；>0 说明 fsync/write 出过错）。 */
  auto PersistErrors() -> int;

  /** 已经落盘的最后一条日志下标（诊断用）。 */
  auto PersistedIndex() -> int;

 private:
  auto Quorum() const -> int { return num_replicas_ / 2 + 1; }
  auto ElectLeaderLocked() -> int;
  auto ReplicateLocked(int leader, int follower) -> bool;
  void PrepareAppendLocked(int leader, int follower, PendingAppend *pending);
  void ApplyAppendReplyLocked(PendingAppend *pending);
  void ReplicateRoundTcp();
  void ReplicateRoundInMemoryLocked();
  void AdvanceCommitLocked(int leader);
  auto SnapshotPersistableLocked(std::vector<WalEntry> *entries) -> int;
  auto BuildSnapshotRequestLocked(std::vector<WalEntry> *entries, int *last_index, int *last_term) -> bool;
  auto AppendInternal(const std::string &payload, lsn_t lsn, std::int64_t client_id, std::int64_t seq) -> int;
  auto AliveCountLocked() const -> int;
  auto CommittedLsnLocked() -> lsn_t;
  void WorkerLoop();

  std::mutex latch_;
  int num_replicas_;
  std::vector<ReplicaState> replicas_;
  int leader_{-1};
  int timeout_ms_{2000};
  int elections_{0};
  int dedup_hits_{0};
  std::unordered_map<std::int64_t, std::unordered_map<std::int64_t, int>> dedup_;
  int replicate_rounds_{0};
  RaftTransport *transport_{nullptr};
  WalStorage *wal_storage_{nullptr};
  SnapshotFile *snapshot_file_{nullptr};
  std::unique_ptr<WalWriter> writer_;
  /**
   * 串行化"算可落盘区间 → 写盘 → 推进 persisted_index"。
   *
   * Append 主路径和复制 worker 都会调 `FlushCommitted`：如果只是各自在锁内算
   * 区间、锁外写盘，两批会算出同一个区间，同一条日志就在文件里出现两次。
   */
  std::mutex wal_flush_mutex_;
  int persisted_index_{0};
  int persist_errors_{0};

  // ---- asynchronous replication (commit queue) ----
  std::thread worker_;
  std::thread ticker_;
  std::atomic<bool> ticker_stop_{false};
  void TickerLoop();
  void StartTicker();
  void StopTicker();
  auto RandomElectionTimeout() -> std::chrono::milliseconds;

  std::vector<std::chrono::steady_clock::time_point> last_ack_;
  std::chrono::steady_clock::time_point election_deadline_{};
  std::chrono::steady_clock::time_point leader_since_{};
  std::chrono::steady_clock::time_point last_round_{};
  int heartbeat_ms_{50};
  int election_timeout_ms_{300};
  bool pre_vote_{true};
  HardState *hard_state_{nullptr};

  std::condition_variable cv_;         // wakes the worker when new entries arrive
  std::condition_variable commit_cv_;  // wakes WaitCommittedLsn when commitIndex advances
  bool async_{false};
  bool stop_{false};
  bool dirty_{false};
};

}  // namespace bustub::replication
