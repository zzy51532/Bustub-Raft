//===----------------------------------------------------------------------===//
//                         BusTub — src/include/bustub_replica/replica_archive_service.h
// 定位：快照 / WAL 归档服务——把本地已冻结的写路径（SnapshotStore 世代、已封存 WAL 段）**只读**旁路上传。
// WHY: 归档走旁路（无线程、由调用方显式触发），数据面零改动；慢对象存储不会反压 Raft。
// CONTRACT: 不写 SnapshotStore/WalLog/ReplicaServer、不改 wire/disk 格式；API 返回 bool + `error`，不抛异常。
// 目录：`<p>/snapshots/snap-<index>/{MANIFEST,state.bin,ARCHIVE_META}`、`<p>/wal/wal-<start>.log + wal_timeline.jsonl
//      + wal_archive.manifest`（`<p>` = archive_prefix）。
// INVARIANT: 上传顺序 = 段 → timeline → manifest，**manifest 最后发布**（原子发布点）：远端 manifest 存在 =
// 整份集合完整。 文档：docs/整合/25_Phase6实施计划.md §5.5/§5.6。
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
   * `ArchiveWal()` 会严格校验它并随 WAL 段一起上传，manifest 记录 `timeline` 的
   * size/crc/index_range/文件名。WHY: PITR `--target-time` 只认这份归档集合里的 timeline——
   * 只有 manifest 的指纹能证明 timeline 与被归档 WAL 同源，本地副本无法自证。
   * 文件不存在 = 本次归档不含 timeline（不报错）。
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
 * 快照 / WAL 归档服务（无线程、由调用方触发）。
 *
 * CONTRACT: 本身无后台线程、不加锁；底层 `SnapshotArchiver` / `ObjectStore` 契约允许并发
 * 调用。同一实例同时被多线程 `ArchiveSnapshots()` 时结果幂等（最后成功写赢）。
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
   * 某代上传失败 = false + error（已上传的其它代保留；重试幂等）。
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
