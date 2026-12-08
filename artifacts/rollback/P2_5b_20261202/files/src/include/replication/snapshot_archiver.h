//===----------------------------------------------------------------------===//
// snapshot_archiver.h — 快照归档器：本地 SnapshotStore v2 世代 ⇄ 对象存储。
//
// WHY: 本地已发布的 `snap-<index>/{MANIFEST,state.bin}` 只是本地真相；旁路上传 + 严格
//      回读校验，才能在本地盘全丢时仍取回一致的一代。只读本地 SnapshotStore 目录、只写
//      对象存储：SnapshotStore/WAL/ReplicaServer 公共 API 与磁盘格式零改动。
// INVARIANT: 三个远端对象（state.bin → MANIFEST → ARCHIVE_META）齐全才算完整归档；
//            ARCHIVE_META 是提交标记，半上传只会被 List 忽略、被 Fetch/Verify 报错。
// 文档：docs/整合/28_Phase6完成报告.md §4；32_系统SLO与一致性契约.md（备份/PITR）。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "replication/object_store.h"

namespace bustub::replication {

/** 归档器选项。 */
struct SnapshotArchiverOptions {
  /**
   * 远端 key 的额外前缀（如 `node-0`）；空 = 无前缀。
   * 与固定命名空间拼成 `<key_prefix>/snapshots/snap-<index>/`；含 `..`、绝对路径、
   * 反斜杠、保留字符等非法路径段时所有操作直接失败（io error）。
   */
  std::string key_prefix;
  /**
   * true（默认）：上传成功后回读校验（MANIFEST/ARCHIVE_META 一致性 + state.bin 大小/CRC）；
   * 重复归档先回读校验，一致才幂等跳过，不一致则重传修复。
   * false：重复归档只按 ARCHIVE_META + 对象存在性判断，不额外下载（省带宽、少一层损坏检测）。
   */
  bool verify_remote{true};
};

/** 一代归档的元数据（= ARCHIVE_META 的解析结果；object_bytes 仅 ListArchived 回填）。
 * ARCHIVE_META 是 `key=value` 文本（version/index/term/bytes/state_crc/created_at，顺序固定）。 */
struct SnapshotArchiveInfo {
  int version{0};                   ///< 归档格式版本（当前 = SnapshotArchiver::kArchiveFormatVersion）
  int index{0};                     ///< 快照 index（= 本地目录名 `snap-<index>`）
  int term{0};                      ///< 快照的 last_term
  std::uint64_t state_bytes{0};     ///< state.bin 字节数
  std::uint32_t state_crc{0};       ///< state.bin 的 CRC32（与 SnapshotStore MANIFEST 同多项式）
  std::int64_t created_at_ms{0};    ///< 归档时间（Unix epoch 毫秒，UTC）
  std::uint64_t object_bytes{0};    ///< MANIFEST + state.bin + ARCHIVE_META 字节数（仅 ListArchived 回填）
};

/**
 * 快照归档器。
 *
 * 远端 key 布局：`<prefix>/snapshots/snap-<index>/{MANIFEST,state.bin,ARCHIVE_META}`；
 * `<prefix>` = options.key_prefix（空则整段省略），`snapshots/` 是固定命名空间。
 *
 * CONTRACT: `object_store` 是借用指针（调用方保证其活过归档器），可为 nullptr（此时所有
 * 操作返回 io error，不 crash）。无状态、不加锁，实例可被多线程并发调用（底层 ObjectStore
 * 契约允许并发；同一代并发归档 = 最后成功写赢）。错误分类复用 object_store.h。
 */
class SnapshotArchiver {
 public:
  static constexpr int kArchiveFormatVersion = 1;
  static constexpr const char *kSnapshotsDirectory = "snapshots";
  static constexpr const char *kManifestName = "MANIFEST";
  static constexpr const char *kStateName = "state.bin";
  static constexpr const char *kArchiveMetaName = "ARCHIVE_META";

  /**
   * @param snapshot_store_dir 本地 SnapshotStore 目录（只读；不存在 = 无快照可归档）
   * @param object_store       对象存储（借用；不拥有）
   * @param options            归档选项（key_prefix / verify_remote）
   */
  SnapshotArchiver(std::string snapshot_store_dir, ObjectStore *object_store,
                   SnapshotArchiverOptions options = {});

  SnapshotArchiver(const SnapshotArchiver &) = delete;
  auto operator=(const SnapshotArchiver &) -> SnapshotArchiver & = delete;
  SnapshotArchiver(SnapshotArchiver &&) = delete;
  auto operator=(SnapshotArchiver &&) -> SnapshotArchiver & = delete;

  ~SnapshotArchiver() = default;

  auto SnapshotStoreDirectory() const -> const std::string & { return snapshot_store_dir_; }
  auto Options() const -> const SnapshotArchiverOptions & { return options_; }

  /**
   * 远端一代的 key 前缀：`<key_prefix>/snapshots/snap-<index>`（无尾随 '/'）。
   * 供测试/排障拼接 `... + "/state.bin"`；不校验参数（操作 API 内部一律校验）。
   */
  auto ArchivedGenerationPrefix(int index) const -> std::string;

  /**
   * 归档一代（幂等）。
   *
   * 步骤: 校验本地 `snap-<index>/MANIFEST` 与 `state.bin` 存在且大小自洽 → 远端已有完整
   * 一致归档则按 verify_remote 回读校验后幂等返回（保留原 created_at）→ 撤销旧提交标记
   * （Delete ARCHIVE_META）→ PutFile state.bin（校验 size/CRC）→ Put MANIFEST（原样字节）
   * → Put ARCHIVE_META（提交标记）。失败 false + error（按上表分类）；本地没有该代 = not found。
   */
  auto ArchiveGeneration(int index, std::string *error) -> bool;

  /**
   * 列出全部"完整"归档（MANIFEST + state.bin + ARCHIVE_META 三件齐全、ARCHIVE_META 可解析），
   * 按 index 升序。半截/损坏的归档被忽略（严格校验用 Verify/VerifyAll）。
   */
  auto ListArchived(std::vector<SnapshotArchiveInfo> *generations, std::string *error) const -> bool;

  /**
   * 下载一代归档到 `dest_dir`，恢复为 `<dest_dir>/snap-<index>/{MANIFEST,state.bin}` 布局
   * （disk 格式与 SnapshotStore 完全一致，可直接被 SnapshotStore 打开）。
   *
   * 顺序: 先读 MANIFEST/ARCHIVE_META 并交叉校验（index/term/bytes/state_crc）→ 流式下载
   * state.bin 到 `<dest_dir>/.snapshot-archiver-*.tmp/` 校验大小 + CRC32 → MANIFEST 原样
   * 落盘、fsync 后整目录 rename 发布。目标 `snap-<index>` 已存在时拒绝覆盖（io error）；
   * 失败不留下半代。
   */
  auto FetchGeneration(int index, const std::string &dest_dir, std::string *error) const -> bool;

  /** 严格校验远端正一代：三件齐全、ARCHIVE_META 与 MANIFEST 一致、state.bin 大小/CRC 正确。 */
  auto Verify(int index, std::string *error) const -> bool;

  /** 严格校验 ListArchived 能看到的全部归档；空归档集返回 true。第一个失败即返回，error 含 index。 */
  auto VerifyAll(std::string *error) const -> bool;

 private:
  /** 本地一代快照的只读视图。 */
  struct LocalGeneration {
    int index{0};
    int term{0};
    std::uint64_t state_bytes{0};
    std::uint32_t state_crc{0};
    std::string manifest_path;
    std::string state_path;
  };

  /** SnapshotStore MANIFEST 的解析结果。 */
  struct ManifestFields {
    int version{0};
    int index{0};
    int term{0};
    std::uint64_t state_bytes{0};
    std::uint32_t state_crc{0};
  };

  /** 校验构造参数（store 非空）。 */
  auto ValidateOptions(std::string *error) const -> bool;

  /** 仅本地上传路径需要的校验：`snapshot_store_dir` 不能为空（List/Fetch 不受此限）。 */
  auto ValidateLocalStore(std::string *error) const -> bool;

  /** 归一化并校验 key_prefix（空 = 合法，*prefix 置空）；失败 io error。 */
  auto NormalizedKeyPrefix(std::string *prefix, std::string *error) const -> bool;

  /** 组装并校验一个远端 key；file_name 必须是本代三个固定文件名之一。 */
  auto MakeObjectKey(int index, const std::string &file_name, std::string *key, std::string *error) const -> bool;

  /** 读本地 `snap-<index>/MANIFEST` + 校验 state.bin 存在且大小自洽。 */
  auto ReadLocalGeneration(int index, LocalGeneration *generation, std::string *error) const -> bool;

  /** 整文件读取（小文件）；失败按上下文分类。 */
  auto ReadFileText(const std::string &path, const std::string &context, std::string *text,
                    std::string *error) const -> bool;

  /** 远端是否已有与本地一代完全一致的归档；*matches=false 表示需要（重）上传。 */
  auto RemoteArchiveMatches(const LocalGeneration &local, bool *matches, std::string *error) const -> bool;

  /**
   * 读远端 MANIFEST + ARCHIVE_META 并交叉校验；回填 info 与 MANIFEST 原始字节。
   * 失败：对象不存在 = not found；内容非法 = io/unsupported；两者不一致 = checksum mismatch。
   */
  auto ReadRemoteMetadata(int index, SnapshotArchiveInfo *info, std::string *manifest_bytes,
                          std::string *error) const -> bool;

  /** 下载 state.bin 到 dest_path，并校验大小/CRC 与 info 一致。 */
  auto DownloadStateObject(int index, const SnapshotArchiveInfo &info, const std::string &dest_path,
                           std::string *error) const -> bool;

  /** 严格校验远端正一代（内部临时目录下载 state.bin 后校验并清理）。 */
  auto VerifyRemote(int index, SnapshotArchiveInfo *info, std::string *error) const -> bool;

  static auto ParseSnapshotManifest(const std::string &text, int expected_index, const std::string &context,
                                    ManifestFields *fields, std::string *error) -> bool;
  static auto ParseArchiveMeta(const std::string &text, const std::string &context, SnapshotArchiveInfo *info,
                               std::string *error) -> bool;
  static auto FormatArchiveMeta(const SnapshotArchiveInfo &info) -> std::string;

  std::string snapshot_store_dir_;
  ObjectStore *object_store_{nullptr};
  SnapshotArchiverOptions options_;
};

}  // namespace bustub::replication
