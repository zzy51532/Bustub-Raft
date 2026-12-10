//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_writer.h
//
// Identification: src/include/replication/wal_writer.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
// wal_writer.h — 组提交（group commit）：专用 IO 线程 + 任务队列。
//
// WHY: 并发越高，把多个等待者合并成一次 write + fsync 越划算；调用方只阻塞自己的
//      任务，不持锁等磁盘（fsync 只发生在 IO 线程）。
// INVARIANT: 同一 writer 内按入队顺序落盘；RewindTo/Reset 与写互斥，且排在入队时
//            队列里的任务之后执行。
// CONTRACT: Append 返回 true ⇔ 该记录已 fsync，调用方据此才能回 ACK；false 时不得 ACK。
// 文档：docs/整合/32_系统SLO与一致性契约.md §3.1（W2）、§4（I4/I7/I8）。
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <condition_variable>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replication/wal_entry.h"

namespace bustub::replication {

class WalStorage;
class WalTimeline;

/**
 * 组提交执行器：调用方把"要落盘的记录"扔进队列，阻塞在自己的任务上；IO 线程每次
 * 醒来把队列任务合并成一次 write + fsync，再一起唤醒等待者。
 *
 * CONTRACT: Append/AppendBatch 返回 true 表示"已 fsync"（可以 ACK / 推进
 * persisted_index）；false 不提供任何落盘保证，调用方必须回滚内存副作用。
 * RewindTo 与写串行，不会和 append 抢文件。
 */
class WalWriter {
 public:
  /** 绑定存储层并按其选项附加时间线；不启动 IO 线程。 */
  explicit WalWriter(WalStorage *file);
  /** 即 Stop()：拒新任务、排空队列并 join IO 线程，已 ACK 记录已落盘。 */
  ~WalWriter();

  WalWriter(const WalWriter &) = delete;
  auto operator=(const WalWriter &) -> WalWriter & = delete;

  /** 启动 IO 线程；已在运行返回 true，Stop 后不可重启。 */
  auto Start(std::string *error) -> bool;
  /**
   * 停止组提交线程：幂等（并发/重复调用安全），先拒绝新任务，再排空队列、join IO 线程。
   *
   * CONTRACT: "入队 + 停止判定"在同一把 mutex_ 下完成——否则 Submit 入队后 Stop
   * 抢先 join 掉 IO 线程，任务永远不会完成，调用方永久阻塞。
   */
  void Stop();

  /**
   * 提交一条记录，阻塞到它（及其之前的所有记录）write + fsync 完成。
   *
   * CONTRACT: 返回 true ⇒ 已物理写入并 fsync，调用方可推进 `persisted_index_` 或回 ACK；
   * 返回 false ⇒ 无任何"已落盘"保证（批次失败 / writer 停止 / 磁盘 IO 异常），不得 ACK，
   * 必须回滚内存副作用；`error` 非空时带失败原因。
   *
   * WHY 必须 fsync 之后才允许 ACK：ACK 之后客户端不再重试，若此刻崩溃，已确认的写就
   * 永久丢了（违反已提交不丢）；先 ACK 后落盘无法在重启后补救。
   */
  auto Append(const WalEntry &entry, std::string *error) -> bool;

  /** 提交一批记录，阻塞到整批落盘完成；整批只付一次 fsync。 */
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool;

  /** 把文件截断到前 `records` 条记录（与写操作串行执行）。 */
  auto RewindTo(std::size_t records, std::string *error) -> bool;

  /** 清空并重写整份日志（安装快照）：先 Reset 文件，再一次性写入 entries。 */
  auto ResetAndAppend(const std::vector<WalEntry> &entries, std::string *error) -> bool;

  // ── TEST HOOK: IO 线程崩溃点探针（仅测试；默认 nullptr 生产零行为变化）──────
  /**
   * TEST HOOK: 批次已出队、尚未开始任何 write+fsync 时在 IO 线程调用。
   *
   * 生产代码不能 include test/support/crash_point.h；测试侧把回调实现成
   * `crash_point::Hit(CrashPointId::kP2)` 或时序记录。回调只允许记录/崩溃，不得重入
   * WalWriter / RaftNode。默认 nullptr ⇒ 零行为差异。
   */
  using IoTestHook = void (*)();
  void SetIoTestHook(IoTestHook hook);

  /**
   * 安装快照版：Reset 之前先把基准下标挪到 `base_index`，
   * 这样新段的第一条记录正好是 base_index+1（分段 WAL 的隐式下标依赖它）。
   */
  auto ResetAtBase(int base_index, const std::vector<WalEntry> &entries, std::string *error) -> bool;

  /** 回收 <= upto_index 的旧段（与写操作串行执行，不会和 append 抢文件）。 */
  auto TruncateStorage(int upto_index, std::string *error) -> bool;

  /** 实际 fsync 次数（性能指标）。 */
  auto FsyncCount() const -> std::uint64_t;

  /** 已经成功落盘的记录条数。 */
  auto RecordsAppended() const -> std::uint64_t { return appended_records_.load(); }

  // ── WAL 时间线 sidecar（旁路；失败只告警，绝不阻塞/回滚 WAL）──────────────
  //
  // 时间线记录 `{index,term,ts_ms}` 追加到独立文件（默认 `<wal_dir>/wal_timeline.jsonl`），
  // 不改变 WalRecord/WalLog 的磁盘格式。写入点在 IO 线程、物理 append 成功之后：失败只计
  // metric + 告警，不影响 task->ok，调用方看不到差异。
  //
  // 构造时若 `WalStorage::GetTimelineOptions().path` 非空会自动打开（Builder 注入的生产
  // 路径）；`SetTimelinePath` 用于显式注入（测试/嵌入式），建议在 `Start()` 之前调用。

  /** 启用/替换时间线文件（空 `path` = 关闭）。打开失败只记录错误计数 + 告警。 */
  void SetTimelinePath(std::string path);
  void SetTimelineFsync(bool enabled);

  /** 是否已附加时间线文件；未附加返回 false（旁路关闭）。 */
  auto TimelineEnabled() const -> bool;
  /** 当前时间线文件路径；未启用时返回空串。 */
  auto TimelinePath() const -> std::string;
  /** 时间线追加成功 / 失败次数（metrics 口径，供 /metrics gauge 读取）。 */
  auto TimelineWrites() const -> std::uint64_t;
  /** 时间线追加失败累计次数（旁路指标，绝不影响 WAL 提交）。 */
  auto TimelineErrors() const -> std::uint64_t;
  /** Rewind/Reset 后成功裁剪时间线尾部的次数（诊断用）。 */
  auto TimelineTrims() const -> std::uint64_t;
  /** 最近一次时间线写入失败的原因；无失败为空串。 */
  auto TimelineLastError() const -> std::string;

 private:
  struct Task {
    std::vector<WalEntry> entries;
    bool rewind{false};
    bool reset{false};
    bool truncate{false};
    int base_index{-1};
    int truncate_index{0};
    std::size_t rewind_records{0};
    bool done{false};
    bool ok{true};
    /**
     * IO 循环是否已处理过本任务（成功或失败都会置 true）。
     *
     * WHY: Loop 的异常兜底只允许把未处理的任务标成失败；已成功的任务必须保持 ok=true
     * （它们的记录确实已经落盘）。
     */
    bool processed{false};
    std::string error;
  };

  auto Submit(const std::shared_ptr<Task> &task) -> bool;
  void Loop();

  /** 物理 append 成功之后追加时间线条目（只告警：失败不改变 task->ok）。 */
  void RecordTimelineEntries(const std::vector<WalEntry> &entries, int first_index);
  /** Rewind/Reset 之后把时间线尾部裁到 `max_index`（best-effort；失败只告警）。 */
  void TrimTimelineTo(int max_index);
  /** 用 `WalStorage` 注入的配置打开时间线（构造时调用一次）。 */
  void AttachTimelineFromStorage();
  /** 持有 `timeline_mutex_` 时调用：替换/打开时间线文件。 */
  void AttachTimelineLocked(const std::string &path, bool fsync);

  WalStorage *file_;
  std::thread thread_;
  /**
   * 任务队列 + 完成通知。
   * CONTRACT: "检查 stop_ → 入队"与"取批次 → 置 done"都在 mutex_ 下，保证不会出现
   * "Stop 之后入队、却没人消费"的丢任务。
   */
  std::mutex mutex_;
  std::condition_variable cv_;
  std::condition_variable completion_cv_;
  std::deque<std::shared_ptr<Task>> queue_;
  /** 串行化 Stop()：并发 Stop 只有一个执行 join，其余直接返回（避免 double join）。 */
  std::mutex stop_latch_;
  std::mutex io_mutex_;  // 真正写文件（含 RewindTo）的互斥
  std::atomic<bool> stop_{false};
  std::atomic<bool> running_{false};
  std::atomic<std::uint64_t> appended_records_{0};
  /** TEST HOOK: P-2 崩溃点探针（默认 nullptr；SetIoTestHook 可在 Start 前后调用）。 */
  std::atomic<IoTestHook> io_test_hook_{nullptr};

  // ── WAL 时间线 sidecar（旁路；不参与 WAL 格式/提交语义）──────────────────
  /** 时间线对象（Builder 创建时与 metrics gauge 共享；空 = 关闭）。 */
  std::shared_ptr<WalTimeline> timeline_;
  /** 保护 `timeline_` / `timeline_last_error_`：SetTimelinePath 与 IO 线程互斥。 */
  mutable std::mutex timeline_mutex_;
  std::atomic<std::uint64_t> timeline_writes_{0};
  std::atomic<std::uint64_t> timeline_errors_{0};
  std::atomic<std::uint64_t> timeline_trims_{0};
  std::string timeline_last_error_;  // timeline_mutex_ 保护
};

}  // namespace bustub::replication
