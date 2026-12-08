//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_archive_service.h
//
// Identification: src/include/bustub_replica/replica_archive_service.h
//
// Phase 6 S5：快照 / WAL 归档服务（旁路对象存储；数据面零改动）。
//
// 定位：把 Phase 5 已冻结的本地写路径（`SnapshotStore` 的 `snap-<index>` 世代目录、
// `WalLog::TruncateBefore` 已封存的 `archive_dir`）**只读**地旁路上传到 `ObjectStore`，
// 并提供列举/恢复入口。它不写 `SnapshotStore` / `WalLog` / `ReplicaServer`，不启动
// 后台线程（归档由调用方显式触发，见 `ReplicaApp::ArchiveNow()`）。
//
// 目录约定（与 docs/整合/25_Phase6实施计划.md §5.5/§5.6 对齐；`<p>` = archive_prefix）：
//
//   <p>/snapshots/snap-<index>/{MANIFEST,state.bin,ARCHIVE_META}   # SnapshotArchiver 布局
//   <p>/wal/wal-<start>.log + <p>/wal/wal_timeline.jsonl（可选）
//       + <p>/wal/wal_archive.manifest                            # wal_archive 布局
//
// 其中 `p` 为空时两段命名空间仍是 `snapshots/...` 与 `wal/...`（不会互相覆盖）。
// P0-2 起 `wal_archive.manifest` 会记录 timeline 的文件名/size/crc/index_range/
// sha256；manifest 最后发布，因此"远端存在 manifest"= 段 + timeline 都已完整上传。
//
// 语义：
//   - `ArchiveSnapshots()`：枚举本地 SnapshotStore 目录里的**完整代**（同时存在
//     `MANIFEST` + `state.bin` 的 `snap-<index>` 目录，按 index 升序），逐代调用
//     `SnapshotArchiver::ArchiveGeneration`（幂等：远端已有一致归档时跳过）；
//   - `ArchiveWal()`：调用 `wal_archive::CopyTo` 把本地 WAL 归档目录整份上传
//     （严格校验段头/记录 CRC；空归档 = false + "empty"）；
//   - `FetchSnapshot()/FetchWal()`：从对象存储恢复（快照恢复为 SnapshotStore 相同的
//     世代目录布局；WAL 恢复到"不存在或为空"的目标目录）；
//   - `ListSnapshots()/ListWal()/List()`：列举远端归档（快照用 ARCHIVE_META，
//     WAL 用远端 manifest；只读，不做段文件下载）。
//
// 错误语义：所有 API 返回 bool + `std::string *error`（可为 nullptr），不抛异常；
// 失败串保持底层模块的稳定分类（`not found: ` / `checksum mismatch: ` 等）。
//
// 生命周期：`ObjectStore` 由调用方拥有（生产路径 = Builder 创建、ReplicaApp 持有），
// 本服务只**借用**，调用方必须保证 store 活过本对象。本服务自身可被多线程调用，
// 但调用方需保证"同一份归档不会被并发重复上传"（归档本身幂等，最后写赢）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

#include "replication/object_store.h"
#include "replication/snapshot_archiver.h"
#include "replication/wal_archive.h"

namespace bustub::replica {

/** 归档服务选项（生产路径由 `ReplicaConfig` 映射；空目录 = 该子系统关闭）。 */
struct ReplicaArchiveOptions {
  /** 本地 SnapshotStore v2 目录（= `ReplicaConfig::snapshot_dir`；空 = 不归档快照）。 */
  std::string snapshot_dir;
  /** 本地 WAL 归档目录（= `ReplicaConfig::archive_dir`；空 = 不归档 WAL）。 */
  std::string wal_archive_dir;
  /**
   * WAL 时间线 sidecar 路径（= `ResolveWalTimelinePath(config)`；空 = 不归档 timeline）。
   *
   * P0-2：`ArchiveWal()` 会严格校验它并随 WAL 段一起上传，manifest 记录
   * `timeline` 的 size/crc/index_range/文件名；PITR `--target-time` 只认这份
   * 归档集合里的 timeline。文件不存在 = 本次归档不含 timeline（不报错）。
   */
  std::string wal_timeline_path;
  /** 远端命名空间前缀（= `ReplicaConfig::archive_prefix`；空 = URI 根）。 */
  std::string archive_prefix;
  /** 快照上传后回读校验（默认 true；排障可关）。 */
  bool verify_remote{true};
};

/** 远端归档清单（`List()` 的结果）。 */
struct ReplicaArchiveInventory {
  /** 完整快照归档，按 index 升序（来自 ARCHIVE_META 提交标记）。 */
  std::vector<replication::SnapshotArchiveInfo> snapshots;
  /** 远端 `wal_archive.manifest` 是否存在（false = 还没有完整 WAL 归档）。 */
  bool wal_manifest_exists{false};
  /** 远端 WAL 归档清单（manifest 不存在时 = 空清单）。 */
  replication::wal_archive::Manifest wal;
};

/**
 * 快照 / WAL 归档服务。
 *
 * 线程模型：本身无后台线程、不加锁；底层 `SnapshotArchiver` / `ObjectStore` 契约允许
 * 并发调用。同一实例同时被多线程 `ArchiveSnapshots()` 时结果幂等（最后成功写赢）。
 */
class ReplicaArchiveService {
 public:
  /**
   * @param options       归档选项（本地目录 + 远端前缀）
   * @param object_store  对象存储（**借用**；nullptr = 服务不可用，所有操作失败）
   */
  ReplicaArchiveService(ReplicaArchiveOptions options, replication::ObjectStore *object_store);

  ReplicaArchiveService(const ReplicaArchiveService &) = delete;
  auto operator=(const ReplicaArchiveService &) -> ReplicaArchiveService & = delete;
  ReplicaArchiveService(ReplicaArchiveService &&) = delete;
  auto operator=(ReplicaArchiveService &&) -> ReplicaArchiveService & = delete;

  ~ReplicaArchiveService() = default;

  auto Options() const -> const ReplicaArchiveOptions & { return options_; }
  /** 对象存储种类（"local" / "unsupported" / "none"；日志/门禁用）。 */
  auto ObjectStoreKind() const -> const char *;
  /** 是否持有 ObjectStore（与"是否配置了本地归档目录"无关）。 */
  auto Enabled() const -> bool { return object_store_ != nullptr; }

  /** 远端一代快照的 key 前缀（如 `node-0/snapshots/snap-5`；不做参数校验）。 */
  auto ArchivedSnapshotPrefix(int index) const -> std::string;
  /** 远端 WAL 命名空间 key 前缀（`<archive_prefix>/wal`；archive_prefix 空 = `wal`）。 */
  auto WalKeyPrefix() const -> std::string;

  /** 快照归档器视图（只读/排障用；恒非空）。 */
  auto Snapshots() -> replication::SnapshotArchiver * { return &archiver_; }
  auto Snapshots() const -> const replication::SnapshotArchiver * { return &archiver_; }

  /**
   * 归档全部本地完整代（幂等）。
   *
   * @param archived 可空；非空时回填**当前远端全部完整快照归档**（按 index 升序），
   *                 便于调用方直接展示/断言（不只是本轮新上传的代）。
   * 本地目录不存在/没有任何完整代 = true + 空归档（"没有新东西"不是错误）。
   * 某代上传失败 = false + error（之前的代可能已上传；重试幂等）。
   */
  auto ArchiveSnapshots(std::vector<replication::SnapshotArchiveInfo> *archived, std::string *error) -> bool;

  /**
   * 归档本地 WAL 归档目录（`wal_archive::CopyTo`：严格校验 + 逐段上传 + timeline
   * 上传 + manifest 最后写）。配置了 `wal_timeline_path` 且文件存在时，timeline
   * 会严格校验后随段一起上传；manifest 记录其 size/crc/index_range/文件名。
   * 未配置 `archive_dir` 或目录为空 = false + error。
   */
  auto ArchiveWal(std::string *error) -> bool;

  /**
   * 立即执行一轮归档：快照（若配置）+ WAL（若配置）。
   * 两者都未配置 = false + error；已配置但无新内容 = true。
   */
  auto ArchiveNow(std::string *error) -> bool;

  /** 远端完整快照归档列表（按 index 升序）。 */
  auto ListSnapshots(std::vector<replication::SnapshotArchiveInfo> *snapshots, std::string *error) const -> bool;

  /**
   * 远端 WAL 归档清单（读 `<wal>/wal_archive.manifest` 并解析，不下载段文件）。
   *
   * @param manifest        必填；失败时保持不变，成功时 = 远端清单。
   * @param manifest_exists 可空；true = 远端存在 manifest，false = 还没有完整 WAL 归档。
   * 没有 manifest 不是错误（返回 true + 空清单 + manifest_exists=false）。
   */
  auto ListWal(replication::wal_archive::Manifest *manifest, bool *manifest_exists, std::string *error) const -> bool;

  /** 快照 + WAL 清单。 */
  auto List(ReplicaArchiveInventory *inventory, std::string *error) const -> bool;

  /**
   * 恢复一代快照到 `dest_dir`（布局 = `<dest_dir>/snap-<index>/{MANIFEST,state.bin}`，
   * 可直接被 `SnapshotStore` 打开；目标已存在时拒绝覆盖）。
   */
  auto FetchSnapshot(int index, const std::string &dest_dir, std::string *error) const -> bool;

  /**
   * 恢复整份 WAL 归档到 `dest_dir`（`dest_dir` 必须不存在或为空；逐段校验 size/CRC/SHA-256，
   * 最后复核 manifest 与 index 连续性）。
   */
  auto FetchWal(const std::string &dest_dir, std::string *error) const -> bool;

 private:
  auto Validate(std::string *error) const -> bool;
  auto NormalizedPrefix(std::string *prefix, std::string *error) const -> bool;

  ReplicaArchiveOptions options_;
  replication::ObjectStore *object_store_{nullptr};
  replication::SnapshotArchiver archiver_;
};

}  // namespace bustub::replica
