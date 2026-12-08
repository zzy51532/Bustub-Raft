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
 * 方向一 C4：WAL 重置 / 回收**中途**的测试探针标签（生产装配方不设置，默认 nullptr）。
 *
 * 语义与 docs/整合/34 §4/§5 对应：
 *   - `kResetSegmentsRemoved`   ：I-5，`Reset()` 已删光旧段、新段/manifest 未建；
 *   - `kResetNewSegmentCreated` ：I-5，`Reset()` 新段已建、manifest 未更新；
 *   - `kTruncateSegmentsRemoved`：S-5，`TruncateBefore()` 已删部分旧段、base/manifest 未更新。
 *
 * 探针只在 POSIX 真崩测试里被接到 `crash_point::Hit(...)`；生产代码只判断函数指针非空。
 */
enum class WalLogTestStage : int {
  kResetSegmentsRemoved = 1,
  kResetNewSegmentCreated = 2,
  kTruncateSegmentsRemoved = 3,
};

/**
 * 方向一 C4（恢复确定性）：WAL 侧恢复诊断。
 *
 * 恢复是"磁盘为真相"的确定性过程：同样的目录必须装出同样的内存日志。这里记录最近一次
 * `Open()`/`Recover()` 实际做了什么，供测试断言与运维排障：
 *   - `truncated_bytes > 0`：尾部不完整记录/CRC 错被截断到前一条（允许，已记录日志事件）；
 *   - `contiguous == false`：段布局缺段/空洞，恢复必须 FENCE（拒绝启动）；
 *   - `error`：最近一次拒绝原因（成功时为空）。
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
 * 为什么分段：
 *   - 单文件在压缩时要整体重写（O(日志)、阻塞写）；
 *   - 分段后回收只是"删掉整段"，不重写、不阻塞；
 *   - 恢复可以只从快照之后的段开始重放。
 *
 * 记录格式与 `WalFile` 一致（24B 头 + payload + CRC32），但每个段文件多一个
 * 20 字节的文件头（magic 'WLS1' / version / start_index / base_term / CRC）。
 *
 * 下标是隐式的：段内第 j 条记录的下标 = start_index + j。因此"截断到前 k 条"
 * 在分段实现里 = 删除整段 + 重写最后一个保留段（`RewindTo`），而"回收" =
 * 删掉 end_index <= snapshot_index 的旧段（`TruncateBefore`）。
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
   * 语义上要求调用方已经把 index 之前的日志写进了快照。
   */
  auto TruncateBefore(int index, std::string *error) -> bool;

  /** PITR: before GC, copy reclaimed segments to this immutable archive directory. */
  void SetArchiveDir(std::string dir) { archive_dir_ = std::move(dir); }

  /** 方向一 C4：WAL 重置/回收中途探针（默认 nullptr；生产装配方永不设置）。 */
  void SetTestResetHook(void (*hook)(WalLogTestStage)) { test_reset_hook_ = hook; }

  /**
   * 方向一 P0-1（`docs/整合/37` §2）：删除旧段失败注入探针（默认 nullptr；生产装配方永不设置）。
   *
   * `hook(path)` 返回 true = 本次删除"失败"（不真正调用 filesystem，直接走失败路径）。
   * 目的：Windows（打开句柄占用）与 POSIX（权限/只读挂载）的真实失败注入方式不同，
   * 用这个探针可以在两个平台上确定性地覆盖"删旧段失败 → 拒绝继续"的错误路径与
   * "失败时绝不创建新段制造 wal hole"的不变量。
   */
  void SetTestRemoveFailureHook(bool (*hook)(const std::string &path)) { test_remove_failure_hook_ = hook; }

  auto SegmentCount() const -> std::size_t override { return tracked_segments_.load(std::memory_order_relaxed); }
  auto SnapshotIndex() const -> int { return base_index_; }
  auto LastSegmentStart() const -> int { return segments_.empty() ? 0 : segments_.back().start_index; }
  /** 方向一 C4：最近一次恢复的诊断快照（启动期单线程写，读侧拷贝）。 */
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
   * Phase 7 P2a：下一次追加的逻辑下标 = 活动段起始下标 + 活动段已写记录数。
   *
   * 不能用基类的 `base + 条数 + 1`：GC 只删完整旧段，`base_index_` 可能已经前移到
   * 活动段内部，二者不再等价。这里直接按"活动段物理位置"算，与恢复时的隐式下标一致
   * （段内第 j 条的下标 = start_index + j，所以下一条 = start_index + records）。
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
   * 方向一 C4：校验段链（相邻段"下一段起始 == 上一段起始 + 条数"，无空洞/重叠）。
   *
   * 与 base 无关的布局事实：Open() 就校验（缺中间段时立即拒绝启动）。
   */
  auto ValidateSegmentChain(std::string *error) const -> bool;
  /**
   * 方向一 C4：校验段布局**相对逻辑 base**（快照下标）。
   *
   * `base_index` 是恢复时使用的逻辑 base：第一段的起始下标必须 <= base+1
   * （更老的记录已被快照覆盖，允许跳过），否则说明"base+1 所在的段没了"——缺段 → FENCE。
   * 恢复只扫描、不改布局；任何不连续都返回 false 并填 error（绝不静默跳过缺失段）。
   */
  auto ValidateSegmentLayout(int base_index, std::string *error) const -> bool;
  /** 方向一 C4：恢复失败收口——填诊断 + `wal_recover_reject` 事件 + 返回 false（FENCE）。 */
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
   * 方向一 P0-1（`docs/整合/37` §2）：删除单个 WAL 段文件。
   *
   * 删除失败**不得静默忽略**：用 `filesystem_retry`（Windows 有限次退避重试；POSIX 单次）
   * 重试仍失败时返回 false + error，并由调用方决定 FENCE/拒绝启动。调用方必须在"全部旧段
   * 删干净"之前禁止创建新段，否则磁盘上"旧段 + 新段"并存会让下次恢复判 wal hole。
   */
  auto RemoveSegmentFile(const std::string &path, const char *operation, std::string *error) -> bool;
  /** 方向一 C4：调用 `test_reset_hook_`（默认 nullptr = 零行为变化）。 */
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
  void (*test_reset_hook_)(WalLogTestStage){nullptr};  // 方向一 C4：I-5/S-5 探针
  /** 方向一 P0-1：删除旧段失败注入探针（默认 nullptr；返回 true = 注入一次删除失败）。 */
  bool (*test_remove_failure_hook_)(const std::string &path){nullptr};
  /** 方向一 C4：恢复诊断（Open/Recover 在启动期单线程写；访问器只拷贝）。 */
  WalRecoveryDiagnostics recovery_diag_{};
};

}  // namespace bustub::replication
