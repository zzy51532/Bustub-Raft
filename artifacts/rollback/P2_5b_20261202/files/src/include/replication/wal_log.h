//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_log.h
//
// Identification: src/include/replication/wal_log.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
// wal_log.h — 分段 WAL（`WalStorage` 实现）：段文件 + CURRENT manifest。
//
// WHY: 段级回收只删文件、不重写整份日志；恢复只需重放快照之后的段。代价是下标
//      不再是文件内偏移，而是"段起始 + 段内序号"（隐式），必须靠段链校验兜底。
// INVARIANT: 段间下标连续、无空洞/重叠；恢复只允许截断最后一段的 torn tail，其余
//            段头 CRC/段链异常一律 FENCE（拒绝启动，绝不静默跳过缺段）。
//
// 文档：docs/整合/34_崩溃矩阵与恢复语义.md §4/§8；32_系统SLO与一致性契约.md §3.1。
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "replication/wal_storage.h"

namespace bustub::replication {

/**
 * TEST HOOK: WAL 重置/回收中途的崩溃点标签（生产装配方不设置，默认 nullptr）。
 *
 * kResetSegmentsRemoved / kResetNewSegmentCreated 对应 Reset() 的"旧段已删、新段已建"
 * 两个半重置窗口；kTruncateSegmentsRemoved 对应 TruncateBefore() 的"段已删、base 未前移"。
 * 语义与 docs/整合/34 §4/§5 一一对应；只有 POSIX 真崩测试接入。
 */
enum class WalLogTestStage : int {
  kResetSegmentsRemoved = 1,
  kResetNewSegmentCreated = 2,
  kTruncateSegmentsRemoved = 3,
};

/**
 * 恢复诊断：记录最近一次 `Open()`/`Recover()` 实际做了什么（磁盘为真相，同目录必装出同样日志）。
 *
 * - `truncated_bytes > 0`：尾部不完整记录/CRC 错被截断到前一条（允许，且必须留证据）；
 * - `contiguous == false`：段布局缺段/空洞 → FENCE；
 * - `error`：最近一次拒绝原因（成功时为空）。
 */
struct WalRecoveryDiagnostics {
  int base_index{0};                     ///< 本次恢复使用的逻辑 base（快照下标）
  std::size_t segments{0};               ///< 目录里参与恢复的段数
  std::size_t records_recovered{0};      ///< `Recover()` 返回的尾部记录数（base 之后）
  std::uint64_t truncated_bytes{0};      ///< 尾部被截掉的不完整字节数（0 = 无截断）
  std::size_t truncated_segments{0};     ///< 发生过尾部截断的段数
  bool contiguous{true};                 ///< 段首下标连续、无空洞
  std::string error;                     ///< 最近一次拒绝启动的原因（FENCE）
};

/**
 * 分段 WAL：`<dir>/wal-<start_index>.log` + `<dir>/CURRENT` manifest。
 *
 * WHY 分段：单文件压缩要整体重写（O(日志)、阻塞写）；分段后回收 = 删整段，恢复 =
 * 从快照之后的段开始重放。记录格式同 `WalFile`（24B 头 + payload + CRC32），每段多
 * 20B 段头（magic 'WLS1' / version / start_index / base_term / CRC）。
 *
 * INVARIANT: 下标隐式——段内第 j 条 = start_index + j；"截断到前 k 条" = 删后续整段 +
 * 重写最后保留段（`RewindTo`），"回收" = 删 end_index <= snapshot_index 的旧段（`TruncateBefore`）。
 */
class WalLog : public WalStorage {
 public:
  explicit WalLog(std::string dir);
  ~WalLog() override;

  WalLog(const WalLog &) = delete;
  auto operator=(const WalLog &) -> WalLog & = delete;

  /** 打开目录、扫描已有段、定位到活动段末尾；不存在则创建第一个段。 */
  auto Open(std::string *error) -> bool;

  /** 测试/调优：一个段多大、多少条之后切段。 */
  void SetSegmentLimits(std::uint64_t bytes, std::size_t entries);

  /**
   * 回收：删掉"整段都 <= index"的旧段（活动段永远保留）。
   * CONTRACT: 调用方必须保证 index 之前的日志已进快照，否则回收会丢可恢复数据。
   */
  auto TruncateBefore(int index, std::string *error) -> bool;

  /** PITR: before GC, copy reclaimed segments to this immutable archive directory. */
  void SetArchiveDir(std::string dir) { archive_dir_ = std::move(dir); }

  /** TEST HOOK: WAL 重置/回收中途探针（默认 nullptr；生产装配方永不设置）。 */
  void SetTestResetHook(void (*hook)(WalLogTestStage)) { test_reset_hook_ = hook; }

  /**
   * TEST HOOK: 删除旧段失败注入（默认 nullptr；生产装配方永不设置）。
   *
   * `hook(path)` 返回 true = 本次删除"失败"（不真正调 filesystem）。Windows 的句柄占用
   * 与 POSIX 的权限/只读挂载失败方式不同，用探针可在两个平台确定性覆盖"删旧段失败 →
   * 拒绝继续、绝不建新段制造 wal hole"。
   */
  void SetTestRemoveFailureHook(bool (*hook)(const std::string &path)) { test_remove_failure_hook_ = hook; }

  auto SegmentCount() const -> std::size_t override { return tracked_segments_.load(std::memory_order_relaxed); }
  auto SnapshotIndex() const -> int { return base_index_; }
  auto LastSegmentStart() const -> int { return segments_.empty() ? 0 : segments_.back().start_index; }
  /** 最近一次恢复的诊断快照（启动期单线程写；访问器只拷贝）。 */
  auto LastRecoveryDiagnostics() const -> WalRecoveryDiagnostics { return recovery_diag_; }

  // ---- WalStorage ----
  auto Append(const WalEntry &entry, std::string *error) -> bool override;
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override;
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool override;
  auto RewindTo(std::size_t records, std::string *error) -> bool override;
  auto Reset(std::string *error) -> bool override;
  auto SizeBytes() const -> std::uint64_t override;
  auto RecordCount() const -> std::size_t override { return total_records_; }
  auto FsyncCount() const -> std::uint64_t override { return fsync_count_; }
  void SetBaseIndex(int index) override;
  auto BaseIndex() const -> int override { return base_index_; }
  /**
   * 下一次追加的逻辑下标 = 活动段起始 + 活动段已写记录数。
   *
   * WHY 不用基类的 `base + 条数 + 1`：GC 只删完整旧段，`base_index_` 可能前移到活动段
   * 内部，两者不再等价；按活动段物理位置算才与恢复时的隐式下标一致。
   */
  auto NextAppendIndex() const -> int override {
    if (segments_.empty()) {
      return base_index_ + 1;
    }
    const auto &last = segments_.back();
    return last.start_index + static_cast<int>(last.records);
  }

 private:
  struct Segment {
    int start_index{0};
    std::size_t records{0};
    std::string path;
  };

  auto LoadManifest(std::string *error) -> bool;
  auto SaveManifest(std::string *error) -> bool;
  auto ScanDirectory(std::string *error) -> bool;
  /**
   * 校验段链：相邻段"下一段起始 == 上一段起始 + 条数"，无空洞/重叠。
   * INVARIANT: 与 base 无关的布局事实，`Open()` 即校验（缺中间段立即 FENCE）。
   */
  auto ValidateSegmentChain(std::string *error) const -> bool;
  /**
   * 校验段布局相对逻辑 base（快照下标）：首段起始必须 <= base+1。
   *
   * WHY: 更老的记录已被快照覆盖（允许跳过），但 base+1 所在段必须还在；缺失即 FENCE。
   * 恢复只扫描、不改布局；任何不连续返回 false 并填 error，绝不静默跳过缺失段。
   */
  auto ValidateSegmentLayout(int base_index, std::string *error) const -> bool;
  /** 恢复失败收口：填诊断 + `wal_recover_reject` 事件 + 返回 false（FENCE）。 */
  auto FailRecovery(const std::string &reason, std::string *error) -> bool;
  auto CreateSegment(int start_index, std::string *error) -> bool;
  auto Rotate(std::string *error) -> bool;
  auto CloseActive() -> bool;
  auto OpenActive(std::string *error) -> bool;
  auto ScanSegmentFile(Segment &segment, std::vector<WalEntry> *entries, bool allow_truncate, std::string *error)
      -> bool;
  /** 把一段截断到恰好 keep 条记录（只重写这一段的文件尾，不动前面的段）。 */
  auto TruncateSegmentTo(Segment &segment, std::size_t keep, std::string *error) -> bool;
  /**
   * 删除单个 WAL 段文件。
   *
   * INVARIANT: 删除失败不得静默忽略（重试后仍失败 → false + error，调用方 FENCE/拒绝启动）；
   * "全部旧段删干净"之前禁止创建新段，否则新旧段并存会让下次恢复判 wal hole。
   */
  auto RemoveSegmentFile(const std::string &path, const char *operation, std::string *error) -> bool;
  /** 调用 `test_reset_hook_`（默认 nullptr = 零行为变化）。 */
  void NotifyTestReset(WalLogTestStage stage);

  std::string dir_;
  std::string manifest_path_;
  std::string archive_dir_;
  std::vector<Segment> segments_;
  int base_index_{0};
  std::uint64_t segment_bytes_{64ULL * 1024 * 1024};
  std::size_t segment_entries_{100000};
  std::uint64_t total_records_{0};
  std::uint64_t fsync_count_{0};
  std::FILE *active_{nullptr};
  std::uint64_t active_bytes_{0};
  std::size_t active_records_{0};
  // 指标/诊断读取用：不加锁，由写路径维护（避免 HTTP 线程读 segments_ 数据竞争）。
  std::atomic<std::uint64_t> tracked_bytes_{0};
  std::atomic<std::size_t> tracked_segments_{0};
  void (*test_reset_hook_)(WalLogTestStage){nullptr};  // TEST HOOK: I-5/S-5 探针
  /** TEST HOOK: 删除旧段失败注入探针（默认 nullptr；返回 true = 注入一次删除失败）。 */
  bool (*test_remove_failure_hook_)(const std::string &path){nullptr};
  /** 恢复诊断（Open/Recover 在启动期单线程写；访问器只拷贝）。 */
  WalRecoveryDiagnostics recovery_diag_{};
};

}  // namespace bustub::replication
