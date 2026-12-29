//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_store.h
//
// Identification: src/include/replication/snapshot_store.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
// snapshot_store.h — 快照存储 v2：一代快照 = 一个目录（MANIFEST + state.bin）。
//
// WHY 按代放目录：安装快照 = 写 tmp → fsync → rename，任何时刻磁盘上都有一份完整快照；
//      目录名带 index，恢复天然知道"最新到哪"，不用解析内容。
// INVARIANT: 发布顺序固定 state.bin → MANIFEST → fsync(tmp) → rename → fsync(父目录)；
//            崩溃窗口只能落在"旧代完好"或"新代完好"两侧。
// CONTRACT: 默认保留最近 2 代（`keep_generations_`，可通过 `SetKeepGenerations` 调整），
//           避免正在发快照的 leader / 正在安装的 follower 读到被删代。
// 文档：docs/整合/34_崩溃矩阵与恢复语义.md §4/§8；32_系统SLO与一致性契约.md（SLO-C6）。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>  // NOLINT
#include <string>
#include <vector>

namespace bustub::replication {

/**
 * TEST HOOK: 快照发布阶段的崩溃点标签（生产装配方不设置，默认 nullptr）。
 *
 * kStateWritten / kManifestWritten / kPublished 对应 S-2a/S-2b/S-3：state 已 fsync、
 * MANIFEST 已 fsync、rename 已发布三个窗口。语义映射见 docs/整合/34 §4；只有 POSIX
 * 真崩测试接入 crash_point。
 */
enum class SnapshotStoreTestStage : int {
  kStateWritten = 1,
  kManifestWritten = 2,
  kPublished = 3,
};

/**
 * 一次"选代"的结果：只信任校验通过的完整代（MANIFEST 字段与目录名一致、state.bin
 * 尺寸匹配、CRC32 通过）。
 *
 * `generations_rejected > 0` = 最新若干代损坏、实际回退了更老一代：恢复允许的降级
 * （快照是优化，不是唯一真相），但必须记录（日志 + 诊断），不能静默。
 */
struct SnapshotSelection {
  int last_index{0};                    ///< 选中代的 last_index（= 目录名里的数字）
  int last_term{0};                     ///< 选中代的 last_term
  std::string state_path;               ///< 选中代的 state.bin 路径（交给状态机恢复）
  std::size_t generations_seen{0};      ///< 磁盘上"形态完整"的代数（`Scan()` 结果）
  std::size_t generations_rejected{0};  ///< 从新到旧被 MANIFEST/尺寸/CRC 校验拒绝的代数
  // M1：MANIFEST version=3 的配置代（CONFIG 与 state.bin 同标号同代、CRC 已校验）。
  bool has_config{false};
  std::string config_path;  ///< 选中代的 CONFIG 路径（has_config=false 时为空）
};

/**
 * 快照存储 v2：`<dir>/snap-<last_index>/{MANIFEST,state.bin}`。
 *
 * CONTRACT: `MANIFEST` 是文本：v2 含 version/last_index/last_term/state_bytes/state_crc；
 * v3 另含 config_bytes/config_crc，并附带同代 CONFIG 文件。`state.bin` 是状态机序列化字节。
 * 与 v1 单文件（只存日志前缀）不同，v2 体积由状态决定。
 */
class SnapshotStore {
 public:
  /** 只记目录，不建目录不扫描代；盘上 IO 都发生在 Save/Load 里。 */
  explicit SnapshotStore(std::string dir);

  SnapshotStore(const SnapshotStore &) = delete;
  auto operator=(const SnapshotStore &) -> SnapshotStore & = delete;

  /**
   * 原子地写一代快照；成功后回收更旧的代（默认保留最近 `keep_generations_` 代，
   * 可通过 `SetKeepGenerations` 调整）。
   *
   * INVARIANT: 发布顺序固定 `tmp → state.bin(fsync) → MANIFEST(fsync) → fsync(tmp) →
   * rename → fsync(父目录) → 清理旧代`；崩溃窗口只能落在"旧代完好"/"新代完好"两侧。
   * WHY: 失败时不留下正式代、不清理旧代；同一 index 的旧代先 rename 成 retired（被 Scan
   * 忽略），新代发布成功后才删除——避免"先删旧代再 rename"之间崩溃导致最新一代消失。
   */
  auto Save(int last_index, int last_term, const std::vector<char> &state, std::string *error) -> bool;

  /** 读最新一代快照；没有/损坏都返回 false 并填 error。 */
  auto Load(int *last_index, int *last_term, std::vector<char> *state, std::string *error) -> bool;

  /**
   * M1：带 CONFIG 的原子发布（MANIFEST version=3）。发布顺序与 Save 相同，只是在
   * state.bin 与 MANIFEST 之间多写一个 fsync 过的 CONFIG；旧 Save/SaveFromFile 仍写
   * MANIFEST version=2 的原有字节，静态路径零变化。
   */
  auto SaveWithConfig(int last_index, int last_term, const std::vector<char> &state, const std::vector<char> &config,
                      std::string *error) -> bool;
  auto SaveFromFileWithConfig(int last_index, int last_term, const std::string &state_path,
                              const std::vector<char> &config, std::string *error) -> bool;
  /** 与 Load 相同，但额外返回最新代的 CONFIG（has_config=false 表示旧版无配置代）。 */
  auto LoadWithConfig(int *last_index, int *last_term, std::vector<char> *state, std::vector<char> *config,
                      bool *has_config, std::string *error) -> bool;
  /** 最新一代 CONFIG 的路径/尺寸/CRC（校验过 MANIFEST 与目录名；无 CONFIG 代返回 false）。 */
  auto LatestConfig(std::string *config_path, std::uint64_t *config_bytes, std::uint32_t *config_crc,
                    std::string *error) const -> bool;

  /** 文件快照：把已写好的 state 文件发布成一代，不把整份状态读进内存。 */
  auto SaveFromFile(int last_index, int last_term, const std::string &state_path, std::string *error) -> bool;

  /**
   * 选最新**完整**快照代（docs/整合/34 §8）：从新到旧逐代校验 MANIFEST + 尺寸 + CRC32。
   *
   * WHY 与 `Load` 分开：`Load` 契约是"最新代坏了就报错，绝不悄悄退旧"（生成/发送路径
   * 不允许静默降级）；恢复路径必须能 CRC 错回退上一代，否则一次半截发布就让节点永久
   * 拒绝启动。
   *
   * 校验流式（1 MiB 缓冲），不把整份 state 读进内存；实际装载由调用方完成。
   */
  auto SelectLatestValid(SnapshotSelection *selection, std::string *error) const -> bool;

  /** 最新一代的 state 文件路径/大小；用于发送端按块读。 */
  auto LatestStatePath(int *last_index, int *last_term, std::string *state_path, std::string *error) const -> bool;

  /** 最新一代的 index（0 = 没有快照）。 */
  auto LatestIndex() const -> int;

  /** 磁盘上保留了几代。 */
  auto GenerationCount() const -> std::size_t;

  /** 最新一代占用的字节数（state + manifest）。 */
  auto SizeBytes() const -> std::uint64_t;

  auto Directory() const -> const std::string & { return dir_; }

  /** 测试/调优：保留几代（默认 2；<1 会被夹到 1）。 */
  void SetKeepGenerations(std::size_t keep) { keep_generations_ = keep == 0 ? 1 : keep; }

  /** 扫描目录并删除"损坏或半截"的形态（`snap-N.tmp`、`snap-N.retired-*`、缺 MANIFEST 的目录、
   *  `take-*.bin`、`incoming-*.part`）。返回删掉的个数。 */
  auto CleanupBroken() -> std::size_t;

  /**
   * 测试钩子：让接下来 N 次 Save 直接失败（不改磁盘）。
   * 用来验证"快照写失败时不能回收 WAL / 不能改状态机"。
   */
  void SetFaultInjection(int fail_next_saves) { fail_saves_ = fail_next_saves; }

  /** TEST HOOK: 发布阶段探针（默认 nullptr；生产装配方永不设置）。 */
  void SetTestStageHook(void (*hook)(SnapshotStoreTestStage)) { test_stage_hook_ = hook; }

 private:
  struct Generation {
    int index{0};
    std::string path;
  };

  auto Scan() const -> std::vector<Generation>;
  auto ReadGeneration(const Generation &generation, int *last_index, int *last_term, std::vector<char> *state,
                      std::vector<char> *config, bool *has_config, std::string *error) const -> bool;
  /**
   * 解析一代的 MANIFEST 文本并校验"目录名 == last_index"。
   *
   * ReadGeneration（整份读入 + CRC）与 SelectLatestValid（流式校验）共用本函数，避免
   * 两处解析规则漂移。`expected_index` 是从目录名解析出的下标。
   */
  auto ParseManifest(const Generation &generation, int *last_index, int *last_term, std::uint64_t *state_bytes,
                     std::uint32_t *state_crc, int *manifest_version, std::uint64_t *config_bytes,
                     std::uint32_t *config_crc, std::string *error) const -> bool;
  /** 校验一代的 CONFIG 文件：尺寸 + CRC + 解码/语义校验 + config.index <= 快照下标。 */
  auto ValidateConfigBlob(const Generation &generation, std::uint64_t config_bytes, std::uint32_t config_crc,
                          std::string *error) const -> bool;
  /** 读取并校验 CONFIG 文件；成功时把规范化字节放进 `bytes`（可为 nullptr）。 */
  auto ReadConfigBytes(const Generation &generation, std::uint64_t config_bytes, std::uint32_t config_crc,
                       std::vector<char> *bytes, std::string *error) const -> bool;
  /**
   * 流式校验一代快照（MANIFEST + state.bin 尺寸 + CRC32）。
   *
   * 只读不装载：恢复前判断"这一代能不能信"；true 时填 index/term/state 路径。
   */
  auto ValidateGeneration(const Generation &generation, SnapshotSelection *selection, std::string *error) const -> bool;
  void CleanupOlderThan(const std::vector<Generation> &generations);

  /** TEST HOOK: 调用 `test_stage_hook_`（默认 nullptr = 零行为变化）。 */
  void NotifyTestStage(SnapshotStoreTestStage stage);

  /** 失败清理：半截 tmp/retired 不是正式代，删不掉也不影响正确性。 */
  void DiscardPath(const std::string &path);

  /**
   * 原子发布：把已 fsync 的 tmp 目录 rename 成正式代目录。
   *
   * 目标名已存在时（同一 index 重装/重打）先 rename 成 `<final>.retired-<n>`（Scan 忽略），
   * 再发布新代；发布失败把 retired 放回，成功后才删除。调用方持 `latch_`。
   */
  auto PublishLocked(const std::string &tmp_path, const std::string &final_path, std::string *error) -> bool;

  std::string dir_;
  mutable std::mutex latch_;  // 指标线程会读 SizeBytes/GenerationCount
  std::size_t keep_generations_{2};
  int fail_saves_{0};                                         // 测试钩子：>0 时下一次 Save 直接失败
  int retire_seq_{0};                                         // retired 目录名的进程内序号（避免同名冲突）
  void (*test_stage_hook_)(SnapshotStoreTestStage){nullptr};  // TEST HOOK: S-2/S-3 探针
};

}  // namespace bustub::replication
