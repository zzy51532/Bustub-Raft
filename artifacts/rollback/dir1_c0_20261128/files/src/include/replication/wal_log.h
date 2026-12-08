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

  auto SegmentCount() const -> std::size_t override { return tracked_segments_.load(std::memory_order_relaxed); }
  auto SnapshotIndex() const -> int { return base_index_; }
  auto LastSegmentStart() const -> int { return segments_.empty() ? 0 : segments_.back().start_index; }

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
  auto CreateSegment(int start_index, std::string *error) -> bool;
  auto Rotate(std::string *error) -> bool;
  auto CloseActive() -> bool;
  auto OpenActive(std::string *error) -> bool;
  auto ScanSegmentFile(Segment &segment, std::vector<WalEntry> *entries, bool allow_truncate, std::string *error)
      -> bool;
  /** 把一段截断到恰好 keep 条记录（只重写这一段的文件尾，不动前面的段）。 */
  auto TruncateSegmentTo(Segment &segment, std::size_t keep, std::string *error) -> bool;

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
};

}  // namespace bustub::replication
