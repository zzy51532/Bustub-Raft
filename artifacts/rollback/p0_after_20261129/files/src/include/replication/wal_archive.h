//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_archive.h
//
// Identification: src/include/replication/wal_archive.h
//
// Phase 6：WAL 归档目录的只读读取/校验/搬运模块。
//
// 定位：`WalLog::TruncateBefore` 在回收旧段之前会把整段复制到 `archive_dir`
// （`wal_log.cpp`），归档目录里因此留下 `<dir>/wal-<start_index>.log` 文件。
// 本模块**只读**归档目录，不写 `WalLog`、不改盘上格式：
//   1) 按 `WalLog` 的真实落盘布局严格校验每一段（段头 magic 'WLS1' /
//      version / start_index / base_term / 段头 CRC，记录头/记录边界/记录 CRC），
//      并校验"段与段之间的 index 连续"（下一段 start == 上一段 last + 1）；
//   2) 按 index 区间扫描记录；
//   3) 生成归档 manifest（段清单 + index 范围 + 字节数 + CRC32 + SHA-256 +
//      可选的 WAL 时间线 sidecar 指纹），**原子写**（`file::WriteFileAtomic`：
//      tmp → fsync → rename → fsync 父目录）；
//   4) 通过 `ObjectStore` Port 上传/下载整份归档（旁路对象存储，数据面零改动）。
//
// 归档集合（P0-2 闭环）：`<archive_dir>/wal-*.log` + `wal_timeline.jsonl`（可选）
// + `wal_archive.manifest` 三件套构成一个**可校验集合**：
//   - timeline 文件存在时，manifest 记录其文件名/字节数/CRC32/记录数/index 范围/
//     SHA-256，Verify 会把磁盘上的 timeline 与 manifest 逐字段比对；
//   - 上传顺序固定为 段 → timeline → manifest，**manifest 最后发布**：远端出现
//     manifest 等价于整份集合（含 timeline）已完整上传，半上传不会被当成完整归档；
//   - 下载侧逐文件核对 size/CRC32/SHA-256 并把 timeline 落到本地目录，最后用
//     Verify 复核清单 == 磁盘。
//
// 盘上常量（与 `wal_log.cpp` 的私有常量逐字节一致，本文件不修改它们）：
//   - 段文件：20B 头 = magic4('WLS1', 0x31534C57) + version1(=1) + reserved3(=0)
//             + start_index4 + base_term4 + header_crc4（覆盖前 16B）；
//   - 段内记录：24B 头（magic 'WALR' + version1 + reserved3 + term4 + lsn8 +
//             payload_len4）+ payload + crc4（覆盖 24B 头 + payload）。
//   记录下标是隐式的：段内第 j 条记录的下标 = start_index + j。
//
// 严格性口径：归档段是"已封存"的段（活动段永不归档），因此归档里出现
// 半截记录/半截段/空段/CRC 错都视为归档损坏，直接拒绝——不做 `WalLog`
// 崩溃恢复时那种"截掉尾巴"的修补。
//
// 错误语义：所有 API 返回 bool + `std::string *error`（可为 nullptr），不抛异常；
// 失败串以稳定前缀开头（`bad segment ...` / `record crc mismatch ...` /
// `index discontinuity ...` / `manifest mismatch ...`），便于调用方分类与测试断言。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "common/config.h"
#include "replication/wal_timeline.h"

namespace bustub::replication {

class ObjectStore;

namespace wal_archive {

/** `WalLog` 段头 magic：`'W' 'L' 'S' '1'`（小端 0x31534C57）。 */
inline constexpr std::uint32_t kSegmentMagic = 0x31534C57U;
/** 段头 version（当前唯一合法值）。 */
inline constexpr std::uint8_t kSegmentVersion = 1;
/** 段头字节数（magic4 + version1 + reserved3 + start4 + base_term4 + crc4）。 */
inline constexpr std::size_t kSegmentHeaderBytes = 20;

/** 归档 manifest 格式版本。 */
inline constexpr std::uint32_t kManifestFormat = 1;
/** 归档 manifest 文件名：本地 `<archive_dir>/wal_archive.manifest`，远端 `<prefix>/wal_archive.manifest`。 */
inline constexpr const char *kManifestFileName = "wal_archive.manifest";

/** 段文件的命名前缀/后缀（`WalLog::CreateSegment` 的命名规则）。 */
inline constexpr const char *kSegmentFilePrefix = "wal-";
inline constexpr const char *kSegmentFileSuffix = ".log";

/** 一个归档段（`ListSegments` 的元素；manifest 的 `segment=` 行与之对应）。 */
struct SegmentInfo {
  std::string file;              ///< 文件名（如 `wal-000000001.log`；manifest 中无路径）
  std::string path;              ///< 本地路径（`ListSegments` 填；从 manifest 解析出来的为空）
  int start_index{0};            ///< 段头 start_index（同时必须等于文件名里的数字）
  int last_index{0};             ///< 段内最后一条记录的下标（= start_index + records - 1）
  std::uint32_t base_term{0};    ///< 段头 base_term（当前 WalLog 恒 0）
  std::uint64_t record_count{0}; ///< 段内记录条数（严格解析得到）
  std::uint64_t bytes{0};        ///< 段文件字节数
  std::uint32_t crc32{0};        ///< 整段文件 CRC32（IEEE，与仓库 `Crc32` 同多项式）
  std::string sha256;            ///< 整段文件 SHA-256（64 位小写 hex）
};

/** 一条归档记录（`ScanRecords` 的元素）。 */
struct RecordInfo {
  int index{0};                ///< Raft 日志下标（段头 start_index + 段内偏移）
  int term{0};                 ///< 记录头 term
  lsn_t lsn{INVALID_LSN};      ///< 记录头 lsn
  std::uint32_t payload_size{0};  ///< payload 字节数
  std::uint32_t crc32{0};      ///< 磁盘上存储的记录 CRC（已与重算值比对通过）
  std::uint64_t file_offset{0};  ///< 记录在段文件中的起始偏移（段头之后第一条 = 20）
  std::string file;            ///< 所在段文件名
  std::string payload;         ///< payload 原始字节
};

/**
 * 归档 manifest 中的 WAL 时间线（sidecar）指纹（`timeline=` 行）。
 *
 * P0-2：timeline 与 WAL 段同属一个归档集合；它存在时必须在 manifest 里留下
 * 可校验的指纹，PITR 只认"manifest 描述且校验通过"的 timeline，绝不猜。
 */
struct TimelineInfo {
  std::string file;             ///< 文件名（固定 = `wal_timeline.jsonl`）
  std::uint64_t bytes{0};       ///< 文件字节数（空时间线 = 0）
  std::uint32_t crc32{0};       ///< 整文件 CRC32（IEEE）
  std::uint64_t records{0};     ///< 有效记录条数
  int first_index{0};           ///< 第一条记录 index（空时间线 = 0）
  int last_index{0};            ///< 最后一条记录 index（空时间线 = 0）
  std::string sha256;           ///< 整文件 SHA-256（64 位小写 hex）
};

/** 归档 manifest：段清单 + 连续 index 范围 + 总字节数 + 可选 timeline 指纹。 */
struct Manifest {
  std::uint32_t format{kManifestFormat};  ///< = kManifestFormat
  int first_index{0};                     ///< 第一段 start_index（空归档 = 0）
  int last_index{0};                      ///< 最后一段 last_index（空归档 = 0）
  std::uint64_t total_bytes{0};           ///< 所有段文件字节数之和
  std::vector<SegmentInfo> segments;      ///< 按 start_index 严格递增、index 连续的段
  /**
   * 归档集合是否包含 WAL 时间线。
   *
   * 兼容口径：旧版本（P0-2 之前）写出的 manifest 没有 `timeline=` 行，解析后
   * `has_timeline=false`，仍然可用（只是 PITR `--target-time` 会明确报错退出 3，
   * 不会退化成"按 index 猜时间"）。
   */
  bool has_timeline{false};
  TimelineInfo timeline;  ///< has_timeline=true 时有效
};

/**
 * 计算 SHA-256（manifest 用；纯实现、无外部依赖）。
 * 返回 64 位小写 hex；`data == nullptr && size == 0` 等价于空输入。
 */
auto Sha256Hex(const void *data, std::size_t size) -> std::string;

/**
 * 扫描并**严格校验**归档目录里的全部 `wal-*.log` 段，按 start_index 升序返回。
 *
 * 校验项：段头 magic/version/reserved/段头 CRC、文件名与 start_index 一致、
 * 段内每条记录的头/边界/CRC、段之间 index 连续、段非空。
 * 空目录（或目录不存在）返回 true + 空列表；失败返回 false + error。
 * 不会修补任何文件（归档是只读的）。
 */
auto ListSegments(const std::string &archive_dir, std::vector<SegmentInfo> *segments, std::string *error) -> bool;

/**
 * 完整校验归档目录，并输出由磁盘内容重新计算出的 manifest。
 *
 * 若目录里存在 `wal_archive.manifest`，会把磁盘内容与 manifest 逐字段比对
 * （段名/index 范围/记录数/字节数/CRC32/SHA-256），不一致视为
 * "manifest 过期或被篡改"并返回 false。目录为空且没有 manifest 时返回
 * true + 空 manifest（空归档是合法的"没有可恢复内容"状态）。
 */
auto Verify(const std::string &archive_dir, Manifest *manifest, std::string *error) -> bool;

/**
 * 解析 manifest 文本（`wal_archive.manifest` 的反序列化；与内部 FormatManifest 对称）。
 *
 * 用途：**只读远端清单**的调用方（如 ReplicaArchiveService::ListWal 从对象存储 `Get`
 * 到 manifest 文本后解析）不需要先下载整份归档。本函数只校验清单文本的格式/字段，
 * 不校验段文件本身；完整性校验仍走 `Verify` / `FetchFrom`。
 *
 * 失败返回 false + error（`manifest` 保持不变）；支持空归档 manifest（0 段）。
 */
auto ParseManifest(const std::string &text, Manifest *manifest, std::string *error) -> bool;

/**
 * 按 index 区间读取记录（闭区间 [min_index, max_index]，1-based）。
 *
 * 要求整个区间都被归档连续覆盖：`min_index >= 1`、`min_index <= max_index`、
 * 且 `[min_index, max_index]` 落在归档的 `[first_index, last_index]` 内，
 * 否则返回 false（PITR 由此拒绝"跳着恢复"/目标越界）。返回记录按 index 升序。
 */
auto ScanRecords(const std::string &archive_dir, int min_index, int max_index, std::vector<RecordInfo> *records,
                 std::string *error) -> bool;

/**
 * 把归档目录上传到对象存储（PITR 的上传侧）。
 *
 * 步骤固定：严格校验本地归档 → 在本地 `<archive_dir>/wal_archive.manifest`
 * **原子写** manifest（刷新过期清单）→ 逐段 `PutFile(<prefix>/<file>)`（校验
 * 上传字节数/CRC32 与本地一致）→（若归档含 timeline）`PutFile(<prefix>/wal_timeline.jsonl)`
 * → 最后 `Put(<prefix>/wal_archive.manifest)`。
 * manifest 最后写，使"远端出现 manifest"等价于"整份归档（段 + timeline）已上传"。
 * 同 key 重复上传幂等（覆盖写）。
 *
 * `prefix` 为空 = 对象键就是 `wal-<start>.log` / `wal_archive.manifest`；
 * 非空时必须是合法对象 key（无首尾 '/'、无 `..` 等，见 `ValidateObjectKey`）。
 * 空归档没有可归档的内容，返回 false。
 *
 * 本重载不追加 timeline：只使用 `archive_dir` 里已经存在的 `wal_timeline.jsonl`
 * （例如上一次带 timeline 的 CopyTo 留下的副本）。`ArchiveWal` 生产路径应使用
 * 下面的重载，把节点 WAL 目录里的 timeline 一起带进归档集合。
 */
auto CopyTo(const std::string &archive_dir, ObjectStore *store, const std::string &prefix, std::string *error) -> bool;

/**
 * 同 `CopyTo`，但在上传前把 `timeline_source_path`（节点的
 * `<data_dir>/wal_timeline.jsonl`）严格校验并原子复制进归档目录，使 manifest
 * 记录 timeline 指纹并与 WAL 段一起上传。
 *
 * - `timeline_source_path` 为空或文件不存在 = 本次归档没有 timeline（不报错；
 *   PITR `--target-time` 随后会明确报"缺 timeline"而不是猜）；
 * - 文件存在但内容不是合法时间线（坏行/重复 index/ts 回退）= false + error，
 *   **任何对象都不会上传**（manifest 不会发布，半上传不成立）；
 * - 顺序：段 → timeline → manifest（manifest 最后发布）。
 */
auto CopyTo(const std::string &archive_dir, const std::string &timeline_source_path, ObjectStore *store,
            const std::string &prefix, std::string *error) -> bool;

/**
 * 从对象存储下载整份归档到本地目录（PITR 的下载侧）。
 *
 * 只认远端 manifest（`<prefix>/wal_archive.manifest`）：先读 manifest，再逐段
 * `GetFile` 到 `local_dir/<file>`，核对 size/CRC32/SHA-256；manifest 记录了
 * timeline 指纹时再 `GetFile` 时间线并用同一口径核对，落到
 * `local_dir/wal_timeline.jsonl`（缺对象/内容不一致 = 以 `... timeline ...`
 * 开头的稳定错误）；全部通过后把 manifest 原子写到
 * `local_dir/wal_archive.manifest`，最后再 `Verify(local_dir, ...)` 复核
 * 格式、index 连续性与 timeline 指纹。`local_dir` 必须不存在或为空目录
 * （避免与旧归档混合）。
 *
 * 失败可能留下已下载的部分段文件（每个文件本身是原子发布的）；调用方应删除
 * 输出目录后重试。manifest 不存在/损坏返回 false。
 */
auto FetchFrom(ObjectStore *store, const std::string &prefix, const std::string &local_dir, std::string *error) -> bool;

}  // namespace wal_archive

}  // namespace bustub::replication
