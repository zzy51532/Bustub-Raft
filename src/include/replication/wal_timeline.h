//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_timeline.h
//
// Identification: src/include/replication/wal_timeline.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <vector>

namespace bustub::replication {

class WalTimeline;

/**
 * 时间线 sidecar 的固定文件名（`<wal_dir>/wal_timeline.jsonl`）。
 *
 * 归档侧（`wal_archive` 的 manifest / `bustub-pitr`）复用这一个常量，避免
 * "写的人用 A、读的人用 B" 的漂移；它只是旁路文件，不属于 WAL 磁盘格式。
 */
inline constexpr const char *kTimelineFileName = "wal_timeline.jsonl";

/**
 * 归档校验用的时间线文件指纹（`ValidateTimelineText` 的输出）。
 *
 * 语义与 `WalTimeline` 的"加载侧宽容"不同：这里是**归档严格校验**——
 * 文件里任何一行解析不了都算损坏（不做崩溃尾巴截断）。
 */
struct WalTimelineFileInfo {
  std::uint64_t bytes{0};       ///< 文件字节数（含换行；空文件 = 0）
  std::uint64_t records{0};     ///< 有效记录条数（空文件 = 0）
  std::int64_t first_index{0};  ///< 第一条记录 index（空文件 = 0）
  std::int64_t last_index{0};   ///< 最后一条记录 index（空文件 = 0）
};

/**
 * 只读**严格**校验一段时间线文本（归档上传 / 下载侧共用）。
 *
 * 规则：
 *   - 空文件合法（records=0）；空行（含末尾换行）被忽略；
 *   - 每一非空行必须是合法 JSONL 记录（`index`/`term`/`ts_ms` 三个整数）；
 *   - `index` 必须严格递增且为正；`ts_ms` 必须非降序（与 `WalTimeline` 写出侧
 *     的 clamp 语义一致，回退即视为被篡改）；
 *   - 本函数**不修改**输入、不做任何 IO。
 *
 * 失败返回 false + error（以稳定前缀 `corrupt wal timeline` 开头，便于 PITR
 * 归类为"归档非法"）；成功时 `*info` = 文件指纹。
 */
auto ValidateTimelineText(const std::string &text, WalTimelineFileInfo *info, std::string *error) -> bool;

/** 时间线 sidecar 配置（Builder 经 `WalStorage` 交给 `WalWriter`，不参与 WAL 磁盘格式）。 */
struct WalTimelineOptions {
  /** 文件路径；空 = 关闭时间线（默认行为，测试/嵌入式内存实现的缺省值）。 */
  std::string path;
  /** 每条记录后 fsync（默认 false：sidecar 不该拖慢组提交；崩溃丢尾部可接受）。 */
  bool fsync{false};
  /**
   * 可选：Builder 已创建并打开的时间线对象。
   *
   * 非空时 `WalWriter` 直接复用同一实例（不重复打开文件），Builder 也就拿得到
   * 同一个对象给 `/metrics` 注册 gauge（Append/Error 计数）。
   */
  std::shared_ptr<WalTimeline> timeline;
};

/** 一行时间线记录（JSONL：`{"index":..,"term":..,"ts_ms":..}`）。 */
struct WalTimelineRecord {
  std::int64_t index{0};
  std::int64_t term{0};
  std::int64_t ts_ms{0};
};

/** 扫描报告：损坏行/重复/非单调计数（诊断用，不阻塞加载；最多保留若干条错误文本）。 */
struct WalTimelineScanReport {
  std::size_t total_lines{0};
  std::size_t blank_lines{0};
  std::size_t valid_records{0};
  std::size_t corrupt_lines{0};
  std::size_t duplicate_index{0};
  std::size_t non_monotonic{0};
  /** 前若干条诊断（`corrupt line 3: ...` / `duplicate index 2 at line 5`）。 */
  std::vector<std::string> errors;

  auto Ok() const -> bool { return corrupt_lines == 0 && duplicate_index == 0 && non_monotonic == 0; }
};

/**
 * WAL 时间线 sidecar（Phase 7 P2a，**纯旁路**）。
 *
 * 目的：给"按时间点找回 Raft index"这类运维/审计查询一个**只读**的数据源，
 * 同时**完全不碰** WAL 磁盘格式：`WalRecord`/`WalLog` 的编码、文件头、CURRENT
 * 全部保持原样，时间线只是 `<wal_dir>/wal_timeline.jsonl` 这个独立追加文件。
 *
 * 一行一条（JSONL，UTF-8）：
 *
 *   {"index":12,"term":3,"ts_ms":1764000000123}
 *
 * 语义/不变量：
 *   - `index` = WAL 记录的**隐式逻辑下标**（1-based；分段 WAL 里 = 段起始下标 + 段内偏移）；
 *   - `term` = 该记录所属 Raft term（`WalEntry::term`）；
 *   - `ts_ms` = 追加成功时的墙上时钟（Unix 毫秒）；加载/追加时保证**非降序**，
 *     便于 `LookupIndexAtOrBefore` 二分；
 *   - `index` 必须**严格递增**：重复下标或回退下标在 `Append` 时拒绝（只告警，不影响
 *     WAL 提交）；加载时按同样规则校验并把违规行计入 `WalTimelineScanReport`。
 *
 * 损坏行策略（追加文件 + 崩溃可能只写了一半）：
 *   - 无法解析的行**跳过并计数**（`corrupt_lines`），不阻塞加载；
 *   - 末尾残缺行（没有换行）若无法解析，`Open` 时截掉，保证后续追加不会与残缺行粘连；
 *   - 重复/非单调行跳过并计数（`duplicate_index` / `non_monotonic`），有效记录保持
 *     "index 严格递增"。
 *
 * 线程安全：本类所有公开方法可被多线程调用（内部一把 mutex）；IO 线程追加与
 * HTTP/metrics 线程读取计数不会互相破坏状态。
 */
class WalTimeline {
 public:
  /** 仅保存路径与 fsync 开关，不打开文件；加载由 Open 完成。 */
  explicit WalTimeline(std::string path, bool fsync = false);
  /** 加锁后 fclose 时间线文件句柄；未 Open 或已 Close 则无操作。 */
  ~WalTimeline();

  WalTimeline(const WalTimeline &) = delete;
  auto operator=(const WalTimeline &) -> WalTimeline & = delete;

  /** `<wal_dir>/wal_timeline.jsonl`；空目录返回文件名本身（当前目录）。 */
  static auto PathForWalDir(const std::string &wal_dir) -> std::string;

  /** 当前墙上时钟（Unix 毫秒）；测试/实现共用这一个时钟口径。 */
  static auto NowMs() -> std::int64_t;

  /**
   * 创建父目录 → 以追加方式打开文件 → 把已有记录加载进内存索引。
   *
   * 返回 false = 文件打不开（路径非法/没权限）；文件里的损坏行**不会**导致失败，
   * 只体现在 `LastScanReport()`。可重复调用（例如截断后重开）。
   */
  auto Open(std::string *error) -> bool;

  /**
   * 追加一条记录；`index` 必须严格大于上一条有效记录（重复/回退返回 false + error，
   * 并计入 `ErrorCount()`），`ts_ms` 小于上一条时会被抬到上一条（保持非降序）。
   */
  auto Append(const WalTimelineRecord &record, std::string *error) -> bool;
  /** 转发到记录版 Append（拼出 index/term/ts_ms），语义相同。 */
  auto Append(std::int64_t index, std::int64_t term, std::int64_t ts_ms, std::string *error) -> bool;

  /** 全量重扫文件，返回有效记录（损坏/重复/回退行跳过，不报错）。 */
  auto Load(std::vector<WalTimelineRecord> *records, std::string *error) -> bool;

  /** 同 `Load`，额外返回扫描报告（损坏行 / 重复 / 非单调计数 + 前若干条诊断）。 */
  auto Scan(std::vector<WalTimelineRecord> *records, WalTimelineScanReport *report, std::string *error) -> bool;

  /**
   * 丢掉 `index > max_index` 的记录（`RewindTo`/`Reset` 之后调用）。
   *
   * 时间线是 sidecar，允许比 WAL 多出"后来被回退掉"的尾部；下次追加前必须丢干净，
   * 否则新记录的下标会小于时间线尾 → 被 `Append` 拒绝。实现 = 原子重写整个文件
   * （只保留有效记录），失败返回 false（调用方只告警）。
   */
  auto TruncateAfter(std::int64_t max_index, std::string *error) -> bool;

  /** 时间查找：返回 `ts_ms` 之前（含）最后一条记录的下标；没有更早记录返回 false。 */
  auto LookupIndexAtOrBefore(std::int64_t ts_ms, std::int64_t *index) const -> bool;
  /** 取 ts_ms 之前（含）最后一条完整记录；为空或全部更晚返回 false。 */
  auto LookupRecordAtOrBefore(std::int64_t ts_ms, WalTimelineRecord *record) const -> bool;

  /** 取最后一条有效记录；时间线为空返回 false，出参可为 nullptr。 */
  auto LastRecord(WalTimelineRecord *record) const -> bool;
  /** 内存中有效记录条数（已剔除损坏/重复/回退行），持锁读取。 */
  auto Size() const -> std::size_t;
  /** 内存中没有有效记录时为 true（等价 Size()==0），持锁读取。 */
  auto Empty() const -> bool;

  /** 构造时给定的时间线路径；路径不可变，读取不持锁。 */
  auto Path() const -> const std::string &;
  /** 是否每次追加后 fsync；可运行时用 SetFsyncEnabled 切换。 */
  auto FsyncEnabled() const -> bool;
  void SetFsyncEnabled(bool enabled);

  /** 追加成功/失败次数（metrics 口径；失败只告警，不影响 WAL 提交）。 */
  auto AppendCount() const -> std::uint64_t;
  /** 累计追加失败次数（与 AppendCount 同口径），持锁读取。 */
  auto ErrorCount() const -> std::uint64_t;
  /** 最近一次追加失败的原因；从未失败时返回空串。 */
  auto LastError() const -> std::string;

  /** 最近一次 `Open`/`Load` 的扫描报告（损坏行/重复/非单调）；没有返回全零报告。 */
  auto LastScanReport() const -> WalTimelineScanReport;

 private:
  auto LoadLocked(std::vector<WalTimelineRecord> *records, WalTimelineScanReport *report, std::string *error) -> bool;
  auto AppendLocked(const WalTimelineRecord &record, std::string *error) -> bool;
  auto EnsureOpenLocked(std::string *error) -> bool;
  void CloseLocked();

  mutable std::mutex mutex_;
  std::string path_;
  bool fsync_{false};
  std::FILE *file_{nullptr};
  /** 有效记录（index 严格递增、ts_ms 非降序）。 */
  std::vector<WalTimelineRecord> records_;
  WalTimelineScanReport last_report_;
  std::uint64_t append_count_{0};
  std::uint64_t error_count_{0};
  std::string last_error_;
};

}  // namespace bustub::replication
