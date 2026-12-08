//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_recovery.cpp
//
// Identification: src/replication/raft_recovery.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S4（49b §3.6）：RaftNode 的持久化 / 启动恢复 / WAL GC（从 raft_node.cpp 拆出）。
// 9 个成员函数定义（PersistTermVoteLocked / PersistHardStateLocked / LoadHardState /
// CompactWal / WalFsyncCount / RecoverFromWal / RecoveryDiag / FailRecovery / FinishRecovery）
// 逐字搬自拆分前 raft_node.cpp 第 319-629 行；只改文件位置，不改函数体 / 锁序 / 调用点。
// 启动期单线程恢复序列（RecoverFromWal）与落盘原语（latch_ 内 fsync 的 Persist*）同文件可见。
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>  // NOLINT
#include <string>
#include <system_error>
#include <vector>

#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

namespace bustub::replication {

auto RaftNode::PersistTermVoteLocked(int term, int voted_for) -> bool {
  // 方向一 C5（I4/I5）：term/vote 变更的**落盘半边**——只写磁盘，不改内存 RaftState。
  // 调用方必须先拿到 true 才允许把内存切到新任期 / 发出 granted 或成功 ACK（外部效果）。
  // 这样落盘失败时内存与磁盘保持一致（不产生"内存 term 已抬高、磁盘还是旧 term"的撕裂）。
  if (deps_.hard_state == nullptr) {
    return true;  // 无持久化后端 = 纯内存语义（单测 / 嵌入式），退化为不落盘
  }
  // 软故障注入（仅测试；默认 nullptr）：模拟 HST1 写入失败（磁盘满/只读/坏块）。
  if (deps_.test_hooks.hard_state_save_fail != nullptr && deps_.test_hooks.hard_state_save_fail(term, voted_for)) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "persist_fail",
                  {{"op", "hard_state"}, {"term", std::to_string(term)}, {"reason", "injected"}});
    return false;
  }
  if (!deps_.hard_state->Save(term, voted_for, nullptr)) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "persist_fail", {{"op", "hard_state"}, {"term", std::to_string(term)}});
    return false;
  }
  return true;
}

auto RaftNode::PersistHardStateLocked() -> bool {
  if (deps_.hard_state == nullptr) {
    return true;
  }
  // 同一临界区内一次取 (currentTerm, votedFor) 的只读快照：分两次读 getter 可能被
  // 并发推进打断，落盘出"新 term 配旧票"的撕裂组合（RaftState::SnapshotHardState 就是为此设计）。
  const auto snapshot = raft_state_.SnapshotHardState();
  return PersistTermVoteLocked(snapshot.current_term, snapshot.voted_for);
}

auto RaftNode::LoadHardState(std::string *error) -> bool {
  if (deps_.hard_state == nullptr) {
    return true;
  }
  if (!deps_.hard_state->Load(error)) {
    return false;
  }
  std::scoped_lock lock(latch_);
  raft_state_.SetCurrentTerm(deps_.hard_state->Term());
  raft_state_.SetVotedFor(deps_.hard_state->VotedFor());
  return true;
}

auto RaftNode::CompactWal(int upto_index) -> bool {
  if (deps_.wal_writer == nullptr) {
    return true;
  }
  std::string error;
  if (!deps_.wal_writer->TruncateStorage(upto_index, &error)) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "wal_gc_fail", {{"index", std::to_string(upto_index)}, {"error", error}});
    return false;
  }
  if (upto_index > wal_base_index_.load()) {
    wal_base_index_ = upto_index;
  }
  wal_compactions_total_.Inc();
  Logger::Event(LogLevel::kInfo, "wal_gc",
                {{"base", std::to_string(upto_index)},
                 {"segments", std::to_string(deps_.wal_storage == nullptr ? 0 : deps_.wal_storage->SegmentCount())}});
  return true;
}

auto RaftNode::WalFsyncCount() const -> std::uint64_t {
  return deps_.wal_writer == nullptr ? 0 : deps_.wal_writer->FsyncCount();
}

auto RaftNode::RecoverFromWal(std::string *error) -> bool {
  // 启动恢复（docs/整合/34 §8）：磁盘 → 内存的唯一入口，必须确定性——同一份磁盘状态在任何一次
  // 重启里都装出同一份内存状态。固定顺序：选最新完整快照代 → 状态机 Restore → 从 snapshot+1
  // 扫 WAL 尾部（半记录/CRC 错截断，缺段/空洞 FENCE）→ 校验 index 连续 / term 不回退 → 重放 →
  // commit=last_applied=base → 加载 HST1（term 不回退）→ 启动组提交 writer。
  // WHY 顺序：快照必须先于 WAL（WAL 从 base+1 扫起）；writer 必须最后启动（避免 IO 线程与恢复
  // 并发写同一文件）。任一步失败都 FENCE = 拒绝启动（绝不"带病服务"），原因见 failure_reason。
  recovery_diag_ = RecoveryDiagnostics{};
  recovery_diag_.attempted = true;
  if (deps_.wal_storage == nullptr) {
    // 无持久化后端 = 纯内存语义（单测/嵌入式）；恢复退化为空操作（与旧行为一致）。
    recovery_diag_.succeeded = true;
    return true;
  }

  std::vector<WalEntry> snapshot_entries;
  int base_index = 0;
  int base_term = 0;
  bool state_restored = false;
  const bool has_state_machine = deps_.state_machine_host != nullptr && deps_.state_machine_host->HasStateMachine();

  // ── 步骤 1/2：选最新完整快照（CRC/MANIFEST 校验，损坏回退上一代）+ 状态机 restore ──
  // 优先用 v2（状态机快照）；没有就退回 v1（单文件，内容是日志前缀）。
  if (deps_.snapshot_store != nullptr && has_state_machine && deps_.snapshot_store->LatestIndex() > 0) {
    SnapshotSelection selection;
    std::string select_error;
    if (!deps_.snapshot_store->SelectLatestValid(&selection, &select_error)) {
      // 磁盘上有快照代、但没有一代通过校验：无法确定状态机该回到哪个点 → FENCE。
      return FailRecovery("snapshot_fence: " + select_error, error);
    }
    base_index = selection.last_index;
    base_term = selection.last_term;
    recovery_diag_.snapshot_used = true;
    recovery_diag_.snapshot_index = base_index;
    recovery_diag_.snapshot_term = base_term;
    recovery_diag_.snapshot_generations_seen = selection.generations_seen;
    recovery_diag_.snapshot_generations_rejected = selection.generations_rejected;
    recovery_diag_.snapshot_fallback_used = selection.generations_rejected > 0;
    if (recovery_diag_.snapshot_fallback_used) {
      // 回退是合法降级，但必须记录：最新代 CRC/MANIFEST 坏了（半截发布、磁盘位翻转…）。
      Logger::Event(LogLevel::kWarn, "snapshot_recovery_fallback",
                    {{"index", std::to_string(base_index)},
                     {"term", std::to_string(base_term)},
                     {"rejected", std::to_string(selection.generations_rejected)}});
    }
    const std::string &state_path = selection.state_path;
    std::uint64_t state_size = 0;
    if (deps_.state_machine_host->RestoreFromFile(state_path)) {
      std::error_code fs_error;
      state_size = static_cast<std::uint64_t>(std::filesystem::file_size(state_path, fs_error));
    } else {
      // 状态机不支持流式恢复（或流式失败）：整份读入，走 Restore(data,size) 兼容路径。
      std::ifstream fallback(state_path, std::ios::binary | std::ios::ate);
      if (!fallback) {
        return FailRecovery("snapshot_restore_fence: cannot open snapshot state file", error);
      }
      state_size = static_cast<std::uint64_t>(fallback.tellg());
      fallback.seekg(0);
      std::vector<char> state(static_cast<std::size_t>(state_size));
      if (state_size != 0 && !fallback.read(state.data(), static_cast<std::streamsize>(state_size))) {
        return FailRecovery("snapshot_restore_fence: cannot read snapshot state file", error);
      }
      if (!deps_.state_machine_host->Restore(state.data(), state.size())) {
        return FailRecovery("snapshot_restore_fence: state machine rejected snapshot payload (index=" +
                                std::to_string(base_index) + ")",
                            error);
      }
    }
    if (deps_.snapshot_service != nullptr) {
      deps_.snapshot_service->SetPosition(base_index, state_size);
    }
    state_restored = true;
  } else if (deps_.snapshot_file != nullptr && deps_.snapshot_file->Exists()) {
    std::string v1_error;
    if (!deps_.snapshot_file->Read(&base_index, &base_term, &snapshot_entries, &v1_error)) {
      return FailRecovery("snapshot_fence: " + v1_error, error);
    }
    if (static_cast<int>(snapshot_entries.size()) != base_index) {
      return FailRecovery("snapshot_fence: snapshot entry count does not match last_index", error);
    }
    // v1 快照存的是日志前缀：挂状态机时用前缀重放一遍，把状态"补"出来。
    if (has_state_machine) {
      deps_.state_machine_host->Reset();
      for (const auto &entry : snapshot_entries) {
        deps_.state_machine_host->Apply(entry);
      }
      state_restored = true;
      if (deps_.snapshot_service != nullptr) {
        deps_.snapshot_service->SetPosition(base_index, 0);
      }
    }
  }

  // ── 步骤 3：从 snapshot+1 扫 WAL 尾部 ──
  std::vector<WalEntry> tail;
  // 分段 WAL 靠 base_index 跳过"已经进快照"的旧段；单文件实现忽略这一步。
  // 快照比日志的回收点还旧 = 中段日志已经没了，装出来的状态一定是错的 → FENCE。
  if (base_index < deps_.wal_storage->BaseIndex()) {
    return FailRecovery(
        "snapshot_fence: snapshot is older than the compacted wal (snapshot=" + std::to_string(base_index) +
            ", wal=" + std::to_string(deps_.wal_storage->BaseIndex()) + ")",
        error);
  }
  deps_.wal_storage->SetBaseIndex(base_index);
  // 方向一 C3/C4（doc34 I-4/I-5 恢复语义）：安装快照的 publish 与 install_base（WAL reset）
  // 之间崩溃、或 WAL reset 中途崩溃时，磁盘上会出现"快照 base=N、WAL 物理位置还停在 ≤N"的窗口。
  // 判据用 WalStorage 的 NextAppendIndex()：`<= base` 表示下一条记录会被写到 base 之前，
  // 这些物理记录全部已被快照覆盖（下一条的前一条 <= base），丢弃是安全的；继续用则后续
  // Recover 会把新记录当成"已被快照覆盖"而静默跳过（丢已提交数据）。因此重置 WAL 到 base，
  // 让"物理位置 == 逻辑 base + 1"重新成立；重置失败则拒绝启动（fail-fast 优于错恢复）。
  //
  // `storage_tracks_base` 只对"物理位置与逻辑 base 强一致"的分段实现（WalLog）成立：
  // 单文件 WalFile 的 SetBaseIndex 是 no-op（BaseIndex 恒 0），它没有物理 rebase 语义，
  // 因此沿用旧行为（跳过修复），不因为基类默认 NextAppendIndex 触发拒绝启动。
  const bool storage_tracks_base = deps_.wal_storage->BaseIndex() == base_index;
  if (storage_tracks_base && deps_.wal_storage->NextAppendIndex() <= base_index) {
    std::string rebase_error;
    if (!deps_.wal_storage->Reset(&rebase_error)) {
      return FailRecovery("wal_fence: cannot rebase wal to snapshot base: " + rebase_error, error);
    }
    if (deps_.wal_storage->NextAppendIndex() != base_index + 1) {
      return FailRecovery(
          "wal_fence: wal reset did not converge to snapshot base (snapshot=" + std::to_string(base_index) +
              ", next=" + std::to_string(deps_.wal_storage->NextAppendIndex()) + ")",
          error);
    }
    Logger::Event(
        LogLevel::kWarn, "wal_rebase_on_recovery",
        {{"base", std::to_string(base_index)}, {"next", std::to_string(deps_.wal_storage->NextAppendIndex())}});
  }
  std::string wal_error;
  if (!deps_.wal_storage->Recover(&tail, &wal_error)) {
    // 分段 WAL 的缺段/空洞/中段损坏都在这里被拒绝（fail-fast，不静默跳过）。
    if (auto *wal_log = dynamic_cast<WalLog *>(deps_.wal_storage); wal_log != nullptr) {
      const auto wal_diag = wal_log->LastRecoveryDiagnostics();
      recovery_diag_.wal_truncated_bytes = wal_diag.truncated_bytes;
      recovery_diag_.wal_contiguous = wal_diag.contiguous;
    }
    return FailRecovery("wal_fence: " + wal_error, error);
  }
  if (auto *wal_log = dynamic_cast<WalLog *>(deps_.wal_storage); wal_log != nullptr) {
    const auto wal_diag = wal_log->LastRecoveryDiagnostics();
    recovery_diag_.wal_truncated_bytes = wal_diag.truncated_bytes;
    recovery_diag_.wal_contiguous = wal_diag.contiguous;
  }
  recovery_diag_.wal_base_index = base_index;
  recovery_diag_.wal_records_recovered = tail.size();

  // ── 步骤 4：index 连续（WAL 层已校验）/ term 不回退 / 无空洞 ──
  // 尾部 term 必须单调不减，且第一条尾部的 term 不得小于快照 base_term：这是 Raft 日志的
  // 基本事实（后追加的条目 term 只会更大）。term 回退 = 日志被回滚/覆盖过的痕迹，
  // 继续恢复可能得到"一个任期两个 leader"的错状态 → FENCE。
  int last_log_term = base_term;
  for (std::size_t i = 0; i < tail.size(); i++) {
    if (tail[i].term < last_log_term) {
      recovery_diag_.terms_monotonic = false;
      return FailRecovery(
          "term_fence: wal term regression at index " + std::to_string(base_index + 1 + static_cast<int>(i)) +
              " (term=" + std::to_string(tail[i].term) + " < previous=" + std::to_string(last_log_term) + ")",
          error);
    }
    last_log_term = tail[i].term;
  }
  recovery_diag_.last_log_term = last_log_term;

  // ── 步骤 5/6：重放 + 设置 commit/applied ──
  {
    std::scoped_lock lock(latch_);
    // 恢复 = 快照前缀 + WAL 尾部；内存里仍然只保留尾部。
    log_.ResetToBase(base_index, base_term);
    log_.Append(tail);
    persisted_index_ = base_index + static_cast<int>(tail.size());
    // 快照覆盖的部分是已提交的；尾部提交点由 leader 后续的 AppendEntries 告知。
    commit_index_ = base_index;
    // 尾部还没提交，所以状态机只到 base_index 为止。
    last_applied_ = base_index;
    recovery_diag_.commit_index = commit_index_;
    recovery_diag_.last_applied = last_applied_;
  }
  (void)state_restored;
  wal_base_index_ = base_index;

  // ── 步骤 7：加载 HST1（hard state），并校验 term 不回退 ──
  if (deps_.hard_state != nullptr) {
    std::string hard_state_error;
    if (!deps_.hard_state->Load(&hard_state_error)) {
      return FailRecovery("hard_state_fence: " + hard_state_error, error);
    }
    const int hard_state_term = deps_.hard_state->Term();
    recovery_diag_.hard_state_loaded = true;
    recovery_diag_.hard_state_term = hard_state_term;
    // HST1 是 term/vote 的唯一持久真相：它必须 ≥ 日志里出现过的最大 term
    // （快照 base_term 与 WAL 尾部 term 的较大者）。小于 = term 回退（磁盘上 hard state
    // 比日志还旧），同一个 term 可能被投两票 → FENCE。
    if (hard_state_term < last_log_term) {
      recovery_diag_.terms_monotonic = false;
      return FailRecovery("term_fence: hard state term " + std::to_string(hard_state_term) + " < log term " +
                              std::to_string(last_log_term) + " (hard state rolled back)",
                          error);
    }
    std::scoped_lock lock(latch_);
    raft_state_.SetCurrentTerm(hard_state_term);
    raft_state_.SetVotedFor(deps_.hard_state->VotedFor());
  }

  // ── 步骤 8：启动组提交 writer（恢复完成后再启动，避免 writer 与恢复并发访问同一文件）──
  if (deps_.wal_writer != nullptr) {
    std::string writer_error;
    if (!deps_.wal_writer->Start(&writer_error)) {
      return FailRecovery("wal_writer_fence: " + writer_error, error);
    }
  }
  FinishRecovery();
  return true;
}

auto RaftNode::RecoveryDiag() -> RecoveryDiagnostics {
  std::scoped_lock lock(latch_);
  return recovery_diag_;
}

auto RaftNode::FailRecovery(const std::string &reason, std::string *error) -> bool {
  recovery_diag_.succeeded = false;
  recovery_diag_.failure_reason = reason;
  if (error != nullptr) {
    *error = reason;
  }
  Logger::Event(LogLevel::kError, "recovery_fence", {{"reason", reason}});
  return false;
}

void RaftNode::FinishRecovery() {
  recovery_diag_.succeeded = true;
  recovery_diag_.failure_reason.clear();
  Logger::Event(LogLevel::kInfo, "recovered",
                {{"snapshot", std::to_string(recovery_diag_.snapshot_index)},
                 {"base", std::to_string(recovery_diag_.wal_base_index)},
                 {"tail", std::to_string(recovery_diag_.wal_records_recovered)},
                 {"truncated_bytes", std::to_string(recovery_diag_.wal_truncated_bytes)},
                 {"last_term", std::to_string(recovery_diag_.last_log_term)}});
}

}  // namespace bustub::replication
