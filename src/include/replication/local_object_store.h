//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// local_object_store.h
//
// Identification: src/include/replication/local_object_store.h
//
// Phase 6 S1：`ObjectStore` 的本地文件系统 Adapter。
//
// 布局（`<root>` = `file:///abs/root` 的 root）：
//
//   <root>/<key>                                   # 对象：key 即相对路径
//   <root>/.bustub-object-store/tmp/<pid>-<seq>.tmp # 临时发布区（同文件系统 → rename 原子）
//
// 安全与原子性：
//   - key 先过 ValidateObjectKey（拒绝绝对路径 / `..` / 反斜杠 / 控制字符 / Windows 设备名）；
//   - 组装后的父目录做 weakly_canonical，必须仍在 canonical(root) 内；路径上任一级已存在且是
//     符号链接时直接拒绝（不跟随）；
//   - 写对象：临时文件 → 写满 + fflush + fsync → 目标父目录建好 → rename（Windows 用
//     MoveFileExW(REPLACE_EXISTING|WRITE_THROUGH)，失败重试 3×10ms）→ fsync 父目录；
//     任一步失败只清理临时文件，**旧对象保持完整**；
//   - `PutFile/GetFile` 1 MiB 块流式，并回填/校验 size + CRC32（与仓库 Crc32 同多项式）；
//   - `List` 只返回 regular file（符号链接跳过），key 升序，过滤内部临时目录。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "replication/object_store.h"

namespace bustub::replication {

/**
 * 本地目录对象存储。root 必须是绝对目录（由 ParseObjectStoreUri / 工厂校验）；
 * 构造只做字符串记录，不创建目录、不做 IO。
 */
class LocalObjectStore final : public ObjectStore {
 public:
  /** Get 的整对象大小上限（防 OOM）；PutFile/GetFile 流式不受此限。 */
  static constexpr std::uint64_t kMaxGetBytes = 256ULL * 1024ULL * 1024ULL;
  /** PutFile/GetFile 的流式块大小。 */
  static constexpr std::size_t kStreamChunkBytes = 1024ULL * 1024ULL;
  /** 内部临时发布目录名（List 不返回；对象 key 不得使用）。 */
  static constexpr const char *kInternalDirectoryName = ".bustub-object-store";

  /** 只记录根目录与 URI，不建目录、不做 IO；URI 为空时用 root 补。 */
  LocalObjectStore(std::string root, std::string normalized_uri);

  auto Kind() const -> const char * override { return "local"; }
  auto Uri() const -> const std::string & override { return uri_; }

  /** 根目录（测试/排障用；与构造参数一致）。 */
  auto Root() const -> const std::string & { return root_; }

  auto Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool override;
  auto PutFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
               std::string *error) -> bool override;
  auto Get(const std::string &key, std::string *data, std::string *error) const -> bool override;
  auto GetFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
               std::string *error) const -> bool override;
  auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool override;
  auto List(const std::string &prefix, std::vector<ObjectInfo> *objects, std::string *error) const -> bool override;
  auto Delete(const std::string &key, std::string *error) -> bool override;

  /**
   * 下载并校验：`GetFile` + `VerifyObjectFileInfo`。CRC/size 不一致 = false +
   * `checksum mismatch: ...`（下载失败时保留原错误；失败不删除目标文件）。
   */
  auto GetFileVerified(const std::string &key, const std::string &local_path, const ObjectFileInfo &expected,
                       ObjectFileInfo *info, std::string *error) const -> bool;

 private:
  /** key → 绝对目标路径（含越界/符号链接防护）；失败返回空串 + error。 */
  auto ResolvePath(const std::string &key, const char *operation, std::string *error) const -> std::string;
  /** key → 已存在的 regular file 路径；不存在 = not-found 错误。 */
  auto ResolveExistingFile(const std::string &key, const char *operation, std::string *error) const -> std::string;
  /** 在内部临时目录分配一个唯一 staging 路径（不创建文件）。 */
  auto AllocateStagingPath(const char *operation, const std::string &key, std::string *error) const -> std::string;
  /** 建好目标父目录；父目录路径任一级是符号链接时拒绝。 */
  auto EnsureParentDirectory(const std::string &target, const char *operation, const std::string &key,
                             std::string *error) const -> bool;
  /** 原子发布：staging → target（POSIX rename / Windows MoveFileExW + 重试）。 */
  auto Publish(const std::string &staging, const std::string &target, const char *operation, const std::string &key,
               std::string *error) const -> bool;

  std::string root_;
  std::string uri_;
};

}  // namespace bustub::replication
