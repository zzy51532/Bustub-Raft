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
class SnapshotStore {
 public:
  explicit SnapshotStore(std::string dir);

  SnapshotStore(const SnapshotStore &) = delete;
  auto operator=(const SnapshotStore &) -> SnapshotStore & = delete;

  /** 原子地写一代快照；成功后回收更旧的代（保留最近 `kKeepGenerations` 代）。 */
  auto Save(int last_index, int last_term, const std::vector<char> &state, std::string *error) -> bool;

  /** 读最新一代快照；没有/损坏都返回 false 并填 error。 */
  auto Load(int *last_index, int *last_term, std::vector<char> *state, std::string *error) -> bool;

  /** 文件快照：把已写好的 state 文件发布成一代，不把整份状态读进内存。 */
  auto SaveFromFile(int last_index, int last_term, const std::string &state_path, std::string *error) -> bool;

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

  /** 扫描目录并删除"损坏或半截"的代（`snap-N.tmp`、缺 MANIFEST 的目录）。返回删掉的个数。 */
  auto CleanupBroken() -> std::size_t;

  /**
   * 测试钩子：让接下来 N 次 Save 直接失败（不改磁盘）。
   * 用来验证"快照写失败时不能回收 WAL / 不能改状态机"。
   */
  void SetFaultInjection(int fail_next_saves) { fail_saves_ = fail_next_saves; }

 private:
  struct Generation {
    int index{0};
    std::string path;
  };

  auto Scan() const -> std::vector<Generation>;
  auto ReadGeneration(const Generation &generation, int *last_index, int *last_term, std::vector<char> *state,
                      std::string *error) const -> bool;
  void CleanupOlderThan(const std::vector<Generation> &generations);

  std::string dir_;
  mutable std::mutex latch_;  // 指标线程会读 SizeBytes/GenerationCount
  std::size_t keep_generations_{2};
  int fail_saves_{0};  // 测试钩子：>0 时下一次 Save 直接失败
};

}  // namespace bustub::replication
