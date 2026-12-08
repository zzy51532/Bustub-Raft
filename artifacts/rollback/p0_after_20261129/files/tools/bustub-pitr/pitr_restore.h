//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// pitr_restore.h
//
// Identification: tools/bustub-pitr/pitr_restore.h
//
// Phase 7 P2b：精确 PITR 恢复核心（对象存储 → 本地可启动布局）。
//
// 定位：`bustub-pitr` CLI 的**可测试内核**。输入是对象存储里的归档
// （Phase 6 布局：`<p>/snapshots/snap-<N>/...` + `<p>/wal/wal-*.log`），
// 输出是 `replicationd` 能直接加载的恢复目录：
//
//   <out>/snap/snap-<N>/{MANIFEST,state.bin}   # SnapshotStore 只认 snap-<N>/（不摊平）
//   <out>/raft/{CURRENT,wal-*.log}             # WAL 精确截断到 target index
//   <out>/raft/hard_state.bin                  # HST1（term 不回退，voted_for=-1）
//   <out>/hard_state.bin                       # 同上；pitr_restore.sh 布局兼容副本
//   <out>/PITR_INFO                            # 可审计恢复元数据
//   <out>/PITR_WAL_META                        # WAL 截断细节（机器可读）
//
// 关键约束（与任务/Phase 6/7 口径一致）：
//   1) 只**读**对象存储、只**写**输出目录；不改 wire/disk/WalLog 磁盘格式，
//      不碰 SnapshotStore/ReplicaServer 公共 API；
//   2) 快照走 `SnapshotArchiver::FetchGeneration`（含 MANIFEST/ARCHIVE_META/state CRC
//      交叉校验）；WAL 走 `wal_archive::FetchFrom`（含 manifest/段头/记录 CRC/SHA-256
//      严格校验）；
//   3) `--target-time` 只用 `WalTimeline`（JSONL sidecar）做时间→index 解析；
//      **没有 timeline / timeline 损坏时明确报错，绝不猜**；
//   4) WAL 截断复用 C++ `WalLog`（WLS1 段 + CURRENT）与 `HardState`（HST1），
//      与 `WalRecord` 磁盘字节完全一致；
//   5) 退出码与 `scripts/linux/pitr_restore.sh` 对齐（0/2/3/4/5/6/7），不新增码值。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace bustub::pitr {

/**
 * 退出码：与 `scripts/linux/pitr_restore.sh` / `pitr_truncate_wal.py` 逐值对齐。
 *
 * 本 CLI 新增的失败场景（对象存储不可用 / timeline 缺失 / 本地 IO）也映射到
 * 这 6 个失败码上，绝不发明新码值：
 *   - 对象存储 URI 在本 build 不可用（如 s3）= 2（请求本身无法执行，属用法/环境）；
 *   - 归档缺快照 / 快照 MANIFEST/state_crc 非法 / timeline 缺失或损坏 = 3；
 *   - 输出目录写失败 / 恢复产物自检失败 = 3（"归档/产物非法"一族）；
 *   - WAL 归档整体缺失 = 5（缺段）；WAL 在 target 之前结束 = 7；损坏 = 6。
 */
enum class ExitCode : int {
  kOk = 0,                      ///< 成功
  kUsage = 2,                   ///< 参数/用法/输出目录非空（未加 --force）/对象存储不可用
  kArchiveInvalid = 3,          ///< 快照归档或 timeline 缺失/非法；输出产物自检失败
  kTargetNotAfterSnapshot = 4,  ///< target <= 所选快照 index（PITR 必须晚于快照 base）
  kWalGap = 5,                  ///< WAL 归档缺段/不连续（含整份 WAL 归档缺失）
  kWalCorrupt = 6,              ///< WAL 段头/记录 CRC/格式损坏
  kWalEndsBeforeTarget = 7,     ///< WAL 归档在 target 之前结束（最后 index != target）
};

/** 枚举 → 进程退出码。 */
auto ExitCodeValue(ExitCode code) -> int;

/** 枚举 → 稳定短名（日志/证据用，如 "wal-corrupt"）。 */
auto ExitCodeName(ExitCode code) -> const char *;

/** CLI 解析后的恢复参数（`main.cpp` 只做语法解析，语义校验全在这里）。 */
struct RestoreOptions {
  /** `--object-store-uri`：`file:///abs/root`、`/abs/root`、`C:/abs/root` 等。 */
  std::string object_store_uri;
  /** `--archive-prefix`：远端命名空间前缀（空 = URI 根；快照 `<p>/snapshots/...`，WAL `<p>/wal/...`）。 */
  std::string archive_prefix;

  /** `--snapshot-index N`：钉死快照世代（单独出现 = 只恢复快照，不重放 WAL）。 */
  bool has_snapshot_index{false};
  int snapshot_index{0};
  /** `--target-index N`：PITR 目标 index（自动选 index <= N 的最大快照）。 */
  bool has_target_index{false};
  int target_index{0};
  /** `--target-time TS`：PITR 目标时间（Unix 毫秒或 `YYYY-MM-DDTHH:MM:SS[.mmm]Z`）。 */
  bool has_target_time{false};
  std::int64_t target_time_ms{0};

  /** `--out DIR`。 */
  std::string out_dir;
  /** `--force`：允许覆盖非空输出目录（只清理本工具产物，不动其它文件）。 */
  bool force{false};
  /**
   * 可选 `--timeline <path>`：显式提供本地 `wal_timeline.jsonl`（运维兜底/审计）。
   * 缺省 = 使用归档集合里的 timeline：`wal_archive::FetchFrom` 按 manifest 记录的
   * size/crc/index_range/sha256 校验后落到临时目录，PITR 只读这份副本；归档集合
   * 没有 timeline 时明确退出 3，绝不猜。
   */
  std::string timeline_path;
  /** 恢复元数据里记录的 state machine 种类（kv|log；只写元数据，不影响字节）。 */
  std::string state_machine{"kv"};
};

/** 一次成功恢复的关键产物信息（CLI 摘要、测试断言、审计共用）。 */
struct RestoreReport {
  /** `snapshot+truncated_wal`（含 WAL 重放）或 `snapshot_only`（只恢复快照）。 */
  std::string restore_mode{"snapshot+truncated_wal"};
  int snapshot_index{0};
  int snapshot_term{0};
  int target_index{0};
  int target_term{0};
  int last_wal_index{0};
  int last_wal_term{0};
  int hard_state_term{0};
  int records_replayed{0};
  int segments_emitted{0};
  /** `--target-time` 解析结果：timeline 里被选中的记录（index/ts）与来源描述。 */
  bool timeline_used{false};
  std::string timeline_source;
  std::int64_t target_time_ms{0};
  std::int64_t resolved_time_ms{0};
  /** 产物布局（绝对/用户给定路径；供日志与审计）。 */
  std::string snapshot_generation;
  std::string wal_dir;
  std::string hard_state_file;
  std::string hard_state_raft_file;
  /** 规范化后的对象存储 URI 与归档前缀（证据用）。 */
  std::string object_store_uri;
  std::string archive_prefix;
};

/**
 * 解析 `--target-time` 参数：
 *   - 纯十进制整数 = Unix epoch **毫秒**（与 `WalTimelineRecord::ts_ms` 同口径）；
 *   - `YYYY-MM-DDTHH:MM:SS[.mmm]Z` = UTC 时间（必须带 'T' 与 'Z'，不猜本地时区）。
 * 失败返回 false（不修改 *ts_ms）。
 */
auto ParseTargetTime(const std::string &text, std::int64_t *ts_ms) -> bool;

/**
 * 执行一次 PITR 恢复（**不抛异常**）。
 *
 * @param options 恢复参数（语义校验在此完成）
 * @param report  可空；成功时回填恢复产物信息（失败时内容未定义）
 * @param error   可空；失败时填面向人的原因（稳定前缀，便于测试断言）
 * @return 与 `pitr_restore.sh` 对齐的退出码
 */
auto RunRestore(const RestoreOptions &options, RestoreReport *report, std::string *error) -> ExitCode;

}  // namespace bustub::pitr
