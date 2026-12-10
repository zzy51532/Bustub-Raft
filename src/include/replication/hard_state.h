//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hard_state.h
//
// Identification: src/include/replication/hard_state.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace bustub::replication {

/**
 * Raft 的 "hard state"：currentTerm + votedFor（论文 Figure 2 里必须落盘的两样东西）。
 *
 * 为什么必须落盘：如果节点投完票就崩溃、重启后忘了自己投过谁，它可能在**同一个任期**
 * 再投给别人 → 一个任期两个 leader → 日志分叉。所以顺序只能是：
 *   更新内存 → **fsync 到磁盘** → 才允许把 granted=true 发出去。
 *
 * 文件格式（20 字节，小端）：
 *   magic(4='HST1') | version(1) | reserved(3) | term(4) | voted_for(4) | crc32(4)
 *
 * 写入用 "tmp + fsync + rename（+ fsync 目录）" 的原子替换，
 * 避免写到一半掉电留下一个半截的 hard state。
 */
class HardState {
 public:
  /** 只记录文件路径，不读盘；Load() 之前 term 与 voted_for 保持 0 / -1。 */
  explicit HardState(std::string path);

  HardState(const HardState &) = delete;
  auto operator=(const HardState &) -> HardState & = delete;

  /** 读取磁盘上的状态；文件不存在视为全新节点（term=0, voted_for=-1）。 */
  auto Load(std::string *error) -> bool;

  /** 原子写回：tmp → fsync → rename → fsync dir。 */
  auto Save(int term, int voted_for, std::string *error) -> bool;

  auto Term() const -> int { return term_; }
  auto VotedFor() const -> int { return voted_for_; }
  auto Path() const -> const std::string & { return path_; }

 private:
  std::string path_;
  int term_{0};
  int voted_for_{-1};
};

}  // namespace bustub::replication
