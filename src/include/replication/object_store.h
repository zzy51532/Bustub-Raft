//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// object_store.h
//
// Identification: src/include/replication/object_store.h
//
// Phase 6 S1：对象存储 Port。
//
// 定位：快照 / WAL 归档的**旁路**存储抽象；数据面（SnapshotStore / WalLog /
// wire / disk 格式）零改动。当前只有 `LocalObjectStore`（`file://` 本地目录）；
// `s3://` 在本 build 里**明确 unsupported**，绝不伪造就绪。
//
// 契约（与 docs/整合/25_Phase6实施计划.md §3 对齐）：
//   1) 无异常：所有方法 `bool` 返回 + `std::string *error`（可为 nullptr）；
//   2) not-found 可区分：失败串以 `not found: ` 开头，用 `IsObjectNotFound` 判定；
//   3) 存在性不歧义：`Exists` 的 bool 表示"查询调用成功"，`*exists` 仅在成功时有效；
//   4) 幂等：`Put` 同 key 全量覆盖（最后成功写赢）；`Delete` 不存在也算成功；
//   5) 原子发布：`Put/PutFile` 成功后对象完整；失败不留下半个可见对象、不破坏旧对象；
//   6) URI 是唯一权威：scheme 决定 Adapter；bucket/prefix 只从 URI 解析；
//   7) 错误四分类：not-found / unsupported / io / checksum（前缀见下）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace bustub::replication {

/** List 结果的一项。key = 相对 key（'/' 分隔、无前导 '/'）。 */
struct ObjectInfo {
  std::string key;            ///< 相对 key（'/' 分隔，无前导 '/'）
  std::uint64_t size{0};      ///< 字节数
  std::int64_t mtime_ms{0};   ///< Unix epoch 毫秒（不可用 = 0）
};

/** URI 解析结果：scheme 决定 Adapter；bucket 仅 s3 使用。 */
struct ObjectStoreUri {
  std::string scheme;      ///< "file" | "s3"
  std::string bucket;      ///< s3 专用；file 为空
  std::string root;        ///< file = 规范化绝对目录；s3 = ""
  std::string prefix;      ///< 归一化前缀（无首尾 '/'；空 = 无）
  std::string normalized;  ///< 规范化后的完整 URI（日志/证据用）
  auto IsLocal() const -> bool { return scheme == "file"; }
};

/** 上传/下载文件时的完整性信息（与 ARCHIVE_META 的 size/crc 对齐）。 */
struct ObjectFileInfo {
  std::uint64_t bytes{0};
  std::uint32_t crc32{0};
};

/** 失败分类：与 error 文本前缀一一对应，调用方据此决定重试/降级/告警。 */
enum class ObjectStoreError : std::uint8_t {
  kNone = 0,     ///< 无错误（error 为空）
  kNotFound,     ///< 对象不存在（Get/GetFile 专属；Delete/Exists 不把它当错误）
  kUnsupported,  ///< Adapter 在当前 build 不可用（如 s3），不伪造成功
  kIo,           ///< I/O / 参数 / 发布失败（其余错误的兜底分类）
  kChecksum,     ///< 下载后 size/CRC 与期望不一致
};

/** 错误串前缀约定（测试与日志都依赖；不要改字面量）。 */
inline constexpr const char *kObjectNotFoundPrefix = "not found: ";
inline constexpr const char *kObjectUnsupportedPrefix = "unsupported: ";
inline constexpr const char *kObjectIoPrefix = "io error: ";
inline constexpr const char *kObjectChecksumPrefix = "checksum mismatch: ";

/** 是否为"对象不存在"（仅 Get/GetFile 的失败会有这个前缀）。 */
auto IsObjectNotFound(const std::string &error) -> bool;

/** 按前缀把 error 归到四类；空串 = kNone，无前缀的失败按 kIo 兜底。 */
auto ClassifyObjectStoreError(const std::string &error) -> ObjectStoreError;

/**
 * 解析对象存储 URI（**纯字符串、不做 IO**）。
 *
 * 支持：
 *   - `file:///abs/root`（POSIX 三斜杠绝对路径）
 *   - `file:///C:/bustub/store`（Windows 盘符形式，任何平台都可解析）
 *   - `/abs/dir`、`C:/abs/dir`（"目录 URI"便利形式，等价于 `file:///...`）
 *   - `s3://bucket/prefix`（语法可解析；本 build 由 MakeObjectStore 报 unsupported）
 *
 * 拒绝：空串、相对路径、`file://relative`、`file:/abs`、`file://`（空路径）、
 * 路径内重复 `//`、含 `..` 段、query/fragment（`?`/`#`）、反斜杠（URI 形式）、
 * 未知 scheme、Windows 保留字符与控制字符。
 *
 * 失败返回 false + error；error 可为 nullptr。成功时 prefix 归一化（无首尾 '/'）。
 */
auto ParseObjectStoreUri(const std::string &uri, ObjectStoreUri *parsed, std::string *error) -> bool;

/**
 * 校验并归一化对象 key（**纯函数**）。
 *
 * 合法 key 必须同时满足：
 *   1) 非空；只允许可打印 ASCII（拒绝 `< 0x20`、`0x7F`、非 ASCII，保证跨平台可搬运）；
 *   2) 用 '/' 分隔，无前导 '/'、无尾随 '/'；每段非空（拒绝 `a//b`）、不是 `.` / `..`；
 *   3) 单段 ≤ 255 字节，总长 ≤ 1024 字节；
 *   4) 不含 `\` 与 Windows 保留字符 `<>:"|?*`，不含 Windows 设备名（CON/NUL/COM1.. 等）；
 *   5) 不使用内部保留目录名 `.bustub-object-store`。
 *
 * 成功时 `normalized`（可为 nullptr）= 原 key（合法即已归一化）。
 */
auto ValidateObjectKey(const std::string &key, std::string *normalized, std::string *error) -> bool;

/**
 * 校验下载结果的完整性信息（size + crc32 都必须与期望一致）。
 * 不一致返回 false + `checksum mismatch: ...` 错误（可被 ClassifyObjectStoreError 识别）。
 */
auto VerifyObjectFileInfo(const ObjectFileInfo &actual, const ObjectFileInfo &expected, std::string *error) -> bool;

/**
 * 对象存储极简 Port。
 *
 * 线程模型：同一实例可被多线程并发调用；实现内部只用局部状态，无全局锁；
 * 同 key 并发 Put 允许"最后写赢"。Port 本身不管理线程、不缓存、不重试。
 * 生命周期：对象由调用方拥有，析构前须停止所有使用它的线程。
 */
class ObjectStore {
 public:
  virtual ~ObjectStore() = default;
  ObjectStore(const ObjectStore &) = delete;
  auto operator=(const ObjectStore &) -> ObjectStore & = delete;
  ObjectStore(ObjectStore &&) = delete;
  auto operator=(ObjectStore &&) -> ObjectStore & = delete;

  virtual auto Kind() const -> const char * = 0;        ///< "local" / "unsupported"
  virtual auto Uri() const -> const std::string & = 0;  ///< 规范化 URI

  /** 整对象写入（原子覆盖）。data 可为空（size==0 时写空对象）。 */
  virtual auto Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool = 0;

  /** 本地文件流式上传（1 MiB 块；info 非空时回填 size/crc32）。 */
  virtual auto PutFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
                       std::string *error) -> bool = 0;

  /** 整对象读取（大小上限由实现决定；LocalObjectStore = 256 MiB）。 */
  virtual auto Get(const std::string &key, std::string *data, std::string *error) const -> bool = 0;

  /** 流式下载到本地（先写 `<dest>.part` 再原子发布；info 非空时回填 size/crc32）。 */
  virtual auto GetFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info,
                       std::string *error) const -> bool = 0;

  /** bool = 查询调用是否成功；*exists 仅在 true 时有效。 */
  virtual auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool = 0;

  /** 前缀列举（按 key 升序；prefix 空 = 全命名空间；前缀不存在 = 空列表 + true）。 */
  virtual auto List(const std::string &prefix, std::vector<ObjectInfo> *objects, std::string *error) const -> bool = 0;

  /** 删除（幂等：不存在也返回 true）。 */
  virtual auto Delete(const std::string &key, std::string *error) -> bool = 0;

 protected:
  ObjectStore() = default;
};

/** 工厂：按 URI 构造 Adapter；非法/不支持返回 nullptr + error（不抛）。 */
auto MakeObjectStore(const std::string &uri, std::string *error) -> std::unique_ptr<ObjectStore>;

/**
 * 构造"已知但当前 build 不支持"的占位 Adapter（Kind() == "unsupported"）：
 * 构造成功，但所有操作显式失败（`unsupported: ...`）。默认工厂对 s3 直接
 * 返回 nullptr + unsupported；这个类型留给需要"持有占位以显式失败"的调用方/测试。
 */
auto MakeUnsupportedObjectStore(const std::string &uri, const std::string &reason) -> std::unique_ptr<ObjectStore>;

}  // namespace bustub::replication
