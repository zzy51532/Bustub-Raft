//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// archive_coordinator.h
//
// Identification: src/include/bustub_replica/archive_coordinator.h
//
// Phase 7 P1：归档调度器（后台单线程 + 有界队列；周期扫描本地快照代 / WAL 归档段，
// 调用 Phase 6 的 `ReplicaArchiveService` 旁路上传对象存储）。
//
// 定位：Phase 6 的 `ReplicaArchiveService` 是"无线程、由调用方显式触发"的门面
// （`ReplicaApp::ArchiveNow()` 只做一次性旁路归档）。本类在它之上补**调度闭环**：
//
//   - 后台单线程 worker：周期（`interval_ms`）扫描本地 SnapshotStore 的完整代与
//     WAL 归档段，只有出现"比已归档更新"的内容时才调用归档服务（幂等）；
//     归档 WAL 时把节点 `<data_dir>/wal_timeline.jsonl`（若存在，P0-2）随段一起
//     严格校验上传，manifest 记录其指纹并最后发布——target-time PITR 因此能只从
//     归档集合闭环恢复；历史（P0-2 之前）已归档但 manifest 缺 timeline 的集合会在
//     下一次扫描时自动补传一次 timeline 指纹；
//   - 有界队列（`max_queue`）：`EnqueueSnapshot(index)` / `EnqueueWal(index)` 立即
//     登记一个待归档项并唤醒 worker；队列满返回 false，绝不阻塞数据面；
//   - 失败重试退避：单个工作项最多 `max_retries` 次尝试，第 n 次失败后等待
//     `retry_backoff_ms * 2^n`（flush 停机时立即重试，不空等）；
//   - 状态持久化：`<data_dir>/archive_state.json`（**跨重启续传**）：
//       { "last_snapshot_index": N, "last_wal_index": M,
//         "last_error": "...", "updated_at": <epoch-ms> }
//     重启后 `last_*` 已覆盖的内容直接跳过（远端已存在 → 不再重复上传）；
//   - 停机：`Stop(flush)` 先停 worker；`flush=true`（默认）排空队列 + 跑最后一轮
//     扫描后 join（App 的 Stop 用这一档）；`flush=false` 丢弃排队项立即退出（回滚用）。
//
// 旁路原则（与 Phase 6 一致）：只读本地目录 + 对象存储 I/O；**不写** SnapshotStore /
// WalLog，**不改** Raft / 数据面 / wire / disk 格式。
//
// 错误语义：所有公开 API 返回 bool + `std::string *error`（可为 nullptr），不抛异常；
// 归档失败只记录状态并重试，不会让 App 的 Start/Stop 崩溃（Start 只在"coordinator
// 本身不可用"时失败，例如没有对象存储）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <condition_variable>  // NOLINT
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT

namespace bustub::replica {

class ReplicaArchiveService;

/**
 * 归档调度器选项（ReplicaApp 生产路径使用默认值；测试/嵌入式可直接调小周期）。
 *
 * 约束（构造时夹紧，不报错）：`interval_ms >= 1`、`max_queue >= 1`、
 * `max_retries >= 1`、`retry_backoff_ms >= 0`。
 */
struct ArchiveCoordinatorOptions {
  /**
   * 本地状态目录：`archive_state.json` 落在 `<data_dir>/archive_state.json`。
   * 空 = 只保留内存状态（不持久化，重启后从头扫描；远端归档本身幂等）。
   */
  std::string data_dir;
  /** 周期扫描间隔（毫秒；默认 5000，最小 1）。 */
  int interval_ms{5000};
  /** 有界队列容量（待归档工作项上限；默认 64，最小 1）。 */
  int max_queue{64};
  /** 单个工作项的最大尝试次数（默认 3，最小 1；含首次尝试）。 */
  int max_retries{3};
  /** 首次重试退避（毫秒；之后按 2 倍指数增长；默认 200，0 = 不等待）。 */
  int retry_backoff_ms{200};
};

/** `Status()` 的只读快照（按值返回，调用方无需持锁）。 */
struct ArchiveCoordinatorStatus {
  /** 是否可用（有对象存储；本地快照/WAL 目录未配置时只是"无事可做"的 no-op）。 */
  bool enabled{false};
  /** worker 线程是否在运行。 */
  bool running{false};
  /** 生命周期名："DISABLED" / "NEW" / "RUNNING" / "STOPPED"。 */
  std::string state;
  /** 配置的周期扫描间隔（毫秒）。 */
  int interval_ms{0};
  /** 当前排队的工作项数 / 队列容量。 */
  int queue_depth{0};
  int queue_capacity{0};
  /** 已完成（含失败）的周期扫描轮数。 */
  std::uint64_t cycles{0};
  /** 已处理的工作项数（成功 / 跳过 / 重试耗尽）。 */
  std::uint64_t processed{0};
  /** 成功的快照归档动作数（实际扫到新代并上传）。 */
  std::uint64_t snapshot_archives{0};
  /** 成功的 WAL 归档动作数（实际扫到新段并上传）。 */
  std::uint64_t wal_archives{0};
  /** 因幂等（index 已归档 / 本地没有新内容）而跳过的工作项数。 */
  std::uint64_t skipped{0};
  /** 重试耗尽后仍然失败的工作项数。 */
  std::uint64_t failures{0};
  /** 累计重试次数。 */
  std::uint64_t retries{0};
  /** 最近一次成功归档的最大快照 index（0 = 还没有归档过）。 */
  int last_snapshot_index{0};
  /** 最近一次成功归档的 WAL 最后 index（0 = 还没有归档过）。 */
  int last_wal_index{0};
  /** 最近一次失败原因（成功后清空）。 */
  std::string last_error;
  /** 状态最后一次更新的 Unix epoch 毫秒（与 archive_state.json 的 updated_at 一致）。 */
  std::int64_t updated_at{0};
};

/**
 * 归档调度器（Phase 7 P1）。
 *
 * 生命周期：`NEW → Start() → RUNNING → Stop(flush) → STOPPED`（一次性；Stop 后不可重启，
 * 需要新实例）。`RunOnce()` 是同步的一次性归档（不启动线程），给 CLI `--archive-now`
 * 与测试用；不能与 `Start()` 后的后台 worker 并发调用。
 *
 * 线程模型：恰好一个后台 worker 线程；所有状态/队列访问由内部 mutex 串行化；
 * `ReplicaArchiveService` 只借用，调用方必须保证它活过本对象（ReplicaApp 的声明顺序
 * 保证 coordinator → archive_service → object_store 的析构顺序）。
 */
class ArchiveCoordinator {
 public:
  /**
   * @param options  调度/持久化选项
   * @param service  归档服务（**借用**；nullptr = 禁用，Start 直接拒绝）
   */
  ArchiveCoordinator(ArchiveCoordinatorOptions options, ReplicaArchiveService *service);

  /** 便捷构造：默认选项（不持久化状态；周期 5s）。 */
  explicit ArchiveCoordinator(ReplicaArchiveService *service);
  ~ArchiveCoordinator();

  ArchiveCoordinator(const ArchiveCoordinator &) = delete;
  auto operator=(const ArchiveCoordinator &) -> ArchiveCoordinator & = delete;
  ArchiveCoordinator(ArchiveCoordinator &&) = delete;
  auto operator=(ArchiveCoordinator &&) -> ArchiveCoordinator & = delete;

  /**
   * 启动后台 worker（立即跑第一轮扫描，随后每 `interval_ms` 一轮）。
   *
   * 失败：禁用（无对象存储 / 无本地归档目录）、线程创建失败、Stop 之后重复 Start。
   * 已在运行时重复调用返回 true（幂等）。
   */
  auto Start(std::string *error) -> bool;

  /**
   * 停止 worker 并 join（幂等；未启动时只是清理，不报错）。
   *
   * @param flush true（默认）= 先排空队列 + 执行最后一轮扫描再退出（App Stop 用）；
   *              false = 丢弃排队项、尽快退出（App Start 失败回滚用）。
   */
  void Stop(bool flush = true);

  /**
   * 同步执行一轮扫描归档（快照 + WAL）+ 持久化状态；不启动后台线程。
   *
   * 供 CLI `--archive-now`（一次性触发，退出码 0/1）与测试使用。要求 `Enabled()` 且
   * 当前没有运行中的 worker；失败返回 false + error（已记录到状态里）。
   */
  auto RunOnce(std::string *error) -> bool;

  /**
   * 登记一个"快照 index 已就绪"的工作项（立即唤醒 worker；幂等，index 不大于已归档值时跳过）。
   *
   * 队列满 / 未运行 / 已禁用 → false（调用方按背压处理，不阻塞）。
   */
  auto EnqueueSnapshot(int index) -> bool;

  /** 登记一个"WAL 已封存到 index"的工作项；语义同 EnqueueSnapshot。 */
  auto EnqueueWal(int index) -> bool;

  /** 状态快照（线程安全；可在任意线程/任意生命周期阶段调用）。 */
  auto Status() const -> ArchiveCoordinatorStatus;

  /** 是否可用（构造时的判定：对象存储可用 + 至少一个本地归档目录非空）。 */
  auto Enabled() const -> bool { return enabled_; }

  /** worker 是否在运行。 */
  auto Running() const -> bool;

  /** 生命周期名（"DISABLED" / "NEW" / "RUNNING" / "STOPPED"）。 */
  auto StateName() const -> const char *;

  /** 状态文件路径（`<data_dir>/archive_state.json`；data_dir 为空时返回空串）。 */
  auto StatePath() const -> std::string;

  auto Options() const -> const ArchiveCoordinatorOptions & { return options_; }

 private:
  using Clock = std::chrono::steady_clock;

  enum class WorkKind : std::uint8_t { kScan = 0, kSnapshot = 1, kWal = 2 };
  enum class Lifecycle : std::uint8_t { kNew = 0, kRunning = 1, kStopped = 2 };

  struct WorkItem {
    WorkKind kind{WorkKind::kScan};
    /** 请求归档的快照 / WAL index（0 = 不指定，扫到多少归档多少）。 */
    int index{0};
  };

  /** worker 线程体：周期扫描 + 有界队列 + flush 收尾。 */
  void WorkerLoop();

  /**
   * 执行一个工作项（含失败重试退避）；成功 / 跳过 / 重试耗尽都会更新状态并持久化。
   *
   * @param error 非空时回填最后一次失败原因（成功时清空）。
   */
  auto ProcessItemWithRetries(const WorkItem &item, std::string *error) -> bool;

  /** 一轮完整扫描：快照 + WAL 两个已配置子系统各自幂等归档。 */
  auto ProcessScan(std::string *error, bool *skipped, bool *snapshot_archived, bool *wal_archived) -> bool;

  /** 归档本地 SnapshotStore 的完整代（只读扫描；没有新代 = 跳过）。 */
  auto ProcessSnapshot(int requested_index, std::string *error, bool *skipped, bool *archived) -> bool;

  /** 归档本地 WAL 归档段（只读扫描；没有新段 = 跳过）。 */
  auto ProcessWal(int requested_index, std::string *error, bool *skipped, bool *archived) -> bool;

  /** 可被 Stop 打断的重试退避；返回 false = 已请求"不 flush 停机"，应立即放弃。 */
  auto WaitBackoff(int backoff_ms) -> bool;

  /** 生命周期名（需要持锁）。 */
  auto StateNameLocked() const -> const char *;

  void RecordWorkSuccess(const WorkItem &item, bool skipped, bool snapshot_archived, bool wal_archived);
  void RecordWorkFailure(const WorkItem &item, const std::string &error);

  auto Enqueue(const WorkItem &item) -> bool;

  /** 从 `<data_dir>/archive_state.json` 读状态（需要持锁；文件不存在 = 成功 + 默认值）。 */
  auto LoadStateLocked() -> bool;

  /** 原子写 `<data_dir>/archive_state.json`（需要持锁；data_dir 空 = 成功 no-op）。 */
  void PersistStateLocked();

  auto IntervalMs() const -> int;
  auto QueueCapacity() const -> int;
  auto Attempts() const -> int;
  auto BackoffForAttempt(int attempt) const -> int;

  ArchiveCoordinatorOptions options_;
  ReplicaArchiveService *service_{nullptr};
  /** 构造时判定一次：service 可用 + 至少一个本地归档目录非空。 */
  const bool enabled_{false};

  mutable std::mutex mutex_;
  std::condition_variable wakeup_;
  std::deque<WorkItem> queue_;
  std::thread worker_;
  Lifecycle lifecycle_{Lifecycle::kNew};
  bool running_{false};
  bool stop_requested_{false};
  bool flush_on_stop_{false};
  bool final_scan_done_{false};
  bool state_loaded_{false};
  /** 并发 Stop 去重：join 只能做一次。 */
  bool stop_join_started_{false};

  // ── 共享状态 / 计数器（全部由 mutex_ 保护）──────────────────────────────
  int last_snapshot_index_{0};
  int last_wal_index_{0};
  std::string last_error_;
  std::int64_t updated_at_ms_{0};
  std::uint64_t cycles_{0};
  std::uint64_t processed_{0};
  std::uint64_t snapshot_archives_{0};
  std::uint64_t wal_archives_{0};
  std::uint64_t skipped_{0};
  std::uint64_t failures_{0};
  std::uint64_t retries_{0};
};

}  // namespace bustub::replica
