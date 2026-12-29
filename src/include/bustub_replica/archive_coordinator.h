//===----------------------------------------------------------------------===//
//                         BusTub — src/include/bustub_replica/archive_coordinator.h
// 定位：归档调度器（后台单线程 + 有界队列；周期扫描本地快照代 / WAL 归档段并旁路上传）。
// WHY: 旁路 + 独立线程让对象存储的慢/失败不反压 Raft 数据面；状态持久化 + 幂等重试支持跨重启续传。
// CONTRACT: 公开 API 返回 bool + `std::string *error`，不抛异常；队列满返回 false 不阻塞；失败按
//      `retry_backoff_ms * 2^n` 退避；`Stop(true)` 排空队列并跑最后一轮扫描后 join；`Stop(false)` 丢弃排队项，
//      不跑最后一轮扫描，但等待当前工作项结束后才退出（当前工作项不可抢占）。
// INVARIANT: 只读本地目录 + 对象存储 I/O，**不写** SnapshotStore/WalLog、不改数据面/wire/disk；WAL 归档把 timeline
//      随段严格校验上传，**manifest 最后发布**（原子发布点：远端 manifest 存在 = 段 + timeline 完整），PITR
//      只从归档集合恢复；RPO lag 冻结。
// 文档：docs/整合/25_Phase6实施计划.md §5.5、docs/整合/37_未完成项优先级与执行计划.md。
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <condition_variable>  // NOLINT
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT

#include "replication/metrics.h"

namespace bustub::replica {

class ReplicaArchiveService;

/**
 * 归档调度器选项（ReplicaApp 生产路径使用默认值；测试/嵌入式可直接调小周期）。
 *
 * CONTRACT（构造时夹紧，不报错）：`interval_ms >= 1`、`max_queue >= 1`、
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
  /**
   * 最近一次**成功归档**的 Unix epoch 毫秒（0 = 还没有成功归档过）。
   *
   * 只在实际归档了快照/WAL 的成功动作上更新（幂等跳过不算"成功归档"）；
   * WHY: 不持久化该值，重启后从 0 重新开始——远端归档幂等，lag 仅用于观测，不影响正确性。
   */
  std::int64_t last_success_at{0};
  /**
   * `now − last_success_at`（秒，`archive_lag_seconds` 的采样值）。
   *
   * 在每次成功/失败的工作项结束时刷新（既包括实际归档，也包括幂等跳过与失败）：
   * 没有新的成功归档时该值随周期增长；Stop 之后不再刷新（指标冻结，不持续上涨）。
   * 还没有成功归档过、或系统时钟回拨 → 0。
   */
  double lag_seconds{0.0};
  /** 本地 SnapshotStore 的完整代数（最近一次扫描结果；未配置/未扫描过 = 0）。 */
  int snapshot_count{0};
};

/**
 * 归档调度器（后台单线程 + 有界队列）。
 *
 * 生命周期：`NEW → Start() → RUNNING → Stop(flush) → STOPPED`（一次性；Stop 后不可重启，
 * 需要新实例）。`RunOnce()` 是同步的一次性归档（不启动线程），给 CLI `--archive-now`
 * 与测试用；不能与 `Start()` 后的后台 worker 并发调用。
 *
 * CONTRACT: 恰好一个后台 worker 线程；所有状态/队列访问由内部 mutex 串行化；
 * `ReplicaArchiveService` 只**借用**，调用方必须保证它活过本对象。
 * WHY: ReplicaApp 的成员声明顺序保证 coordinator → archive_service → object_store 的
 * 析构顺序，worker 不会借用已析构的服务/store。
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
  /** 即 Stop(true)：join 归档 worker、尽量刷完队列并持久化状态。 */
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
   *              false = 丢弃排队项、不跑最后一轮扫描；等待正在执行的工作项结束后 join（App Start 失败回滚用）。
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

  // ── 归档指标 / RPO（lag 用可控时钟，便于测试与确定性验证）──────────────────
  /** 可控 epoch 毫秒时钟（生产 = `system_clock`；测试可注入 fake clock）。 */
  using EpochMillisClock = std::function<std::int64_t()>;

  /**
   * 测试用：替换计算 `archive_lag_seconds` / 成功时间戳的 epoch 毫秒时钟。
   *
   * 线程安全；传空函数 = 恢复系统时钟。只影响指标时间戳/lag，不影响 worker 的
   * `steady_clock` 周期调度与失败退避。
   */
  void SetEpochMillisClockForTesting(EpochMillisClock clock);

  /**
   * 把归档指标注册到 registry（幂等：重复调用不会重复登记）。
   *
   * 注册项：`archive_last_snapshot_index` / `archive_last_wal_index` /
   * `archive_lag_seconds` / `archive_failures_total` / `archive_retries_total` /
   * `archive_queue_depth` / `archive_bytes_total` /
   * `archive_last_success_timestamp_seconds` / `snapshot_count`。
   *
   * registry 为**借用**指针（nullptr = no-op），调用方保证它活过本对象；生产路径由
   * `ReplicaApp::Start()` 在启动归档线程前调用一次。gauge 的 getter 只读
   * `Status()` 快照（只持短锁，不阻塞数据面）。
   */
  void RegisterMetrics(replication::MetricsRegistry *registry);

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

  /** 持锁：当前 epoch 毫秒（可控时钟；未注入 = `system_clock`）。 */
  auto EpochMillisLocked() const -> std::int64_t;

  /** 持锁：重新采样 `lag_seconds_ = max(0, now − last_success_at) / 1000`。 */
  void RefreshLagLocked(std::int64_t now_ms);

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

  // ── 指标状态（计数器本身原子；其余由 mutex_ 保护）──────────────────────────
  /** 与 `failures_` / `retries_` / 上传字节数一一对应（registry 只存 Counter 指针）。 */
  replication::Counter failures_counter_;
  replication::Counter retries_counter_;
  replication::Counter bytes_counter_;
  /** 指标只注册一次（App Start 与直接调用方都可能调用 RegisterMetrics）。 */
  std::atomic<bool> metrics_registered_{false};
  /** 可注入 epoch 毫秒时钟（受 mutex_ 保护；空 = 系统时钟）。 */
  EpochMillisClock epoch_clock_;
  /** 最近成功归档时间（epoch 毫秒；0 = 还没有成功归档过）。 */
  std::int64_t last_success_at_ms_{0};
  /** `archive_lag_seconds` 采样值（秒）。 */
  double lag_seconds_{0.0};
  /** 本地 SnapshotStore 完整代数（最近一次扫描结果）。 */
  int snapshot_count_{0};
};

}  // namespace bustub::replica
