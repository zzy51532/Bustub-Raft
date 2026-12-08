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

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>  // NOLINT
#include <string>
#include <vector>

namespace bustub::replication {

/**
 * 快照存储 v2：一代快照 = 一个目录。
 *
 * ```
 * <dir>/snap-<last_index>/MANIFEST     # 文本：version/last_index/last_term/state_bytes/state_crc
 * <dir>/snap-<last_index>/state.bin    # 状态机序列化后的字节
 * ```
 *
 * 为什么按"代"放目录，而不是一个文件覆盖写：
 *   - 安装快照是"先写临时目录、fsync、再 rename"，任何时刻磁盘上都有一份完整快照；
 *   - 保留最近 2 代：正在发快照的 leader / 正在安装的 follower 不会读到"刚被删掉"的那代；
 *   - 目录名带 index，恢复时天然知道"最新到哪"，不用解析内容。
 *
 * 与 v1（单文件 `SnapshotFile`，内容是日志前缀）的区别：v1 只能存日志前缀，
 * v2 存的是**状态机序列化后的状态**，体积由状态决定、不由日志长度决定。
 */
/**
 * 方向一 C4：快照**发布阶段**的测试探针标签（生产装配方不设置，默认 nullptr）。
 *
 * 语义与 docs/整合/34 §4 的 S 类崩溃点对应：
 *   - `kStateWritten`     ：`snap-N.tmp/state.bin` 已 write+fsync、MANIFEST 尚未写完（S-2a）；
 *   - `kManifestWritten`  ：MANIFEST 已 write+fsync、tmp 目录已 fsync、rename 尚未执行（S-2b）；
 *   - `kPublished`        ：rename 已成功、父目录已 fsync、旧代尚未清理（S-3）。
 *
 * 探针只在 POSIX 真崩测试里被接到 `crash_point::Hit(...)`；生产代码只判断指针非空。
 */
enum class SnapshotStoreTestStage : int {
  kStateWritten = 1,
  kManifestWritten = 2,
  kPublished = 3,
};

/**
 * 方向一 C4（恢复确定性）：一次"选代"的结果。
 *
 * 恢复只信任**校验通过**的完整代：MANIFEST 字段（version/last_index/last_term/
 * state_bytes/state_crc）与目录名一致、state.bin 尺寸匹配、CRC32 校验通过。
 *
 * `generations_rejected > 0` 表示最新若干代损坏、实际回退了更老一代——这是恢复
 * 允许的降级（快照是优化，不是唯一真相），但必须记录（日志 + 诊断）而不是静默。
 */
struct SnapshotSelection {
  int last_index{0};              ///< 选中代的 last_index（= 目录名里的数字）
  int last_term{0};               ///< 选中代的 last_term
  std::string state_path;         ///< 选中代的 state.bin 路径（交给状态机恢复）
  std::size_t generations_seen{0};      ///< 磁盘上"形态完整"的代数（`Scan()` 结果）
  std::size_t generations_rejected{0};  ///< 从新到旧被 MANIFEST/尺寸/CRC 校验拒绝的代数
};

class SnapshotStore {
 public:
  explicit SnapshotStore(std::string dir);

  SnapshotStore(const SnapshotStore &) = delete;
  auto operator=(const SnapshotStore &) -> SnapshotStore & = delete;

  /**
   * 原子地写一代快照；成功后回收更旧的代（保留最近 `kKeepGenerations` 代）。
   *
   * 发布顺序（方向一 C4 冻结，崩溃窗口只能落在"旧代完好"或"新代完好"两侧）：
   *   `tmp 目录 → state.bin(write+fsync) → MANIFEST(write+fsync) → fsync(tmp)`
   *   `→ rename(tmp→final) → fsync(父目录) → 清理旧代`
   * 失败时**不**留下正式代、不清理旧代；同一 index 的旧代先 rename 成 retired（被 Scan 忽略），
   * 新代发布成功后才删除，避免"先删旧代再 rename"之间崩溃导致最新一代消失。
   */
  auto Save(int last_index, int last_term, const std::vector<char> &state, std::string *error) -> bool;

  /** 读最新一代快照；没有/损坏都返回 false 并填 error。 */
  auto Load(int *last_index, int *last_term, std::vector<char> *state, std::string *error) -> bool;

  /** 文件快照：把已写好的 state 文件发布成一代，不把整份状态读进内存。 */
  auto SaveFromFile(int last_index, int last_term, const std::string &state_path, std::string *error) -> bool;

  /**
   * 方向一 C4（恢复确定性，docs/整合/34 §8）：选最新**完整**快照代。
   *
   * 从新到旧逐代校验（`MANIFEST` 字段 + `state.bin` 尺寸 + 流式 CRC32）：
   *   - 最新代校验失败 → **回退上一代**，直到找到完整代；
   *   - 所有代都失败 / 没有代 → 返回 false 并填 error（调用方据此 FENCE，拒绝启动）。
   *
   * 为什么与 `Load` 分开：`Load` 的契约是"最新一代坏了就报错，绝不悄悄退回旧快照"
   * （生成/发送路径不允许静默降级）；恢复路径必须能"CRC 错回退上一代"，否则一次
   * 半截发布就会让整个节点永久拒绝启动。
   *
   * 校验是流式的（1 MiB 缓冲），不把整份 state 读进内存——大库恢复时内存占用不随
   * 快照大小翻倍；选中代的实际装载由调用方（RestoreFromFile 或整份读入）完成。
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

  /** 方向一 C4：发布阶段探针（默认 nullptr；生产装配方永不设置）。 */
  void SetTestStageHook(void (*hook)(SnapshotStoreTestStage)) { test_stage_hook_ = hook; }

 private:
  struct Generation {
    int index{0};
    std::string path;
  };

  auto Scan() const -> std::vector<Generation>;
  auto ReadGeneration(const Generation &generation, int *last_index, int *last_term, std::vector<char> *state,
                      std::string *error) const -> bool;
  /**
   * 方向一 C4：解析一代的 MANIFEST 文本并校验"目录名 == last_index"。
   *
   * ReadGeneration（整份读入 + CRC 校验）与 SelectLatestValid（流式校验）共用本函数，
   * 避免两处解析规则漂移。`expected_index` 是 Scan() 从目录名解析出的下标。
   */
  auto ParseManifest(const Generation &generation, int *last_index, int *last_term, std::uint64_t *state_bytes,
                     std::uint32_t *state_crc, std::string *error) const -> bool;
  /**
   * 方向一 C4：流式校验一代快照（MANIFEST + state.bin 尺寸 + CRC32）。
   *
   * 只读不装载：用于恢复前判断"这一代能不能信"。返回 true 时填 index/term/state 路径。
   */
  auto ValidateGeneration(const Generation &generation, int *last_index, int *last_term, std::string *state_path,
                          std::string *error) const -> bool;
  void CleanupOlderThan(const std::vector<Generation> &generations);

  /** S 类探针调用（默认 nullptr = 零行为变化）。 */
  void NotifyTestStage(SnapshotStoreTestStage stage);

  /** 失败清理：半截 tmp/retired 不是正式代，删不掉也不影响正确性。 */
  void DiscardPath(const std::string &path);

  /**
   * 原子发布：把已 fsync 的 tmp 目录 rename 成正式代目录。
   *
   * 目标名已存在时（同一 index 重装/重打）先 rename 成 `<final>.retired-<n>`（Scan 忽略），
   * 再发布新代；发布失败则把 retired 放回，成功后才删除 retired。调用方持 `latch_`。
   */
  auto PublishLocked(const std::string &tmp_path, const std::string &final_path, std::string *error) -> bool;

  std::string dir_;
  mutable std::mutex latch_;  // 指标线程会读 SizeBytes/GenerationCount
  std::size_t keep_generations_{2};
  int fail_saves_{0};  // 测试钩子：>0 时下一次 Save 直接失败
  int retire_seq_{0};  // retired 目录名的进程内序号（避免同名冲突）
  void (*test_stage_hook_)(SnapshotStoreTestStage){nullptr};  // 方向一 C4：S-2/S-3 探针
};

}  // namespace bustub::replication
