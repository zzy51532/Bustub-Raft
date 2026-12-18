//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_test_hooks.h
//
// Identification: src/include/replication/raft_test_hooks.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P2-1a（49c §2，方案 B1）：RaftNode 的**测试注入面**独立成头。
//
// 只放测试钩子：11 个崩溃点探针 + 可注入单调钟（raw 函数指针 + ctx）。生产默认全
// nullptr，零行为变化；生产代码不 include 任何测试头（C1 门禁）。
//
// CONTRACT: 写路径崩溃点测试钩子（崩溃矩阵 docs/整合/34；仅测试注入；生产默认全 nullptr，零行为变化）。
// WHY: 真崩测试需指令边界打点，生产不能依赖测试头，故注入回调指针。
// 回调一律锁外 / 短临界区调用，不得重入 RaftNode；生产不 include test/support/crash_point.h
// （C1 门禁），默认值必须 nullptr。回调实现与 ctx 都由测试装配方拥有，ctx 必须比 RaftNode
// 活得久（只借用，不析构）。
//
// | 崩溃点 | 回调 | 可见窗口（参数 = 当时逻辑下标） |
// | P-1 | before_wal_append | Propose 已 log_.Append、尚未 wal_writer->Append |
// | P-3 | after_wal_append | WAL write+fsync 完成、persisted_index_ 未更新 |
// | F-1/F-2 | follower_before_wal_write / follower_after_rewind | 已改内存未写 WAL / 截断后未 re-append |
// | F-3 | follower_after_wal_fsync | AppendBatch fsync 完成、reply.success 未发出 |
// | I-7 | on_install_stage | v1 安装：ResetToBase 后 / Write 后 / WAL reset 后（reply 未发） |
// | A-1 | mid_apply_batch | 逐条 apply 之间（参数含批内条数；仅非空时逐条，生产一次 ApplyBatch） |
// | A-2..A-4 | after_apply_before_{last_applied,reply,ack} | 写回前 / reply 前 / return 前 |
// 其余：P-2 在 WalWriter::SetIoTestHook；I-1…I-6 在 SnapshotService::SnapshotContext::test_stage；
// hard_state_save_fail=true 是软故障注入（测 I4/I5 无外部效果）；I-5 的 reset 中途在 WalLog::SetTestResetHook。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <type_traits>

namespace bustub::replication {

/**
 * RaftNode 的测试钩子集合：全部是 raw 函数指针 + ctx，可平凡拷贝（下方 static_assert 门禁）。
 *
 * WHY raw fn+ctx 而不是 std::function：测试注入面必须可平凡拷贝、无堆分配；std::function 会让
 * RaftDeps 不可平凡拷贝，也会把 <functional> 拖进测试钩子的契约。测试装配用 static thunk + this。
 */
struct RaftTestHooks {
  /**
   * 方向一 C5：可注入的**单调时钟**（测试钩子；nullptr = `std::chrono::steady_clock::now()`）。
   *
   * 只用于单调时间语义的判定：lease 有效期/续约、选举 deadline、心跳节流、last_ack 时间窗、
   * CheckQuorum 宽限。**不得**用于墙钟（日志时间戳/指标时间戳仍走 system_clock）。
   *
   * LeaseValid 的安全边界依赖"节点间时钟漂移有界"（docs/整合/32 §5.3）：注入时钟让测试能
   * 不 sleep 地精确验证"漂移/跳变只可能提前结束 lease、绝不可能延长"。
   */
  std::chrono::steady_clock::time_point (*monotonic_now)(void *ctx){nullptr};
  /** monotonic_now 的透传上下文（测试装配方拥有，生命周期必须覆盖 RaftNode）。 */
  void *monotonic_now_ctx{nullptr};

  // ---- 写路径崩溃点探针（C2/C5；字段名/签名与 P2-1a 前 raft_node.h 逐字一致）----
  void (*before_wal_append)(int index){nullptr};
  void (*after_wal_append)(int index){nullptr};
  void (*follower_before_wal_write)(int last_index){nullptr};
  void (*follower_after_rewind)(int last_index){nullptr};
  void (*follower_after_wal_fsync)(int last_index){nullptr};
  void (*on_install_stage)(int stage){nullptr};
  // ---- 方向一 C5：A 类探针（doc34 §6）----
  void (*mid_apply_batch)(int index, int applied_in_batch){nullptr};
  void (*after_apply_before_last_applied)(int target){nullptr};
  void (*after_apply_before_reply)(int index){nullptr};
  void (*after_apply_before_ack)(bool success, int index){nullptr};
  // ---- 方向一 C5：I4/I5 软故障注入（默认 nullptr = 不注入）----
  bool (*hard_state_save_fail)(int term, int voted_for){nullptr};
  // ---- M5：membership 配置条目 / joint→C_new / 自移除边界的崩溃点探针 ----
  // | M-1 | before_config_wal_append | AppendConfigEntryLocked：log_.Append 后、WAL fsync 前 |
  // | M-2 | follower_after_config_fsync | follower 的配置条目 WAL fsync 后、reply 前 |
  // | M-3 | leader_joint_committed_before_c_new | joint 已提交、C_new 尚未追加 |
  // | M-4 | leader_c_new_appended_before_commit | C_new 已 fsync、尚未提交/推进 commit |
  // | M-6 | leader_c_new_committed_before_retire | C_new 已提交且不再包含自己、尚未退位 |
  // M-5 复用 SnapshotTestStage::kInstallConfigPublished（CONFIG 快照发布后、install_base 前）。
  void (*before_config_wal_append)(int index){nullptr};
  void (*follower_after_config_fsync)(int last_index){nullptr};
  void (*leader_joint_committed_before_c_new)(int joint_index){nullptr};
  void (*leader_c_new_appended_before_commit)(int index){nullptr};
  void (*leader_c_new_committed_before_retire)(int index){nullptr};
};

// P2-1a 门禁：测试注入面必须可平凡拷贝（不能偷偷塞 std::function / 智能指针进来）。
static_assert(std::is_trivially_copyable_v<RaftTestHooks>, "RaftTestHooks must stay trivially copyable");

}  // namespace bustub::replication
