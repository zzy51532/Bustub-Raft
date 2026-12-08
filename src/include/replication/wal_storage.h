//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_storage.h
//
// Identification: src/include/replication/wal_storage.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "replication/wal_entry.h"
#include "replication/wal_timeline.h"

namespace bustub::replication {

/**
 * 落盘后端的统一接口。
 *
 * 两个实现：
 *   - `WalFile`：单文件（早期实现，简单、适合测试）；
 *   - `WalLog`：分段目录 + manifest（产品化形态，支持按段回收）。
 *
 * `WalWriter` 只依赖这个接口，所以上层不用关心底层是单文件还是分段。
 */
class WalStorage {
 public:
  virtual ~WalStorage() = default;

  virtual auto Append(const WalEntry &entry, std::string *error) -> bool = 0;
  virtual auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool = 0;
  virtual auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool = 0;
  virtual auto RewindTo(std::size_t records, std::string *error) -> bool = 0;
  virtual auto Reset(std::string *error) -> bool = 0;

  virtual auto SizeBytes() const -> std::uint64_t = 0;
  virtual auto RecordCount() const -> std::size_t = 0;
  virtual auto FsyncCount() const -> std::uint64_t = 0;

  /** 分几段/几个文件（单文件实现恒为 1）；并发安全，供指标读取。 */
  virtual auto SegmentCount() const -> std::size_t { return 1; }

  /** 分段实现用：下一个段从哪个逻辑下标开始（单文件实现忽略）。 */
  virtual void SetBaseIndex(int index) { (void)index; }
  virtual auto BaseIndex() const -> int { return 0; }

  /**
   * 回收：删掉"整段都 <= index"的旧段。只对分段实现有意义，
   * 单文件实现退化成空操作（它的压缩路径是 `Reset` + 重写）。
   */
  virtual auto TruncateBefore(int index, std::string *error) -> bool {
    (void)index;
    (void)error;
    return true;
  }

  // ── Phase 7 P2a：WAL 时间线 sidecar（纯旁路；不影响任何磁盘格式）──────────────
  /**
   * Builder 在 `SetWalStorage` 之前注入时间线配置（空 path = 关闭）。
   *
   * 刻意做成**非虚的普通配置字段**：WalLog/WalFile/测试内存实现都自动继承，
   * 不需要各自转发；`WalWriter` 构造时读取一次。
   */
  void SetTimelineOptions(WalTimelineOptions options) { timeline_options_ = std::move(options); }
  auto GetTimelineOptions() const -> const WalTimelineOptions & { return timeline_options_; }

  /**
   * 下一次追加会拿到的逻辑下标（1-based）。
   *
   * 默认 = `BaseIndex() + RecordCount() + 1`（单文件/内存实现）；分段 WAL 覆盖为
   * "活动段起始下标 + 活动段记录数"（GC 删段后 base 与物理位置不再等价）。
   */
  virtual auto NextAppendIndex() const -> int { return BaseIndex() + static_cast<int>(RecordCount()) + 1; }

 private:
  /** P2a：时间线 sidecar 配置（默认空 = 关闭，测试/嵌入式内存实现零行为变化）。 */
  WalTimelineOptions timeline_options_;
};

}  // namespace bustub::replication
