//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_node.cpp
//
// Identification: src/replication/raft_node.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <thread>
#include <string>
#include <utility>
#include <vector>

#include "replication/client_messages.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"
#include "replication/wal_log.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

namespace bustub::replication {

namespace {
/**
 * 方向一 C2/C5：调用测试崩溃点钩子（默认 nullptr = 生产零行为变化）。
 *
 * 调用点必须在**锁外 / 短临界区**，且回调实现不得重入 RaftNode（只允许记录或崩溃）；
 * 详见 raft_node.h 的 RaftTestHooks 注释。生产代码不 include test/support/crash_point.h。
 */
template <typename Hook, typename... Args>
inline void InvokeTestHook(Hook hook, Args... args) {
  if (hook != nullptr) {
    hook(args...);
  }
}
}  // namespace

//===----------------------------------------------------------------------===//
// 构造 / 装配
//===----------------------------------------------------------------------===//

/** 默认构造：RaftNode 拥有日志 log_、全部 Raft 状态与唯一 Raft 锁 latch_。 */
RaftNode::RaftNode() : bound_log_(&log_) {}

/** S4b：借用外部日志（S2 单测 / 显式装配）；其余 Raft 状态仍是本类直接成员。 */
RaftNode::RaftNode(LogStore &log, RaftDeps deps) : bound_log_(&log), deps_(deps) {}

auto RaftNode::State() -> RaftState & { return raft_state_; }

auto RaftNode::State() const -> const RaftState & { return raft_state_; }

auto RaftNode::Log() -> LogStore & { return *bound_log_; }

auto RaftNode::Log() const -> const LogStore & { return *bound_log_; }

auto RaftNode::Deps() -> RaftDeps & { return deps_; }

auto RaftNode::Deps() const -> const RaftDeps & { return deps_; }

auto RaftNode::CommitIndex() -> int {
  std::scoped_lock lock(latch_);
  return commit_index_;
}

auto RaftNode::LastApplied() -> int {
  std::scoped_lock lock(latch_);
  return last_applied_;
}

auto RaftNode::NextIndex() const -> const std::vector<int> & { return next_index_; }

auto RaftNode::MatchIndex() const -> const std::vector<int> & { return match_index_; }

auto RaftNode::LastAck() const -> const std::vector<std::chrono::steady_clock::time_point> & {
  return last_ack_;
}

void RaftNode::SetCommitIndex(int index) { commit_index_ = index; }

void RaftNode::SetLastApplied(int index) { last_applied_ = index; }

void RaftNode::SetClusterSize(int size) {
  const auto n = static_cast<std::size_t>(std::max(0, size));
  const auto now = MonotonicNow();
  next_index_.assign(n, Log().LastIndex() + 1);
  match_index_.assign(n, 0);
  last_ack_.assign(n, now);
}

//===----------------------------------------------------------------------===//
// 观测 / 配置 / lease（S5a：方法体自 ReplicaServer 迁入；临界区范围逐字保留）
//===----------------------------------------------------------------------===//

auto RaftNode::QuorumSize(int node_count) -> int {
  // R-INV-15：n 个节点（含自己）的多数派阈值。非正输入按"只有自己"处理，避免除零/负数。
  const int n = node_count <= 0 ? 1 : node_count;
  return n / 2 + 1;
}

auto RaftNode::HasQuorum(int acked_nodes, int node_count) -> bool {
  return acked_nodes >= QuorumSize(node_count);
}

auto RaftNode::QuorumAckedInCurrentTermLocked(int term, int acked_in_term) -> bool {
  if (raft_state_.RoleValue() != Role::LEADER || raft_state_.CurrentTerm() != term) {
    return false;
  }
  return HasQuorum(acked_in_term, static_cast<int>(cluster_ports_.size()));
}

auto RaftNode::LeaseConfigSafeLocked() const -> bool {
  // R-INV-14：lease 的时钟安全边界。RTT 上界取心跳周期：一轮多数派心跳必须在
  // heartbeat_ms_ 内完成，否则 lease 窗口内可能已经产生新 leader。
  // 最大时钟漂移必须参与计算（否则 max_clock_drift_ms_ 是死配置）。
  if (lease_duration_ms_ < 1 || max_clock_drift_ms_ < 0 || heartbeat_ms_ < 1 || election_timeout_ms_ < 1) {
    return false;
  }
  const long long lease_budget =
      static_cast<long long>(lease_duration_ms_) + static_cast<long long>(max_clock_drift_ms_) + heartbeat_ms_;
  return lease_budget < election_timeout_ms_;
}

void RaftNode::RevalidateLeaseLocked() {
  if (lease_read_enabled_ && !LeaseConfigSafeLocked()) {
    lease_read_enabled_ = false;
    InvalidateLeaseLocked();
    Logger::Event(LogLevel::kError, "lease_reject",
                  {{"reason", "unsafe_config"},
                   {"lease_duration_ms", std::to_string(lease_duration_ms_)},
                   {"max_clock_drift_ms", std::to_string(max_clock_drift_ms_)},
                   {"heartbeat_ms", std::to_string(heartbeat_ms_)},
                   {"election_timeout_ms", std::to_string(election_timeout_ms_)}});
  }
}

void RaftNode::InvalidateLeaseLocked() { lease_term_ = -1; }

auto RaftNode::GetRole() -> Role {
  std::scoped_lock lock(latch_);
  return raft_state_.RoleValue();
}

auto RaftNode::LeaderId() -> int {
  std::scoped_lock lock(latch_);
  return raft_state_.LeaderId();
}

auto RaftNode::Term() -> int {
  std::scoped_lock lock(latch_);
  return raft_state_.CurrentTerm();
}

auto RaftNode::LogSize() -> int {
  std::scoped_lock lock(latch_);
  return Log().LastIndex();
}

auto RaftNode::InMemoryLogSize() -> std::size_t {
  std::scoped_lock lock(latch_);
  return Log().Size();
}

auto RaftNode::CurrentTermCommitted() -> bool {
  std::scoped_lock lock(latch_);
  // R-INV-04：该标记只对"本任期的 leader"有意义。降级后即使清理路径有遗漏，
  // getter 也不能把 follower 上的过期 true 暴露给测试/调用方（它被当作读点契约）。
  return raft_state_.RoleValue() == Role::LEADER && current_term_committed_;
}

void RaftNode::SetClusterPorts(std::vector<int> ports) {
  std::scoped_lock lock(latch_);
  cluster_ports_ = std::move(ports);
  const auto now = MonotonicNow();
  last_ack_.assign(cluster_ports_.size(), now);
  next_index_.assign(cluster_ports_.size(), Log().LastIndex() + 1);
  match_index_.assign(cluster_ports_.size(), 0);
  InvalidateLeaseLocked();
  election_deadline_ = now + std::chrono::milliseconds(election_timeout_ms_);
}

void RaftNode::SetHeartbeatMs(int ms) {
  std::scoped_lock lock(latch_);
  heartbeat_ms_ = ms;
  RevalidateLeaseLocked();  // R-INV-14：心跳周期是 lease 安全边界里的 RTT 上界
}

void RaftNode::SetElectionTimeoutMs(int ms) {
  std::scoped_lock lock(latch_);
  election_timeout_ms_ = ms;
  RevalidateLeaseLocked();  // R-INV-14：选举超时变小可能让 lease 边界失效
}

void RaftNode::SetLeaseReadEnabled(bool enabled) {
  std::scoped_lock lock(latch_);
  // R-INV-14：非法 lease 配置必须拒绝开启，而不是先把开关打开再指望调用方自觉。
  // void 签名是 61 API 兼容要求；调用方用 LeaseValid() 判断是否真的生效。
  if (enabled && !LeaseConfigSafeLocked()) {
    lease_read_enabled_ = false;
    InvalidateLeaseLocked();
    Logger::Event(LogLevel::kError, "lease_reject",
                  {{"reason", "unsafe_config"},
                   {"lease_duration_ms", std::to_string(lease_duration_ms_)},
                   {"max_clock_drift_ms", std::to_string(max_clock_drift_ms_)},
                   {"heartbeat_ms", std::to_string(heartbeat_ms_)},
                   {"election_timeout_ms", std::to_string(election_timeout_ms_)}});
    return;
  }
  lease_read_enabled_ = enabled;
  if (!enabled) {
    InvalidateLeaseLocked();
  }
}

void RaftNode::SetLeaseDurationMs(int ms) {
  std::scoped_lock lock(latch_);
  lease_duration_ms_ = std::max(1, ms);
  RevalidateLeaseLocked();
}

void RaftNode::SetMaxClockDriftMs(int ms) {
  std::scoped_lock lock(latch_);
  max_clock_drift_ms_ = std::max(0, ms);
  RevalidateLeaseLocked();
}

auto RaftNode::LeaseValid() -> bool {
  std::scoped_lock lock(latch_);
  // R-INV-14：运行时再校验一次安全边界——即使装配期顺序/运行期改配置让边界失效，
  // lease 也绝不能对外报告"有效"。判定统一收敛到 LeaseValidLocked（含漂移余量）。
  return LeaseValidLocked();
}

auto RaftNode::LeaseValidLocked() const -> bool {
  // R-INV-14 + 方向一 C5：lease 到期判定必须含 max_clock_drift 安全余量。
  //
  // lease_expiry_ 是本节点单调钟口径；对端可能在真实时间 `L + drift` 后才判本 lease 结束。
  // 本节点时钟若偏慢，真实时间会比自己的读数晚 drift；把漂移加在"已用时间"上
  // （now + drift < expiry）等价于提前 drift 到期，保证真实时间内也先于任何新 leader。
  // 单调钟只会向前走（注入时钟同理），因此漂移/跳变只可能缩短 lease、不可能延长。
  if (!lease_read_enabled_ || !LeaseConfigSafeLocked()) {
    return false;
  }
  if (raft_state_.RoleValue() != Role::LEADER || !current_term_committed_) {
    return false;
  }
  if (lease_term_ != raft_state_.CurrentTerm()) {
    return false;
  }
  const auto now = MonotonicNow();
  const auto drift = std::chrono::milliseconds(std::max(0, max_clock_drift_ms_));
  return now + drift < lease_expiry_;
}

auto RaftNode::PeerMatchIndex(int peer) -> int {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(match_index_.size())) {
    return 0;
  }
  return match_index_[static_cast<std::size_t>(peer)];
}

auto RaftNode::PeerNextIndex(int peer) -> int {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(next_index_.size())) {
    return 0;
  }
  return next_index_[static_cast<std::size_t>(peer)];
}

auto RaftNode::PeerLastAckSeconds(int peer) -> double {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(last_ack_.size())) {
    return -1;
  }
  const auto &last_ack = last_ack_[static_cast<std::size_t>(peer)];
  return std::chrono::duration<double>(MonotonicNow() - last_ack).count();
}

//===----------------------------------------------------------------------===//
// 持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复
// （S5b：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 / 错误路径逐字保留，
//   只把状态前缀换成 RaftNode 直接成员、ReplicaServer 成员依赖换成 deps_ 借来的指针）
//===----------------------------------------------------------------------===//

void RaftNode::SetNodeId(int node_id) {
  std::scoped_lock lock(latch_);
  node_id_ = node_id;
}

auto RaftNode::NodeId() -> int {
  std::scoped_lock lock(latch_);
  return node_id_;
}

auto RaftNode::MonotonicNow() const -> std::chrono::steady_clock::time_point {
  // 方向一 C5：lease / 选举 deadline / 心跳节流统一走可注入单调钟（生产 = steady_clock）。
  if (deps_.monotonic_now) {
    return deps_.monotonic_now();
  }
  return std::chrono::steady_clock::now();
}

auto RaftNode::PersistTermVoteLocked(int term, int voted_for) -> bool {
  // 方向一 C5（I4/I5）：term/vote 变更的**落盘半边**——只写磁盘，不改内存 RaftState。
  // 调用方必须先拿到 true 才允许把内存切到新任期 / 发出 granted 或成功 ACK（外部效果）。
  // 这样落盘失败时内存与磁盘保持一致（不产生"内存 term 已抬高、磁盘还是旧 term"的撕裂）。
  if (deps_.hard_state == nullptr) {
    return true;  // 无持久化后端 = 纯内存语义（单测 / 嵌入式），退化为不落盘
  }
  // 软故障注入（仅测试；默认 nullptr）：模拟 HST1 写入失败（磁盘满/只读/坏块）。
  if (deps_.test_hooks.hard_state_save_fail != nullptr &&
      deps_.test_hooks.hard_state_save_fail(term, voted_for)) {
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
  // 方向一 C4（恢复确定性，docs/整合/33 W4、docs/整合/34 §8）：启动恢复是磁盘 → 内存的
  // **唯一**入口，必须确定性——同一份磁盘状态在任何一次重启里都必须装出同一份内存状态。
  // 固定顺序（每步失败都 FENCE = 拒绝启动，绝不"带病服务"）：
  //
  //   步骤 0：WAL/CURRENT 已由装配方打开（`WalLog::Open` 校验段头 CRC + 段链，CURRENT
  //           只提供 base；本函数不重复 Open，只信任已打开的存储）；
  //   步骤 1：选最新**完整**快照代（MANIFEST 字段 + state.bin 尺寸 + CRC32；
  //          最新代校验失败 → 回退上一代；没有任何完整代 → FENCE）；
  //   步骤 2：状态机 Restore（流式优先，失败退回整份读入；状态机拒绝 = FENCE）；
  //   步骤 3：从 snapshot base+1 扫 WAL 尾部（WalLog 负责尾部半记录/CRC 错截断 + 缺段/
  //           空洞校验；截断到前一条并记录 `wal_torn_tail` 事件）；
  //   步骤 4：校验 index 连续 / term 不回退 / 无空洞（任一失败 → FENCE）；
  //   步骤 5：重放：内存日志 = base + 尾部；
  //   步骤 6：设置 commit = last_applied = base（两者都不持久化；尾部不提前 apply）；
  //   步骤 7：加载 HST1（hard state）并校验 term 不回退（HST1 term ≥ 快照/尾部最大 term）；
  //   步骤 8：启动组提交 writer（基础设施，必须在恢复之后，避免与恢复并发访问同一文件）。
  //
  // 失败策略（docs/整合/34 §8）：快照 CRC/MANIFEST 错 → 回退上一代，仍无 → FENCE；
  // WAL 缺段/空洞/中段损坏 → FENCE；WAL 记录 CRC 错（尾部）→ 截断到前一条并记录；
  // term 回退（WAL 尾部或 HST1）→ FENCE。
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
  const bool has_state_machine =
      deps_.state_machine_host != nullptr && deps_.state_machine_host->HasStateMachine();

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
    return FailRecovery("snapshot_fence: snapshot is older than the compacted wal (snapshot=" +
                            std::to_string(base_index) + ", wal=" + std::to_string(deps_.wal_storage->BaseIndex()) + ")",
                        error);
  }
  deps_.wal_storage->SetBaseIndex(base_index);
  // 方向一 C3/C4（doc34 I-4/I-5 恢复语义）：安装快照的 publish 与 install_base（WAL reset）
  // 之间崩溃、或 WAL reset 中途崩溃时，磁盘上会出现"快照 base=N、WAL 物理位置还停在 ≤N"的窗口。
  // 判据用 WalStorage 的 NextAppendIndex()：`<= base` 表示下一条记录会被写到 base 之前，
  // 这些物理记录全部已被快照覆盖（下一条的前一条 <= base），丢弃是安全的；继续用则后续
  // Recover 会把新记录当成"已被快照覆盖"而静默跳过（丢已提交数据）。这里重置 WAL 到 base，
  // 让"物理位置 == 逻辑 base + 1"重新成立；重置失败则拒绝启动（fail-fast 优于错恢复）。
  //
  // `storage_tracks_base` 只对"物理位置与逻辑 base 强一致"的分段实现（WalLog）成立：
  // 单文件 WalFile 的 SetBaseIndex 是 no-op（BaseIndex 恒 0），它本来就没有物理 rebase 语义，
  // 这里保持旧行为（跳过修复），不因为基类默认 NextAppendIndex 触发拒绝启动。
  const bool storage_tracks_base = deps_.wal_storage->BaseIndex() == base_index;
  if (storage_tracks_base && deps_.wal_storage->NextAppendIndex() <= base_index) {
    std::string rebase_error;
    if (!deps_.wal_storage->Reset(&rebase_error)) {
      return FailRecovery("wal_fence: cannot rebase wal to snapshot base: " + rebase_error, error);
    }
    if (deps_.wal_storage->NextAppendIndex() != base_index + 1) {
      return FailRecovery("wal_fence: wal reset did not converge to snapshot base (snapshot=" +
                              std::to_string(base_index) +
                              ", next=" + std::to_string(deps_.wal_storage->NextAppendIndex()) + ")",
                          error);
    }
    Logger::Event(LogLevel::kWarn, "wal_rebase_on_recovery",
                  {{"base", std::to_string(base_index)},
                   {"next", std::to_string(deps_.wal_storage->NextAppendIndex())}});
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
      return FailRecovery("term_fence: wal term regression at index " + std::to_string(base_index + 1 +
                                                                                  static_cast<int>(i)) +
                              " (term=" + std::to_string(tail[i].term) + " < previous=" +
                              std::to_string(last_log_term) + ")",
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
      return FailRecovery("term_fence: hard state term " + std::to_string(hard_state_term) +
                              " < log term " + std::to_string(last_log_term) + " (hard state rolled back)",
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


auto RaftNode::ApplyCommitted() -> bool {
  // R-INV-08：三个调用点都会并发进入本函数——raft 线程的 ReplicateOnce()、客户端
  // Propose() 线程、worker 线程的 Apply()/AppendEntries。只把 entries 拷贝放在
  // latch_ 里、ApplyBatch 放在锁外，会让两个调用者都读到同一个 last_applied_ = k，各自
  // Apply 同一批 (k, target] → 非幂等状态机重复生效。因此用独立的 apply_mutex_ 把
  // "读 target/last_applied_ → 取 entries → ApplyBatch → 写回 last_applied_" 包成一个临界区。
  //
  // 为什么不复用现有锁（详见 tcp_transport.h 字段注释）：
  //   - latch_：ApplyBatch 必须留在 latch_ 外（apply 慢不阻塞选举/心跳/复制）；
  //   - apply_latch_：只覆盖 follower 的 AppendEntries，leader 侧调用点不受保护，而且 Apply()
  //     已持有它，再取会自死锁。
  // 锁序：apply_latch_ → apply_mutex_ → latch_ → StateMachineHost::latch_（没有反方向路径）。
  // 持锁期间不调用任何 RPC / 快照：只有一次内存 ApplyBatch 和两次极短的 latch_ 区间。
  std::scoped_lock apply_serial(apply_mutex_);
  // 方向一 C3/C4：安装失败已 fence（restore 之后 WAL reset 失败 = 内存状态机已换新、
  // 日志 base 未推进的半安装）。此时必须停止一切 apply，否则会把新一批日志应用到
  // 一个"不属于当前 base"的状态机上，重启后重复生效/错位。返回 false 让调用方不得 ACK。
  if (install_fenced_.load(std::memory_order_acquire)) {
    return false;
  }
  if ((deps_.state_machine_host == nullptr || !deps_.state_machine_host->HasStateMachine())) {
    // 没有状态机 = 没有 apply 义务：对 ACK 契约（W4）退化为真空成立。
    return true;
  }
  // 与 TakeSnapshot 互斥：快照必须拍在"某个确定下标"的完整状态上（ApplyBatch 与 Serialize 的
  // 互斥由 StateMachineHost::latch_ 负责；apply_mutex_ 只负责 applier 之间串行）。
  std::vector<WalEntry> entries;
  int target = 0;
  {
    std::scoped_lock lock(latch_);
    target = commit_index_;
    if (target <= last_applied_) {
      return true;  // 已经 apply 过（幂等空操作）
    }
    entries.reserve(static_cast<std::size_t>(target - last_applied_));
    for (int index = last_applied_ + 1; index <= target; ++index) {
      auto entry = log_.EntryAt(index);
      entry.index = index;
      entries.push_back(std::move(entry));
    }
  }
  // 状态机 Apply 放在 raft 锁外：apply 慢不阻塞选举/心跳/复制。
  //
  // 方向一 C2（G1）：ApplyBatch 的异常必须在这里收口。旧实现（void）会让异常穿出
  // Propose / raft 线程，轻则请求线程异常退出，重则把整个线程打成终止——而调用方
  // 完全无法从返回值判断"这条到底 apply 了没有"。改为 bool 后：
  //   - 异常 ⇒ apply_errors_++ + `apply_fail` 事件 + 返回 false，**不推进 last_applied_**；
  //   - 调用方按语义处理：Propose 不返回 success；AppendEntries/ReplicateOnce 保持
  //     复制 ACK（只看落盘）但可观测。
  // 注意：异常发生在批次中途时状态机可能已 apply 了前缀；本函数不推进 last_applied_，
  // 后续重试可能重复应用该前缀 —— 状态机异常属于"不可恢复故障"，调用方不得 ACK。
  try {
    if (deps_.test_hooks.mid_apply_batch == nullptr) {
      // 生产路径：一次 ApplyBatch（Host 锁只取一次）。
      deps_.state_machine_host->ApplyBatch(entries);
    } else {
      // 方向一 C5（doc34 §6 A-1）：测试模式逐条 apply，在两条之间暴露崩溃点指令边界。
      // 只有探针非空才走这里；生产装配方永不设置该钩子（C1 静态门禁检查）。
      int applied_in_batch = 0;
      for (const auto &entry : entries) {
        deps_.state_machine_host->Apply(entry);
        ++applied_in_batch;
        InvokeTestHook(deps_.test_hooks.mid_apply_batch, entry.index, applied_in_batch);
      }
    }
  } catch (const std::exception &e) {
    apply_errors_++;
    Logger::Event(LogLevel::kError, "apply_fail",
                  {{"target", std::to_string(target)},
                   {"last_applied", std::to_string(last_applied_)},
                   {"error", e.what()}});
    return false;
  } catch (...) {
    apply_errors_++;
    Logger::Event(LogLevel::kError, "apply_fail",
                  {{"target", std::to_string(target)},
                   {"last_applied", std::to_string(last_applied_)},
                   {"error", "unknown"}});
    return false;
  }
  // 方向一 C5（doc34 §6 A-2）：ApplyBatch 成功、last_applied_ 尚未写回。
  // 锁外调用（当前持 apply_mutex_，不持 latch_）；默认 nullptr 生产零行为变化。
  InvokeTestHook(deps_.test_hooks.after_apply_before_last_applied, target);
  std::scoped_lock lock(latch_);
  last_applied_ = std::max(last_applied_, target);
  return true;
}

auto RaftNode::InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply {
  SnapshotReply reply;
  // 方向一 C3/C4：安装失败已 fence：拒绝任何后续安装（半安装状态只能靠重启恢复）。
  if (install_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    return reply;
  }
  std::scoped_lock apply_lock(apply_latch_);

  {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    if (request.last_index <= 0 || request.entries.size() != static_cast<std::size_t>(request.last_index)) {
      reply.success = false;  // 只接受"1..last_index 的完整前缀"
      return reply;
    }
    if (request.last_index <= log_.LastIndex()) {
      reply.success = true;  // 本地已经不比快照旧：幂等
      return reply;
    }
    // 关键：前缀不再保留在内存里，只记住 base 的 index/term。
    log_.ResetToBase(request.last_index, request.last_term);
    commit_index_ = request.last_index;
  }
  // doc34 I-7（v1）：内存 base 已重置、SnapshotFile::Write 尚未开始（崩溃后磁盘仍是旧状态）。
  InvokeTestHook(deps_.test_hooks.on_install_stage, 1);

  // 快照落盘：前缀写进 SnapshotFile；WAL 只保留快照之后的尾部（这里是空的）。
  if (deps_.snapshot_file != nullptr) {
    if (!deps_.snapshot_file->Write(request.last_index, request.last_term, request.entries, nullptr)) {
      persist_errors_++;
      std::scoped_lock lock(latch_);
      reply.success = false;
      return reply;
    }
  }
  // doc34 I-7（v1）：SnapshotFile 已落盘、WAL reset 尚未开始。
  InvokeTestHook(deps_.test_hooks.on_install_stage, 2);
  if (deps_.wal_writer != nullptr) {
    // base_index 必须先挪：Reset 会新建一个从 base+1 开始的段。
    if (!deps_.wal_writer->ResetAtBase(request.last_index, {}, nullptr)) {
      persist_errors_++;
      Logger::Event(LogLevel::kError, "install_fail",
                    {{"stage", "wal_reset"}, {"index", std::to_string(request.last_index)}});
      // 方向一 C3/C4（doc34 I-7）：内存 log 已 ResetToBase、WAL 没重置 → 半安装。
      // 不得返回"失败但继续服务"：fence 到重启（重启从磁盘旧 WAL + 旧快照恢复）。
      FenceInstall("install snapshot wal reset failed at index " + std::to_string(request.last_index));
      std::scoped_lock lock(latch_);
      reply.success = false;
      return reply;
    }
  }
  // doc34 I-7（v1）：WAL reset 已完成、reply.success 尚未发出（崩溃后重启自洽，重装幂等）。
  InvokeTestHook(deps_.test_hooks.on_install_stage, 3);

  {
    std::scoped_lock lock(latch_);
    persisted_index_ = request.last_index;
    wal_base_index_ = request.last_index;
    last_applied_ = request.last_index;
    if (deps_.snapshot_service != nullptr) {
      deps_.snapshot_service->SetPosition(request.last_index, 0);
    }
    reply.success = true;
  }
  // 状态机用快照里的前缀重建（v1 协议里前缀就是日志条目，重放即"恢复状态"）。
  if (deps_.state_machine_host != nullptr && deps_.state_machine_host->HasStateMachine()) {
    deps_.state_machine_host->Reset();
    for (const auto &entry : request.entries) {
      deps_.state_machine_host->Apply(entry);
    }
  }
  if (deps_.install_snapshots_total != nullptr) {
    deps_.install_snapshots_total->Inc();
  }
  return reply;
}

void RaftNode::ResetElectionDeadlineLocked() {
  // S3/B2：算法收敛到 RaftNode 纯函数（线程局部 RNG + 每节点 id*47ms 偏置 +
  // 非法配置夹紧），这里只负责写回 election_deadline_。
  election_deadline_ = RaftNode::ResetElectionDeadline(MonotonicNow(), node_id_, election_timeout_ms_);
}

auto RaftNode::MajorityIndexLocked() -> int {
  // S3/B2：算法收敛到 RaftNode 纯函数。n 取 match_index_ 的大小（SetClusterPorts 保证与
  // cluster_ports_ 同尺寸），n == 0 时纯函数直接返回 self_last_index，等价于旧实现的单节点分支。
  //
  // R-INV-09：leader 自己的进度必须是"已 fsync 的进度"（persisted_index_），不能拿内存
  // log_.LastIndex() 冒充已复制——刚 append 进内存、WAL 还没落盘的条目如果算进来，
  // 单节点场景会让 commit 越过持久点，崩溃后"已提交"的数据丢失。
  // 取 min 防御 persisted_index_ 因截断/安装快照暂时超过内存日志末尾的窗口。
  const int self_persisted = std::min(log_.LastIndex(), persisted_index_);
  return RaftNode::MajorityIndex(node_id_, self_persisted, match_index_);
}

void RaftNode::AdvanceCommitLocked() {
  // S3/B2：算法收敛到 RaftNode 纯函数（Raft §5.4.2）。两处刻意保留的语义：
  //   1) 纯函数把扫描起点夹到 LastIndex()，follower 回包 match 虚高时不再越界读日志；
  //   2) commit_index_ 只增不减（扫描只可能找到更大的下标），且只提交 current_term 的条目；
  //      current_term_committed_ 与 commit_index_ 一起由返回值覆盖，避免只更新其中一个。
  const int candidate = MajorityIndexLocked();
  const CommitAdvance progress =
      RaftNode::AdvanceCommitIndex(log_, raft_state_.CurrentTerm(), candidate,
                                   CommitAdvance{commit_index_, current_term_committed_});
  commit_index_ = progress.commit_index;
  current_term_committed_ = progress.current_term_committed;
}

//===----------------------------------------------------------------------===//
// follower 入站（S5c：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 / 错误路径逐字保留，
// 只把状态前缀换成 RaftNode 直接成员、ReplicaServer 成员依赖换成 deps_ 借来的指针）
//===----------------------------------------------------------------------===//

/**
 * R-INV-04：所有"没有更高 term"的降级收口（调用方必须持有 latch_）。
 *
 * 与 StepDownLocked 的区别：term / votedFor 不变，所以不落盘；但 leader 相关的
 * 易失状态必须一起清理，避免 follower 上残留 leader 契约：
 *   - role = FOLLOWER（candidate / leader 一律退回 follower）；
 *   - leader_id = 传入值（-1 = 未知 leader）；
 *   - current_term_committed_ = false（本任期不再代表"已提交过日志"）；
 *   - lease 失效（lease_term_ = -1）；
 *   - 重置选举 deadline（给新 leader 留出第一轮心跳的时间）。
 *
 * 使用路径：CheckQuorum 退位、PreVote / 正式投票失败、选举 hard-state 落盘失败、
 * no-op 落盘失败、同 term AppendEntries 让位、同 term 快照 adopt 等。
 */
void RaftNode::BecomeFollowerLocked(int leader_id) {
  raft_state_.SetRole(Role::FOLLOWER);
  raft_state_.SetLeaderId(leader_id);
  current_term_committed_ = false;  // 降级后本节点不再能代表"本任期已提交过日志"
  InvalidateLeaseLocked();
  ResetElectionDeadlineLocked();
}

/**
 * P0-1 / 方向一 C5：收到更高 term 时统一的降级收口（调用方必须持有 latch_）。
 *
 * **顺序是安全契约（doc32 I4：先落盘再产生外部效果）**：
 *   1) 先用目标 (term, voted_for) 落盘 HST1（fsync 成功才算数）；
 *   2) 成功后才改内存：RaftState::StepDown（currentTerm/votedFor/role/leaderId 一次收口）
 *      + BecomeFollowerLocked（清 current_term_committed_、失效 lease、重置选举 deadline）。
 * 落盘失败时内存 term/vote **保持与磁盘一致**（不制造"内存新、磁盘旧"的撕裂），但立即
 * 作废 leader 契约（role→FOLLOWER、清 committed/lease、重置 deadline）：宁可不服务，
 * 也绝不让"看到了更高 term 却还以旧 leader 身份服务"的窗口存在。返回 false 表示没落盘，
 * 调用方绝不能把 granted=true / 成功回复 / 成功 ACK 发出去。
 *
 * `voted_for` 默认 -1（抬 term 清票）；投票路径传 candidate 把"抬 term + 记票"合并为一次
 * fsync，最终磁盘状态与分两次写相同，但少一次 IO。
 *
 * 调用契约：term 必须严格大于当前 term；同 term 降级请用 BecomeFollowerLocked。
 */
auto RaftNode::StepDownLocked(int term, int leader_id, int voted_for) -> bool {
  assert(term > raft_state_.CurrentTerm());
  if (!PersistTermVoteLocked(term, voted_for)) {
    // 落盘失败：不抬内存 term（内存必须与磁盘一致），但旧 leader / candidate 契约立即作废。
    // 这里不写 votedFor（磁盘没变，内存也不能变，否则重启前后"一任期一票"口径不一致）。
    raft_state_.SetRole(Role::FOLLOWER);
    raft_state_.SetLeaderId(-1);
    current_term_committed_ = false;
    InvalidateLeaseLocked();
    ResetElectionDeadlineLocked();
    Logger::Event(LogLevel::kError, "step_down_fail",
                  {{"reason", "hard_state_persist_failed"},
                   {"term", std::to_string(term)},
                   {"current_term", std::to_string(raft_state_.CurrentTerm())}});
    return false;
  }
  // 落盘成功才产生内存/外部可见效果；StepDown 已写 role/leaderId，BecomeFollowerLocked 再走
  // 一遍统一清理是幂等的（两条降级路径语义一致）。
  raft_state_.StepDown(term, leader_id);
  if (voted_for != -1) {
    // 一次落盘已完成"抬 term + 记票"；StepDown 把 votedFor 清成 -1，这里按目标值补回。
    raft_state_.SetVotedFor(voted_for);
  }
  BecomeFollowerLocked(leader_id);
  return true;
}

/**
 * 方向一 C5：正式选举的"抬 term + 投自己"统一入口（调用方必须持有 latch_）。
 *
 * 与 StepDownLocked 同一套"先落盘再改内存"语义：
 *   1) 先把 (currentTerm + 1, self) fsync 到 HST1；
 *   2) 成功后才把内存切成 CANDIDATE / 新 term / 自投票，并清 current_term_committed_、
 *      失效 lease、重置选举 deadline。
 * 落盘失败：**不抬内存 term**（与磁盘一致），退回 FOLLOWER 并作废 leader 契约后返回 false；
 * 调用方不得再用这个 term 发 RequestVote（对外发拉票属于外部效果，必须在落盘之后）。
 */
auto RaftNode::BecomeCandidateLocked() -> bool {
  const int next_term = raft_state_.CurrentTerm() + 1;
  if (!PersistTermVoteLocked(next_term, node_id_)) {
    raft_state_.SetRole(Role::FOLLOWER);
    raft_state_.SetLeaderId(-1);
    current_term_committed_ = false;
    InvalidateLeaseLocked();
    ResetElectionDeadlineLocked();
    Logger::Event(LogLevel::kError, "election_fail",
                  {{"reason", "hard_state_persist_failed"},
                   {"term", std::to_string(next_term)},
                   {"current_term", std::to_string(raft_state_.CurrentTerm())}});
    return false;
  }
  raft_state_.SetRole(Role::CANDIDATE);
  raft_state_.SetCurrentTerm(next_term);
  raft_state_.SetVotedFor(node_id_);
  // R-INV-04：term 变更（进入新任期）时，上一任期的"已提交"结论与 lease 都必须作废。
  current_term_committed_ = false;
  InvalidateLeaseLocked();
  ResetElectionDeadlineLocked();
  return true;
}

auto RaftNode::Vote(const RequestVoteRequest &request) -> RequestVoteReply {
  std::scoped_lock lock(latch_);
  RequestVoteReply reply;

  if (request.pre_vote) {
    // PreVote 只回答"如果你真来拉票我会不会投你"：不抬任期、不落盘、不记票。
    reply.term = raft_state_.CurrentTerm();
    if (request.term < raft_state_.CurrentTerm()) {
      return reply;
    }
    const int last_index = log_.LastIndex();
    const int last_term = log_.LastTerm();
    reply.granted = request.last_log_term > last_term ||
                    (request.last_log_term == last_term && request.last_log_index >= last_index);
    return reply;
  }

  if (request.term < raft_state_.CurrentTerm()) {
    reply.term = raft_state_.CurrentTerm();
    return reply;  // 过期候选人：拒绝
  }
  // §5.4.1：候选人日志必须至少和我一样新，否则不投票。
  // 先在**当前状态**下判定日志新旧：它只依赖日志（不随 term 改变），因此可以在抬 term 前
  // 判定，从而把"日志不够新的高 term 请求"处理成只抬 term（不记票）。
  const int last_index = log_.LastIndex();
  const int last_term = log_.LastTerm();
  const bool up_to_date =
      request.last_log_term > last_term || (request.last_log_term == last_term && request.last_log_index >= last_index);

  if (request.term > raft_state_.CurrentTerm()) {
    // P0-1 / 方向一 C5：抬 term 必须同时降级成 follower。旧实现只改 term/vote，
    // 被隔离的旧 leader 会继续以 LEADER 身份用新 term 发 AppendEntries，覆盖已提交条目。
    //
    // 顺序（I4：先落盘再产生外部效果）：
    //   - 日志够新 → StepDownLocked(term, -1, candidate)：一次 fsync 同时落盘"抬 term + 记票"，
    //     成功后才改内存；
    //   - 日志不够新 → 只抬 term 清票（不投票）；
    //   - 落盘失败 → granted 保持 false，且内存 term 不超前磁盘，绝不能把 granted=true 发出去。
    // 同一候选人重复拉票（term 已等于当前 term）走下面的"幂等重复投票"分支，不会重复 fsync。
    const int voted_for = up_to_date ? request.candidate_id : -1;
    if (!StepDownLocked(request.term, -1, voted_for)) {
      reply.term = raft_state_.CurrentTerm();
      return reply;
    }
    reply.term = raft_state_.CurrentTerm();
    if (!up_to_date) {
      return reply;  // 抬了 term 但日志不够新：不投票
    }
    reply.granted = true;
    ResetElectionDeadlineLocked();  // 投了票就重置选举计时，给候选人时间拉票
    return reply;
  }

  // request.term == current term
  reply.term = raft_state_.CurrentTerm();
  if (!up_to_date) {
    return reply;
  }
  if (raft_state_.VotedFor() != -1 && raft_state_.VotedFor() != request.candidate_id) {
    return reply;  // 本任期已经投给别人
  }
  if (raft_state_.VotedFor() == request.candidate_id) {
    // 重复投票：同一任期同一候选人可以安全地重复回复 granted（幂等，不改磁盘状态）。
    reply.granted = true;
    ResetElectionDeadlineLocked();
    return reply;
  }

  // 关键顺序：先 fsync 投票记录，再把 granted=true 发出去（与 StepDownLocked 同一条 I4 契约）。
  const int previous_vote = raft_state_.VotedFor();
  raft_state_.SetVotedFor(request.candidate_id);
  if (!PersistHardStateLocked()) {
    raft_state_.SetVotedFor(previous_vote);  // 落盘失败就回滚，绝不能假装投过
    return reply;
  }
  reply.granted = true;
  ResetElectionDeadlineLocked();  // 投了票就重置选举计时，给候选人时间拉票
  return reply;
}

/** Apply one AppendEntries request to the local log (paper Figure 2, follower side). */
auto RaftNode::AppendEntries(const AppendEntriesRequest &request) -> AppendEntriesReply {
  // 方向一 C3/C4：安装失败已 fence：拒绝入站写（继续收日志会推进一个 base 未对齐的日志）。
  // 返回 success=false 是安全的：leader 会当丢包/落后重发；本节点只能靠重启恢复。
  if (install_fenced_.load(std::memory_order_acquire)) {
    AppendEntriesReply reply;
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.success = false;
    return reply;
  }
  // T05/C15-6：停机中快速失败——不再截断/追加日志、不再写 WAL，让 Stop() 的 worker join
  // 尽快返回。reply.success=false 是安全的：leader 会把这条当丢包，恢复后重发。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    AppendEntriesReply reply;
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.success = false;
    return reply;
  }
  // 整条请求串行化：日志落盘要被排在同一顺序上（follower 只有一个 leader，不会成为瓶颈）。
  std::scoped_lock apply_lock(apply_latch_);

  AppendEntriesReply reply;
  std::vector<WalEntry> to_persist;
  int rewind_records = -1;
  // 方向一 C2（W2/I7/I8）：WAL 失败时把内存日志回滚到"本请求之前"所需的前置快照。
  //   - before_last_index / after_last_index：请求进入时 / 改完后内存日志末尾；
  //   - conflict_index / replaced_tail：本请求发生冲突截断时，被丢掉的旧尾部（回滚时原样找回）。
  int before_last_index = 0;
  int after_last_index = 0;
  int conflict_index = -1;
  std::vector<WalEntry> replaced_tail;
  bool rewind_applied = false;  // RewindTo 是否已成功（成功才允许下调 persisted_index_）

  {
    std::scoped_lock lock(latch_);
    if (request.term < raft_state_.CurrentTerm()) {
      reply.term = raft_state_.CurrentTerm();
      return reply;
    }
    if (request.term > raft_state_.CurrentTerm()) {
      // P0-1：更高任期统一降级（清票 / 失效 lease / 清 current_term_committed_ / 落盘）。
      // 落盘失败就不认这个 leader：后面的截断/追加也不能做，否则会用未持久化的 term 回 ACK。
      if (!StepDownLocked(request.term, request.leader_id)) {
        reply.term = raft_state_.CurrentTerm();
        return reply;
      }
    } else {
      // 同 term 的合法 leader AE：candidate（或同 term 双 leader）必须退位。
      // 不能清票——本任期可能已经投给别人，清票会破坏"一任期一票"；
      // 但 leader 易失状态（current_term_committed_ / lease）必须统一清掉（R-INV-04）。
      BecomeFollowerLocked(request.leader_id);
    }
    reply.term = raft_state_.CurrentTerm();

    const int last = log_.LastIndex();
    before_last_index = last;
    if (request.prev_log_index > last) {
      reply.x_len = last + 1;
      return reply;
    }
    if (request.prev_log_index >= log_.BaseIndex() &&
        log_.TermAt(request.prev_log_index) != request.prev_log_term) {
      const int x_term = log_.TermAt(request.prev_log_index);
      int x_index = request.prev_log_index;
      while (x_index > log_.BaseIndex() && log_.TermAt(x_index - 1) == x_term) {
        x_index--;
      }
      reply.x_term = x_term;
      reply.x_index = x_index;
      return reply;
    }

    int truncated_at = -1;
    for (size_t i = 0; i < request.entries.size(); i++) {
      const int index = request.prev_log_index + 1 + static_cast<int>(i);
      if (index <= log_.BaseIndex()) {
        continue;  // 已经压进快照的前缀：跳过，不重复写
      }
      const auto &entry = request.entries[i];
      if (index <= log_.LastIndex()) {
        if (log_.TermAt(index) != entry.term) {
          // 方向一 C2：第一次冲突截断前保存被覆盖的旧尾部（F-2 回滚用）。
          if (conflict_index < 0) {
            conflict_index = index;
            replaced_tail = log_.Slice(index, before_last_index);
          }
          log_.TruncateFrom(index);
          truncated_at = index;
          log_.Append(entry);
        }
      } else {
        log_.Append(entry);
      }
    }
    after_last_index = log_.LastIndex();

    if (deps_.wal_writer != nullptr) {
      if (truncated_at > 0) {
        rewind_records = truncated_at - 1;
      }
      const int start_index = std::max(
          {(truncated_at > 0) ? truncated_at : persisted_index_ + 1, log_.BaseIndex() + 1});
      for (int index = start_index; index <= log_.LastIndex(); ++index) {
        to_persist.push_back(log_.EntryAt(index));
      }
    }
  }

  // ---- 锁外落盘：一次组提交把这一批记录 fsync 掉 ----
  if (deps_.wal_writer != nullptr) {
    // 方向一 C2：F-1 崩溃点探针——内存日志已改、WAL 尚未写（只在确实有 WAL 动作时触发）。
    if (rewind_records >= 0 || !to_persist.empty()) {
      InvokeTestHook(deps_.test_hooks.follower_before_wal_write, after_last_index);
    }
    const auto wal_started = std::chrono::steady_clock::now();
    bool ok = true;
    if (rewind_records >= 0) {
      ok = deps_.wal_writer->RewindTo(static_cast<std::size_t>(rewind_records), nullptr);
      rewind_applied = ok;
      if (ok) {
        // 方向一 C2：F-2 崩溃点探针——冲突截断已落盘、re-append 尚未完成。
        InvokeTestHook(deps_.test_hooks.follower_after_rewind, after_last_index);
      }
    }
    if (ok && !to_persist.empty()) {
      ok = deps_.wal_writer->AppendBatch(to_persist, nullptr);
      if (ok) {
        // 方向一 C2：F-3 崩溃点探针——WAL fsync 成功、reply.success=true 尚未发出。
        InvokeTestHook(deps_.test_hooks.follower_after_wal_fsync, after_last_index);
      }
    }
    wal_append_latency_.Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - wal_started).count());
    if (!ok) {
      // 方向一 C2（W2/R-INV-06）：只有 WAL 成功才允许 ACK。
      // 失败时必须把内存日志回滚到"本请求之前"，否则内存比磁盘多出未持久条目：
      //   - 重启前后 LastIndex 不一致；
      //   - 这些未持久条目可能被 leader 当成已复制，进而被多数派误提交（崩溃后丢失）。
      // 同时 reply.success=false / match_index=0：leader 侧不会推进 match/next，只会重发。
      persist_errors_++;
      Logger::Event(LogLevel::kError, "persist_fail",
                    {{"op", "append_entries"}, {"match_index", std::to_string(after_last_index)}});
      bool rollback_done = false;
      int rollback_last_index = 0;
      {
        std::scoped_lock lock(latch_);
        rollback_last_index = log_.LastIndex();
        // 只有"日志末尾仍是本请求改完的位置"时才敢整体回滚；若后台线程在这个窗口内
        // 又追加了条目（例如选举胜利后的 no-op），保守起见不再动日志（日志事件会记录）。
        if (rollback_last_index == after_last_index) {
          if (conflict_index > 0) {
            // 冲突截断把旧尾部丢掉了：先截掉本请求的新条目，再把旧尾部原样放回。
            log_.TruncateFrom(conflict_index);
            log_.Append(replaced_tail);
          } else if (after_last_index > before_last_index) {
            log_.TruncateFrom(before_last_index + 1);
          }
          rollback_done = true;
          // RewindTo 成功时磁盘已经只剩 rewind_records 条：persisted_index_ 必须夹到它，
          // 否则 MajorityIndexLocked（min(LastIndex, persisted_index_)）会把已被磁盘丢弃
          // 的进度算成"本节点已持久"。
          if (rewind_applied) {
            persisted_index_ = std::min(persisted_index_, rewind_records);
          }
        }
        reply.term = raft_state_.CurrentTerm();
        reply.success = false;
        reply.match_index = 0;
      }
      if (!rollback_done) {
        Logger::Event(LogLevel::kWarn, "append_entries_rollback_skipped",
                      {{"reason", "concurrent_log_append"}, {"last_index", std::to_string(rollback_last_index)}});
      }
      return reply;
    }
  }

  {
    std::scoped_lock lock(latch_);
    if (deps_.wal_writer != nullptr) {
      persisted_index_ = log_.LastIndex();
    }
    if (request.leader_commit > commit_index_) {
      commit_index_ = std::min(request.leader_commit, log_.LastIndex());
    }
    reply.success = true;
    reply.match_index = log_.LastIndex();
  }
  // ACK 之前把提交点推进到状态机：客户端看到 success 时，状态已经可见。
  // 方向一 C2：日志复制 ACK **只看 WAL 落盘**（保持 Raft 语义）；apply 失败不改变复制
  // ACK，只由 ApplyCommitted 内部 apply_errors_ 计数 + `apply_fail` 告警，供健康检查/测试观测。
  //
  // 方向一 C5（doc34 §6 A-3/A-4）：apply 返回后、reply 返回前的两个崩溃点探针：
  //   - after_apply_before_reply：last_applied_ 已写回、reply 尚未对外发出（A-3）；
  //   - after_apply_before_ack  ：ACK 结论已 finalize、即将 return（A-4 的进程内最近边界）。
  // 锁外调用；默认 nullptr 生产零行为变化。
  (void)ApplyCommitted();
  InvokeTestHook(deps_.test_hooks.after_apply_before_reply, reply.match_index);
  InvokeTestHook(deps_.test_hooks.after_apply_before_ack, reply.success, reply.match_index);
  return reply;
}

//===----------------------------------------------------------------------===//
// leader 循环与客户端路径（S5d：方法体自 ReplicaServer 迁入；锁结构 / 临界区范围 /
// 错误路径 / 时序常量逐字保留，只把状态前缀换成 RaftNode 直接成员、ReplicaServer
// 成员依赖换成 deps_ 借来的指针 / 钩子；Raft 线程对象仍由本类拥有）
//===----------------------------------------------------------------------===//

void RaftNode::StartRaft() {
  // B6/T05：与 Facade 的 Start/Stop/Shutdown 用同一把 lifecycle_latch_ 串行化（借用指针）。
  // 两个线程并发 StartRaft 时，旧实现都会通过 joinable() 检查 → 对 joinable std::thread
  // 赋值 = std::terminate；现在第二个调用在锁内看到线程已存在 → no-op。
  if (deps_.is_server_thread && deps_.is_server_thread()) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "start_raft"}, {"reason", "from_own_thread"}});
    return;
  }
  std::unique_lock<std::mutex> lifecycle_lock;
  if (deps_.lifecycle_latch != nullptr) {
    lifecycle_lock = std::unique_lock<std::mutex>(*deps_.lifecycle_latch);
  }
  if ((deps_.stopping != nullptr && deps_.stopping->load()) ||
      (deps_.raft_start_allowed && !deps_.raft_start_allowed())) {
    Logger::Event(LogLevel::kWarn, "lifecycle_reject", {{"op", "start_raft"}, {"reason", "after_stop"}});
    return;
  }
  if (raft_thread_.joinable()) {
    return;  // 幂等：已经在跑
  }
  raft_stop_ = false;
  raft_thread_ = std::thread([this]() { RaftLoop(); });
  // P0-5：线程创建成功后标记"Raft 已启动"；停止时（StopRaft 入口）立即清掉。
  raft_started_.store(true, std::memory_order_release);
}

auto RaftNode::RaftStarted() const -> bool { return raft_started_.load(std::memory_order_acquire); }

void RaftNode::StopRaft() {
  // 从 raft 线程里停自己会 join 自己：只置停止标志并记录，不 join（C15-6 第 3 条）。
  if (deps_.is_server_thread && deps_.is_server_thread()) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "stop_raft"}, {"reason", "from_own_thread"}});
    raft_stop_ = true;
    return;
  }
  // 幂等 + 互斥：并发 StopRaft 旧实现会 double join（UB）；锁内先 joinable 判断再 join。
  std::unique_lock<std::mutex> lifecycle_lock;
  if (deps_.lifecycle_latch != nullptr) {
    lifecycle_lock = std::unique_lock<std::mutex>(*deps_.lifecycle_latch);
  }
  raft_stop_ = true;
  // P0-5：停机一开始就不再是"ready"（不必等 join 完成；与 stopping_ 的快速失败语义一致）。
  raft_started_.store(false, std::memory_order_release);
  if (raft_thread_.joinable()) {
    raft_thread_.join();
  }
}

void RaftNode::RaftLoop() {
  if (deps_.mark_server_thread) {
    deps_.mark_server_thread();  // B6/T05：标记线程归属，禁止本线程回调 Stop/Shutdown（C15-6）
  }
  while (!raft_stop_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (raft_stop_.load()) {
      break;
    }
    bool elect = false;
    bool replicate = false;
    {
      std::scoped_lock lock(latch_);
      const auto now = MonotonicNow();
      if (raft_state_.RoleValue() == Role::LEADER) {
        int acks = 1;
        for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
          if (peer == node_id_) {
            continue;
          }
          if (now - last_ack_[peer] <= std::chrono::milliseconds(election_timeout_ms_)) {
            acks++;
          }
        }
        // 宽限期要覆盖"第一轮复制可能被死节点拖住"的时间，否则刚当选就被自己误杀。
        const bool within_grace = (now - leader_since_) < std::chrono::milliseconds(election_timeout_ms_ * 3);
        // R-INV-15：CheckQuorum 的阈值/角色/term 判据同样走统一 helper（ack 来源仍是
        // last_ack_ 时间窗；这三处"多数派确认"共享同一个 quorum size 定义）。
        if (!within_grace &&
            !QuorumAckedInCurrentTermLocked(raft_state_.CurrentTerm(), acks)) {
          // R-INV-04：同 term 退位也必须清 leader 契约（current_term_committed_ / lease 等）。
          BecomeFollowerLocked(-1);
          Logger::Event(
              LogLevel::kWarn, "step_down",
              {{"reason", "check_quorum"},
               {"term", std::to_string(raft_state_.CurrentTerm())},
               {"acks", std::to_string(acks)}});
        } else if (now - last_round_ >= std::chrono::milliseconds(heartbeat_ms_)) {
          replicate = true;
        }
      } else if (now >= election_deadline_) {
        elect = true;
      }
    }
    if (replicate) {
      ReplicateOnce();
    }
    if (elect) {
      StartElection();
    }
  }
}

auto RaftNode::StartElection() -> bool {
  if (cluster_ports_.empty() || transport_ == nullptr) {
    return false;
  }
  const auto election_started = std::chrono::steady_clock::now();

  // ---- 阶段 1：PreVote（不抬任期、不落盘、不记票）----
  // 先问"如果我真抬任期，有没有可能拿到多数派"：
  //   - 拿不到就不抬 term，不打断现有 leader（分区恢复的旧节点不会把集群打散）；
  //   - 对端只在内存里按日志新旧回答，不改自己的 term/votedFor。
  int prevote_term = 0;
  int last_index = 0;
  int last_term = 0;
  {
    std::scoped_lock lock(latch_);
    if (raft_state_.RoleValue() == Role::LEADER) {
      return false;  // 已经是 leader，不需要选举
    }
    prevote_term = raft_state_.CurrentTerm() + 1;  // 只是"想抬到"的任期，先不写
    last_index = log_.LastIndex();
    last_term = log_.LastTerm();
    ResetElectionDeadlineLocked();  // 预投票期间别被自己的超时重复触发
  }
  Logger::Event(LogLevel::kInfo, "election_start",
                {{"proposed_term", std::to_string(prevote_term)},
                 {"last_index", std::to_string(last_index)},
                 {"last_term", std::to_string(last_term)}});

  int prevotes = 1;
  for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
    if (peer == node_id_) {
      continue;
    }
    RequestVoteRequest request;
    request.term = prevote_term;
    request.candidate_id = node_id_;
    request.last_log_index = last_index;
    request.last_log_term = last_term;
    request.pre_vote = true;
    RequestVoteReply reply;
    if (!transport_->RequestVote(peer, request, &reply)) {
      continue;  // 当丢包
    }
    if (reply.granted) {
      prevotes++;
      continue;
    }
    if (reply.term >= prevote_term) {
      // 对端任期不低于我们"想抬到"的任期：说明有人更合适，别打断；顺便把任期对齐。
      std::scoped_lock lock(latch_);
      if (reply.term > raft_state_.CurrentTerm()) {
        // P0-1：看到更高任期统一降级（含清 current_term_committed_ / 失效 lease）。
        (void)StepDownLocked(reply.term, -1);
      } else {
        // 同 term：对端已经是这个任期，说明我落后了；退位并清 leader 易失状态。
        BecomeFollowerLocked(-1);
      }
      Logger::Event(LogLevel::kInfo, "election_abort",
                    {{"reason", "peer_term_higher"}, {"reply_term", std::to_string(reply.term)}});
      return false;
    }
  }
  const int prevote_quorum = RaftNode::QuorumSize(static_cast<int>(cluster_ports_.size()));
  if (!RaftNode::HasQuorum(prevotes, static_cast<int>(cluster_ports_.size()))) {
    std::scoped_lock lock(latch_);
    // R-INV-04：预投票失败也走统一降级；leader_id 保留"最后已知 leader"（不伪造新 leader）。
    BecomeFollowerLocked(raft_state_.LeaderId());
    Logger::Event(LogLevel::kInfo, "election_abort",
                  {{"reason", "prevote_no_quorum"},
                   {"grants", std::to_string(prevotes)},
                   {"quorum", std::to_string(prevote_quorum)}});
    return false;  // 预投票都没过：不抬 term、不写盘
  }

  // ---- 阶段 2：正式选举（抬任期、投自己、先落盘、再拉票）----
  elections_total_.Inc();  // 只统计真正进入正式选举的次数
  int term = 0;
  int ballot_last_index = 0;
  int ballot_last_term = 0;
  {
    std::scoped_lock lock(latch_);
    // 方向一 C5：统一的 term 变更入口——先 fsync (term+1, self)，成功后才改内存；
    // 落盘失败则内存 term 不超前磁盘，且本函数不得再对外发 RequestVote。
    if (!BecomeCandidateLocked()) {
      return false;
    }
    term = raft_state_.CurrentTerm();
    // 候选人的选票日志快照必须与"抬 term 之后"的日志一致（本临界区内没有 append 路径）。
    ballot_last_index = log_.LastIndex();
    ballot_last_term = log_.LastTerm();
  }

  int votes = 1;
  for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
    if (peer == node_id_) {
      continue;
    }
    RequestVoteRequest request;
    request.term = term;
    request.candidate_id = node_id_;
    request.last_log_index = ballot_last_index;
    request.last_log_term = ballot_last_term;
    request.pre_vote = false;
    RequestVoteReply reply;
    if (!transport_->RequestVote(peer, request, &reply)) {
      continue;
    }
    if (reply.granted) {
      votes++;
    } else if (reply.term > term) {
      std::scoped_lock lock(latch_);
      if (reply.term > raft_state_.CurrentTerm()) {
        // P0-1：正式投票回复更高任期，统一降级（leader 提示与 current_term_committed_ 一起收口）。
        (void)StepDownLocked(reply.term, -1);
      }
      Logger::Event(LogLevel::kWarn, "step_down",
                    {{"reason", "vote_reply_higher_term"},
                     {"old_term", std::to_string(term)},
                     {"new_term", std::to_string(reply.term)}});
      return false;
    }
  }

  const int quorum = RaftNode::QuorumSize(static_cast<int>(cluster_ports_.size()));
  if (!RaftNode::HasQuorum(votes, static_cast<int>(cluster_ports_.size()))) {
    std::scoped_lock lock(latch_);
    // R-INV-04：新任期里没当选，leader 未知，不能保留旧 term 的 leader 契约。
    BecomeFollowerLocked(-1);
    Logger::Event(LogLevel::kInfo, "election_abort",
                  {{"reason", "vote_no_quorum"}, {"votes", std::to_string(votes)}, {"quorum", std::to_string(quorum)}});
    return false;
  }

  WalEntry noop_entry;
  bool noop_persist_ok = true;
  int noop_index = 0;
  {
    // P0-2：no-op 也是 leader 侧写日志，必须和 Propose 共用同一把 log_append_latch_。
    // 否则 no-op 与并发客户端写的"内存日志顺序 vs WAL 入队顺序"同样可以互换，
    // 恢复后同一下标的条目会错位（WAL 记录不带 Raft index）。
    std::scoped_lock log_append_lock(log_append_latch_);
    {
      std::scoped_lock lock(latch_);
      leader_changes_total_.Inc();
      raft_state_.SetRole(Role::LEADER);
      raft_state_.SetLeaderId(node_id_);
      current_term_committed_ = false;  // 新任期必须先提交 no-op 才能确认读点
      InvalidateLeaseLocked();
      leader_since_ = MonotonicNow();
      last_round_ = leader_since_;
      for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
        next_index_[peer] = log_.LastIndex() + 1;
        match_index_[peer] = 0;
      }
      // Raft §8：leader 上任先提交一条当前任期的 no-op，之后 commit_index 才可安全用于读。
      const int last_index = log_.LastIndex();
      noop_entry.term = raft_state_.CurrentTerm();
      noop_entry.lsn = last_index <= log_.BaseIndex() ? 0 : log_.EntryAt(last_index).lsn + 1;
      noop_entry.payload.clear();
      log_.Append(noop_entry);
      noop_index = log_.LastIndex();
      last_ack_[node_id_] = leader_since_;
      for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
        last_ack_[peer] = leader_since_;  // 先给所有 peer 一个宽限起点
      }
    }
    if (deps_.wal_writer != nullptr && !deps_.wal_writer->Append(noop_entry, nullptr)) {
      noop_persist_ok = false;
    }
    if (noop_persist_ok) {
      // R-INV-09：WAL 成功才推进 persisted_index_；self 的多数派进度只认这个值。
      std::scoped_lock lock(latch_);
      persisted_index_ = std::max(persisted_index_, noop_index);
    } else {
      // R-INV-06：no-op 落盘失败必须在**同一把 log_append_latch_ 内**回滚内存日志，
      // 否则内存 LastIndex 比 WAL 多一条，重启前后语义不一致（恢复出的日志比内存少一条）。
      persist_errors_++;
      std::scoped_lock lock(latch_);
      if (noop_index > log_.BaseIndex()) {
        log_.TruncateFrom(noop_index);
      }
      // R-INV-04：no-op 落盘失败 = 本任期不可能再提交，leader 契约必须整体作废。
      BecomeFollowerLocked(-1);
    }
  }
  if (!noop_persist_ok) {
    Logger::Event(LogLevel::kError, "persist_fail",
                  {{"op", "leader_noop"}, {"index", std::to_string(noop_index)}});
    return false;
  }
  Logger::Event(LogLevel::kInfo, "election_win",
                {{"term", std::to_string(term)},
                 {"elapsed_ms", std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                   std::chrono::steady_clock::now() - election_started)
                                                   .count())}});
  ReplicateOnce();
  return true;
}

void RaftNode::ReplicateOnce() {
  // T05/C15-6：停机中不再组包、不再发 RPC、不再推进 commit/lease（LK15-15）。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    return;
  }
  struct Outgoing {
    int peer{0};
    AppendEntriesRequest request;
  };
  std::vector<Outgoing> outgoing;
  std::vector<int> need_snapshot;
  int round_term = 0;
  int round_acks = 1;  // 自己
  {
    std::scoped_lock lock(latch_);
    if (raft_state_.RoleValue() != Role::LEADER || transport_ == nullptr) {
      return;
    }
    round_term = raft_state_.CurrentTerm();
    last_round_ = MonotonicNow();
    for (int peer = 0; peer < static_cast<int>(cluster_ports_.size()); ++peer) {
      if (peer == node_id_) {
        continue;
      }
      // follower 需要的位置已经被压进快照：逐条 AppendEntries 已经补不上了，
      // 只能整份状态传过去（分块）。
      if (log_.BaseIndex() > 0 && next_index_[peer] <= log_.BaseIndex() && deps_.snapshot_store != nullptr) {
        need_snapshot.push_back(peer);
        continue;
      }
      const int next = std::max(1, std::min(next_index_[peer], log_.LastIndex() + 1));
      AppendEntriesRequest request;
      request.term = raft_state_.CurrentTerm();
      request.leader_id = node_id_;
      request.prev_log_index = next - 1;
      request.prev_log_term = log_.TermAt(next - 1);
      request.leader_commit = commit_index_;
      // 按条目数+帧字节预算分批：一帧装不下时不能整包发，否则编码失败会被当成网络失败，
      // next_index 永远不动，落后的 follower 就永久卡住（回归测试见 append_batch_test）。
      if (deps_.fill_append_entries != nullptr) {
        deps_.fill_append_entries(log_, next, &request);
      }
      outgoing.push_back(Outgoing{peer, std::move(request)});
    }
  }

  for (auto &item : outgoing) {
    AppendEntriesReply reply;
    if (!transport_->SendAppendEntries(item.peer, item.request, &reply)) {
      continue;
    }
    std::scoped_lock lock(latch_);
    if (raft_state_.CurrentTerm() > round_term) {
      // 本轮组包后本地任期已经推进（例如另一线程收到更高 term）：本轮回复全部作废。
      return;
    }
    if (reply.term > raft_state_.CurrentTerm()) {
      // P0-1：AE 回复里看到更高任期，统一降级（含失效 lease / 清 current_term_committed_）。
      (void)StepDownLocked(reply.term, -1);
      return;
    }
    // R-INV-11：只有"reply.term == 本轮 term"的回包才作数：
    //   - term 更小 = 对旧一轮请求的延迟/伪造回复：不能推进 match/next/lease，更不能推进 commit；
    //   - term 相同 = 对端在当前任期回应了本 leader（check-quorum 的"peer 活着"证据）。
    // success 决定的是"日志是否被接受"：只有 success==true 才能推进 match/next 与 lease
    // 的多数派确认（R-INV-15）；success==false 只能用于日志回退，不能算作"承认本任期领导权"。
    if (reply.term != round_term) {
      continue;
    }
    last_ack_[item.peer] = MonotonicNow();
    if (reply.success) {
      round_acks++;  // lease 续约的"当前任期多数派成功确认"计数（R-INV-15）
      match_index_[item.peer] = std::max(match_index_[item.peer], reply.match_index);
      next_index_[item.peer] = match_index_[item.peer] + 1;
    } else if (reply.x_len > 0 && reply.x_term == 0) {
      next_index_[item.peer] = std::max(1, reply.x_len);
    } else if (reply.x_term != 0) {
      int last_of_x_term = -1;
      for (int i = log_.LastIndex(); i > log_.BaseIndex(); --i) {
        if (log_.TermAt(i) == reply.x_term) {
          last_of_x_term = i;
          break;
        }
      }
      next_index_[item.peer] = std::max(1, last_of_x_term != -1 ? last_of_x_term + 1 : reply.x_index);
    } else {
      next_index_[item.peer] = std::max(1, next_index_[item.peer] - 1);
    }
  }

  for (int peer : need_snapshot) {
    const auto snapshot_started = std::chrono::steady_clock::now();
    if (deps_.snapshot_service != nullptr) {
      (void)deps_.snapshot_service->SendToPeer(peer);
    }
    if (deps_.snapshot_send_latency != nullptr) {
      deps_.snapshot_send_latency->Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - snapshot_started).count());
    }
  }

  {
    std::scoped_lock lock(latch_);
    // R-INV-15：quorum 判据统一走 QuorumAckedInCurrentTermLocked（内部用 QuorumSize）；
    // R-INV-14：lease 安全边界不满足时绝不续约（即使 enable 时合法，运行期配置也可能被改差）。
    if (lease_read_enabled_ && LeaseConfigSafeLocked() &&
        QuorumAckedInCurrentTermLocked(round_term, round_acks)) {
      lease_term_ = round_term;
      // 方向一 C5：续约时间与到期判定使用同一个可注入单调钟（LeaseValidLocked 再加 drift 余量）。
      lease_expiry_ = MonotonicNow() + std::chrono::milliseconds(lease_duration_ms_);
      lease_renewals_total_.Inc();
    }
    AdvanceCommitLocked();
  }
  // commit 推进后要把状态机推到新的 commit 点，否则 ReadIndex 等 last_applied 会超时。
  // 方向一 C2：apply 失败不影响复制/提交本身（Raft 语义），只由 ApplyCommitted 内部
  // apply_errors_ + `apply_fail` 事件观测；下一个 tick / Propose 会再重试。
  (void)ApplyCommitted();
}

auto RaftNode::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply {
  const auto propose_start = std::chrono::steady_clock::now();
  ProposeReply reply;
  WalEntry entry;
  // 方向一 C3/C4：安装失败已 fence：写路径一律拒绝（继续写会把半安装状态固化到磁盘）。
  if (install_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    propose_failures_total_.Inc();
    propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
    return reply;
  }
  // T05/C15-6：停机中入口快速失败——不发 RPC、不写 WAL、不等满 10s 的提交 deadline。
  // 没有这一条时 Stop() 的 worker join 最坏要等 Propose 的 10s 轮询（LK15-15/R-TH-03）。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    propose_failures_total_.Inc();
    propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
    return reply;
  }
  // P0-2：log_.Append 的"逻辑下标顺序"必须和 deps_.wal_writer->Append 的"入队顺序"一致。
  // WAL 记录不带 Raft index（恢复时下标 = base + 文件物理顺序），两个并发 Propose
  // 若各自在 latch_ 里拿到 index 5/6、却在释放锁后按抢 WalWriter 队列的顺序入队，
  // 重启后 index 5/6 的 payload 会互换；同 term 的分叉不会被冲突检测发现。
  // 用独立的 log_append_latch_ 把这两个动作包成一个顺序临界区（不复用 apply_latch_）。
  {
    std::scoped_lock log_append_lock(log_append_latch_);
    {
      std::scoped_lock lock(latch_);
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      if (raft_state_.RoleValue() != Role::LEADER) {
        append_rejects_total_.Inc();
        propose_failures_total_.Inc();
        propose_latency_.Observe(
            std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
        return reply;
      }
      entry.term = raft_state_.CurrentTerm();
      entry.lsn = lsn;
      entry.payload = payload;
      log_.Append(entry);
      reply.index = log_.LastIndex();
    }

    // 方向一 C2：P-1 崩溃点探针——内存日志已 append、wal_writer->Append 尚未调用。
    // 锁外调用（此时只持 log_append_latch_，不持 latch_），默认 nullptr 生产零变化。
    if (deps_.wal_writer != nullptr) {
      InvokeTestHook(deps_.test_hooks.before_wal_append, reply.index);
    }

    const auto wal_started = std::chrono::steady_clock::now();
    const bool wal_ok = deps_.wal_writer == nullptr || deps_.wal_writer->Append(entry, nullptr);
    if (deps_.wal_writer != nullptr) {
      wal_append_latency_.Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - wal_started).count());
    }
    if (!wal_ok) {
      propose_failures_total_.Inc();
      persist_errors_++;
      Logger::Event(LogLevel::kError, "persist_fail", {{"op", "propose"}, {"index", std::to_string(reply.index)}});
      // R-INV-06：WAL append/fsync 失败必须把刚 append 进内存的条目回滚掉，且不得返回成功。
      // 还持有 log_append_latch_，所以能安全地把 log_ 截回本条之前（并发 Propose 不可能
      // 在这条之后追加）；不回滚会让内存日志比 WAL 多一条：重启前后 LastIndex 不一致，
      // 而且这条未持久化条目可能被复制到 follower 后被当成"已提交"。
      // 同时把 reply.index 清零：失败回复里的 index 不能指向一个不存在的条目。
      {
        std::scoped_lock lock(latch_);
        if (reply.index > log_.BaseIndex()) {
          log_.TruncateFrom(reply.index);
        }
        // 该条目可能已被并发的 ReplicateOnce 复制出去并推进过 per-peer 进度：
        // 内存日志已撤销它，就必须把 match/next 一并夹回"本条之前"，否则后续提交
        // 会把这个不存在的下标当成已复制（R-INV-09 的 per-peer 版本）。
        for (auto &match : match_index_) {
          match = std::min(match, reply.index - 1);
        }
        for (auto &next : next_index_) {
          next = std::max(1, std::min(next, reply.index));
        }
      }
      reply.index = 0;
      reply.success = false;
      return reply;
    }
  }
  // 方向一 C2：P-3 崩溃点探针——WAL write+fsync 已成功、persisted_index_ 尚未更新。
  if (deps_.wal_writer != nullptr) {
    InvokeTestHook(deps_.test_hooks.after_wal_append, reply.index);
  }
  {
    std::scoped_lock lock(latch_);
    persisted_index_ = std::max(persisted_index_, reply.index);
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
  bool committed = false;
  // 停机时立即跳出等待循环：最后一个未提交的 Propose 不应把 Shutdown 拖住 10s。
  // 方向一 W3：commit_index_ >= reply.index 才说明多数派 match 已过该下标，且
  // AdvanceCommitLocked 只提交当前任期条目；在满足前绝不返回 success。
  while (!(deps_.stopping != nullptr && deps_.stopping->load()) && std::chrono::steady_clock::now() < deadline) {
    {
      std::scoped_lock lock(latch_);
      if (raft_state_.RoleValue() != Role::LEADER) {
        reply.term = raft_state_.CurrentTerm();
        reply.leader_id = raft_state_.LeaderId();
        return reply;
      }
      if (commit_index_ >= reply.index) {
        // 注意：这里只记"已提交"，success 要等 W4（apply 完成）之后才置位。
        reply.term = raft_state_.CurrentTerm();
        committed = true;
        break;
      }
    }
    if (deps_.stopping != nullptr && deps_.stopping->load()) {
      break;
    }
    ReplicateOnce();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if (committed) {
    // 返回 success 之前把状态机推到该下标：调用方看到成功即可读到自己写的数据。
    // 方向一 C2（G1 / ACK W4）：apply 失败时绝不能返回 success —— 否则客户端以为
    // "写成功"但本节点状态机没有这一条，违反"ACK ⇒ 本节点状态机已可见"。
    if (!ApplyCommitted()) {
      propose_failures_total_.Inc();
      propose_latency_.Observe(
          std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
      reply.success = false;
      std::scoped_lock lock(latch_);
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    // 四条件全部成立（W1 已在入口检查、W2 WAL 已 fsync、W3 多数派已提交、W4 已 apply）。
    // 方向一 C5（doc34 §6 A-3）：last_applied_ 已写回、ACK 结论尚未 finalize。
    InvokeTestHook(deps_.test_hooks.after_apply_before_reply, reply.index);
    reply.success = true;
    // 方向一 C5（doc34 §6 A-4）：ACK 已 finalize、即将 return（客户端收到 ACK 的最近指令边界）。
    InvokeTestHook(deps_.test_hooks.after_apply_before_ack, reply.success, reply.index);
    appends_total_.Inc();
    propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
    return reply;
  }
  // 10s 内没等到多数派提交：失败返回，让客户端带 leader 提示重试。
  propose_failures_total_.Inc();
  propose_latency_.Observe(std::chrono::duration<double>(std::chrono::steady_clock::now() - propose_start).count());
  std::scoped_lock lock(latch_);
  reply.term = raft_state_.CurrentTerm();
  reply.leader_id = raft_state_.LeaderId();
  return reply;
}

auto RaftNode::Query(const QueryRequest &request) -> QueryReply {
  QueryReply reply;
  // 方向一 C3/C4：安装失败已 fence（内存状态机可能已是新快照、base 未推进）。
  // 不读、不返回任何状态；失败保持 read_index=-1（不得泄漏读点）。
  if (install_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }
  // T05/C15-6：停机中快速失败——不发 ReadIndex 心跳、不等 2s 的状态机追平。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }
  int term = 0;
  int read_index = 0;
  int last_index = 0;
  int last_term = 0;
  bool lease_fast = false;
  std::vector<int> peers;
  {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    if (request.term > raft_state_.CurrentTerm()) {
      // P0-1：客户端带来的更高任期同样走统一降级（role / lease / committed 一起收口）。
      (void)StepDownLocked(request.term, -1);
      reply.term = raft_state_.CurrentTerm();
    }
    if (raft_state_.RoleValue() != Role::LEADER || deps_.state_machine_host == nullptr ||
        !deps_.state_machine_host->HasStateMachine()) {
      return reply;  // 只有 leader 能给出线性一致读
    }
    if (!current_term_committed_) {
      return reply;  // no-op 还没提交：commit_index 可能不含上一任期已提交的条目
    }
    term = raft_state_.CurrentTerm();
    read_index = commit_index_;
    last_index = log_.LastIndex();
    last_term = log_.LastTerm();
    peers = cluster_ports_;
    // R-INV-14：lease 快路径同样要求安全边界成立（运行期配置改动不能留下"仍有效"的假象）。
    // 方向一 C5：判定统一走 LeaseValidLocked —— 单调钟可注入 + max_clock_drift 到期余量。
    if (LeaseValidLocked()) {
      lease_fast = true;
      lease_reads_total_.Inc();
    }
  }

  // 严格 ReadIndex：在**读时刻**向多数派发一轮空 AppendEntries，确认自己仍是 term 的 leader。
  // lease 有效时走快路径（不发 RPC）；lease 失效/未开启时走回退路径。
  //
  // R-INV-12（心跳语义，必须写清）：这里发的空 AppendEntries 把 `prev_log_index` 设成本 leader
  // 当前的日志末尾、`leader_commit` 设成当前 commit。对日志落后的 follower 它必然回
  // `x_len/x_term`（success=false）——这条心跳是**任期探针**：只用来确认多数派仍然承认本 term
  // 的 leader，**不要求** follower 已经包含读点条目。因此读点取"多数派确认之后"的
  // `commit_index_`（下方重新读取），而不是 follower 回包里的任何下标。
  if (peers.size() > 1 && !lease_fast) {
    if (lease_read_enabled_) {
      readindex_fallbacks_total_.Inc();
    }
    if (transport_ == nullptr) {
      reply.term = term;
      return reply;
    }
    int acks = 1;  // 自己
    for (int peer = 0; peer < static_cast<int>(peers.size()); ++peer) {
      // R-INV-13：无效 peer 的唯一判据是"peer == 自己"，不再用端口号 <= 0 当 sentinel
      // （端口合法值/其它 sentinel 会让 quorum 计算静默失效）。
      if (peer == node_id_) {
        continue;
      }
      AppendEntriesRequest heartbeat;
      heartbeat.term = term;
      heartbeat.leader_id = node_id_;
      heartbeat.prev_log_index = last_index;
      heartbeat.prev_log_term = last_term;
      heartbeat.leader_commit = read_index;
      AppendEntriesReply heartbeat_reply;
      if (!transport_->SendAppendEntries(peer, heartbeat, &heartbeat_reply)) {
        continue;
      }
      if (heartbeat_reply.term > term) {
        // 有更高任期：立即退位，读失败。
        std::scoped_lock lock(latch_);
        if (raft_state_.CurrentTerm() < heartbeat_reply.term) {
          // P0-1：统一降级（清票 + 失效 lease + 清 current_term_committed_ + 落盘）。
          (void)StepDownLocked(heartbeat_reply.term, -1);
        }
        reply.term = raft_state_.CurrentTerm();
        reply.leader_id = raft_state_.LeaderId();
        return reply;
      }
      // R-INV-11：严格 ReadIndex 的 ack 条件 = `reply.term == term && reply.success`。
      //   - 旧 term 回包（term 更小）不是"承认本任期领导权"（协议上只依赖实现细节才不出现，
      //     不能把它当 ack，否则被伪造/延迟回包就能骗出一次线性一致读）；
      //   - success=false 表示 follower 没有接受心跳（落后/正在被别的 leader 覆盖），
      //     同样不能算当前 term 的多数派确认。
      if (heartbeat_reply.term != term || !heartbeat_reply.success) {
        continue;
      }
      acks++;
      std::scoped_lock lock(latch_);
      if (peer < static_cast<int>(last_ack_.size())) {
        last_ack_[peer] = MonotonicNow();
      }
    }
    // R-INV-15：quorum 判据统一走同一个 helper（角色/term 也在 helper 内复核，
    // 等价于原来"先比 acks、再重确认 role/term"两段，但阈值只有一处定义）。
    std::scoped_lock lock(latch_);
    if (!QuorumAckedInCurrentTermLocked(term, acks) || !current_term_committed_) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    read_index = commit_index_;
  } else if (lease_fast) {
    // lease 在读开始后可能刚好过期/被更高 term 打断：重新确认（同一条 LeaseValidLocked 判据）。
    std::scoped_lock lock(latch_);
    if (raft_state_.CurrentTerm() != term || !LeaseValidLocked()) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    read_index = commit_index_;
  }

  // ReadIndex 的等待部分：状态机必须至少应用到读点，否则可能读到旧值。
  // 停机中直接退出等待（失败返回），不让 Shutdown 的 worker join 等满 2s。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (!(deps_.stopping != nullptr && deps_.stopping->load()) && std::chrono::steady_clock::now() < deadline) {
    if (LastApplied() >= read_index) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if ((deps_.stopping != nullptr && deps_.stopping->load()) || LastApplied() < read_index) {
    return reply;  // 超时/停机：宁可失败也不返回可能过期的值
  }

  reply.found = deps_.state_machine_host->Query(request.key, &reply.value);
  reply.success = true;
  // 方向一 C3（G11）：把本次线性一致读的 ReadIndex 读点回填给调用方。`QueryReply.read_index`
  // 是 wire 里**已有**的字段（tcp_transport 的编解码早已逐字节包含它），因此本修复不改 wire；
  // 客户端"两步 follower 读"（先向 leader 取 read_index，再让 follower 等 min_apply_index）
  // 依赖它——旧实现只把读点放在局部变量里，客户端拿到 0 就退化成不等待的陈旧读。
  // 失败路径一律保持默认 -1：不得把局部读点/旧读点泄漏给"没读成功"的请求。
  reply.read_index = read_index;
  return reply;
}

//===----------------------------------------------------------------------===//
// S5e：Facade 去别名后的访问器 / 命令
// （ReplicaServer 删除引用别名、S6 解散过渡聚合结构后，原先直接读写 Raft 状态的内联代码与
//   快照回调收敛到本段；每个方法都是原临界区的等价封装，不引入新锁、不改变临界区范围）
//===----------------------------------------------------------------------===//

auto RaftNode::Latch() -> std::mutex & { return latch_; }

auto RaftNode::ApplyLatch() -> std::mutex & { return apply_latch_; }

auto RaftNode::ApplyMutex() -> std::mutex & { return apply_mutex_; }

auto RaftNode::SnapshotTermAt(int index) -> int {
  std::scoped_lock lock(latch_);
  // 快照 base 下标没有对应的日志条目，按原 SnapshotContext::term_at 回调约定返回 0。
  return log_.BaseIndex() == index ? 0 : log_.TermAt(index);
}

auto RaftNode::SnapshotBaseIndex() -> int {
  std::scoped_lock lock(latch_);
  return log_.BaseIndex();
}

void RaftNode::CompactRaftLog(int index) {
  std::scoped_lock lock(latch_);
  log_.CompactTo(index);
}

auto RaftNode::ClusterSize() -> int {
  std::scoped_lock lock(latch_);
  return static_cast<int>(cluster_ports_.size());
}

auto RaftNode::OnHigherTerm(int term) -> bool {
  std::scoped_lock lock(latch_);
  if (term <= raft_state_.CurrentTerm()) {
    // 并发的另一条路径已经把 term 抬到 >= reply.term：无需重复降级，视为已处理。
    return true;
  }
  // P0-1 / B4（C4）：快照块回复里的更高 term 同样必须"抬 term = 降级"，并把 hard state
  // 的落盘结果返回给调用方；false 表示降级没落盘，发送方必须计 persist_errors 并让本轮失败。
  return StepDownLocked(term, -1);
}

void RaftNode::OnSnapshotSent(int peer, int index) {
  std::scoped_lock lock(latch_);
  if (peer >= 0 && peer < static_cast<int>(match_index_.size())) {
    match_index_[peer] = std::max(match_index_[peer], index);
    next_index_[peer] = std::max(next_index_[peer], index + 1);
    last_ack_[peer] = MonotonicNow();
  }
}

auto RaftNode::AdoptLeader(int term, int leader_id) -> bool {
  std::scoped_lock lock(latch_);
  if (term < raft_state_.CurrentTerm()) {
    return false;
  }
  if (term > raft_state_.CurrentTerm()) {
    // P0-1：更高任期统一降级（含清票、失效 lease、清 current_term_committed_、落盘）。
    return StepDownLocked(term, leader_id);
  }
  // 同任期认 leader：不能清票——本任期可能已经投过别人，清票会破坏 §5.2 一任期一票。
  // 但 leader 易失状态（current_term_committed_ / lease）必须清（R-INV-04）：
  // 否则被同 term 快照 adopt 收编后仍对外报告"本任期已提交"。
  BecomeFollowerLocked(leader_id);
  // R-SNAP-02：SnapshotService 只在 stage 起点或 term 变化时调用本回调，因此这里的
  // hard-state fsync 从"每块一次"降到"每个安装 stage ≤1 次（term 变化时再 +1）"。
  return PersistHardStateLocked();
}

auto RaftNode::InstallBase(int index, int term) -> bool {
  // R-SNAP-03：这是安装路径里唯一可能失败的落盘步骤（LogStore::ResetToBase 是纯内存操作，
  // 不会失败）。先 Reset WAL（可能阻塞，必须在 latch_ 之外），成功之后才推进内存 base；
  // 失败时 log_/commit/persisted/last_applied/wal_base 全部保持原值（等价于回滚内存 base），
  // 由 SnapshotService 报 reply.success=false 并让上层重试。
  if (deps_.wal_writer != nullptr && !deps_.wal_writer->ResetAtBase(index, {}, nullptr)) {
    persist_errors_++;
    Logger::Event(LogLevel::kError, "install_fail", {{"stage", "wal_reset"}, {"index", std::to_string(index)}});
    // 方向一 C3/C4（doc34 I-5）：走到这里说明 restore 已经成功（状态机内存里已是新快照状态），
    // 但 WAL reset 失败 = 内存新、磁盘 base 旧。这不是"可重试的普通失败"：继续服务会继续
    // apply/响应读，重启后又按旧 base 恢复，必然错乱。必须 fence 到重启：
    //   - Propose / Query / AppendEntries / InstallSnapshot / ApplyCommitted 全部拒绝；
    //   - 上层 SQL 入口（ReplicaServer::HandleSql）同样拒绝；
    //   - 重启后 RecoverFromWal 以磁盘为真相恢复（publish 已落盘时按快照 base 自洽）。
    FenceInstall("install_base wal reset failed at index " + std::to_string(index));
    return false;
  }
  std::scoped_lock lock(latch_);
  // 安装快照：base 必须推进到快照下标（能走到这里说明快照比本地日志新，见 InstallChunk 的前置检查）。
  log_.ResetToBase(index, term);
  // R-SNAP-01：提交点/应用点只允许前进。调用方（ReplicaServer::InstallSnapshotChunk）已持
  // apply_latch_，正常不会有更旧的 ACK 在途；这里仍按"只在 index > 当前值时设置"收口，
  // 杜绝任何路径把 commit_index_/last_applied_ 写回退（回退会让 ApplyCommitted 重复 apply）。
  commit_index_ = std::max(commit_index_, index);
  persisted_index_ = std::max(persisted_index_, index);
  last_applied_ = std::max(last_applied_, index);
  wal_base_index_ = std::max(wal_base_index_.load(), index);
  return true;
}

void RaftNode::FenceInstall(const std::string &reason) {
  // 幂等：只有第一次置位时记录原因并打事件；调用方不得持 latch_（本方法自己取）。
  // install_fenced_ 用 release 存储，保证锁内写好的 reason 对读到 true 的线程可见
  // （InstallFenceReason 会再加锁拷贝，双保险）。
  bool expected = false;
  if (!install_fenced_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }
  {
    std::scoped_lock lock(latch_);
    install_fence_reason_ = reason;
  }
  Logger::Event(LogLevel::kError, "install_fenced", {{"reason", reason}});
}

auto RaftNode::InstallFenced() const -> bool {
  return install_fenced_.load(std::memory_order_acquire);
}

auto RaftNode::InstallFenceReason() -> std::string {
  std::scoped_lock lock(latch_);
  return install_fence_reason_;
}

auto RaftNode::PersistErrors() const -> int { return persist_errors_.load(); }

auto RaftNode::ApplyErrors() const -> int { return apply_errors_.load(); }

auto RaftNode::WalBaseIndex() const -> int { return wal_base_index_.load(); }

auto RaftNode::LeaseReads() const -> std::uint64_t { return lease_reads_total_.Value(); }

auto RaftNode::LeaseFallbacks() const -> std::uint64_t { return readindex_fallbacks_total_.Value(); }

auto RaftNode::MetricRefs() -> RaftMetricRefs {
  // Raft 指标对象常驻 RaftNode，地址稳定；与迁移前 `&xxx_` 注册的是同一对象、同一地址。
  RaftMetricRefs refs;
  refs.appends_total = &appends_total_;
  refs.append_rejects_total = &append_rejects_total_;
  refs.elections_total = &elections_total_;
  refs.leader_changes_total = &leader_changes_total_;
  refs.propose_latency = &propose_latency_;
  refs.wal_compactions_total = &wal_compactions_total_;
  refs.propose_failures_total = &propose_failures_total_;
  refs.wal_append_latency = &wal_append_latency_;
  refs.lease_renewals_total = &lease_renewals_total_;
  refs.lease_reads_total = &lease_reads_total_;
  refs.readindex_fallbacks_total = &readindex_fallbacks_total_;
  refs.persist_errors = &persist_errors_;
  return refs;
}

auto RaftNode::ClusterPorts() -> std::vector<int> {
  std::scoped_lock lock(latch_);
  // 与原 SetMetrics 一致：先在锁内把 peer 表复制成局部量，释放锁后再注册（B6/LK15-01 ABBA 规避）。
  return cluster_ports_;
}

auto RaftNode::FollowerLagEntries(int peer) -> double {
  std::scoped_lock lock(latch_);
  if (peer < 0 || peer >= static_cast<int>(match_index_.size())) {
    return 0.0;
  }
  return static_cast<double>(log_.LastIndex() - match_index_[peer]);
}

auto RaftNode::Transport() -> RaftTransport * { return transport_; }

void RaftNode::SetTransportLocked(RaftTransport *transport) { transport_ = transport; }

//===----------------------------------------------------------------------===//
// 纯函数：不依赖 ReplicaServer / 网络 / 线程
//===----------------------------------------------------------------------===//

auto RaftNode::MajorityIndex(int node_id, int self_last_index, const std::vector<int> &match_index) -> int {
  const int n = static_cast<int>(match_index.size());
  if (n == 0) {
    // 没有 peer：自己一条日志就是多数派。
    return self_last_index;
  }
  std::vector<int> matches;
  matches.reserve(match_index.size());
  for (int peer = 0; peer < n; ++peer) {
    // 自己的进度以传入的 self_last_index 为准；match_index 里自身槽位不维护。
    matches.push_back(peer == node_id ? self_last_index : match_index[static_cast<std::size_t>(peer)]);
  }
  std::sort(matches.begin(), matches.end(), std::greater<>());
  // 降序第 n/2 个：n 个节点里有 ceil(n/2) 个 >= 它，即多数派都已复制到该下标。
  return matches[static_cast<std::size_t>(n / 2)];
}

auto RaftNode::AdvanceCommitIndex(const LogStore &log, int current_term, int candidate, CommitAdvance progress)
    -> CommitAdvance {
  // 只能提交当前任期的条目（Raft §5.4.2）：从候选下标往下找第一条当前任期的条目。
  // candidate 可能因 follower 回包 match 虚高而超过本地日志末尾，先把扫描起点夹到 LastIndex，
  // 避免 TermAt() 越界；正常输入（candidate <= LastIndex）下与 ReplicaServer 的实现等价。
  const int scan_from = std::min(candidate, log.LastIndex());
  for (int index = scan_from; index > progress.commit_index; --index) {
    if (log.TermAt(index) == current_term) {
      progress.commit_index = index;
      break;
    }
  }
  if (progress.commit_index > log.BaseIndex() && log.TermAt(progress.commit_index) == current_term) {
    progress.current_term_committed = true;
  }
  return progress;
}

auto RaftNode::ResetElectionDeadline(std::chrono::steady_clock::time_point now, int node_id, int election_timeout_ms)
    -> std::chrono::steady_clock::time_point {
  // 每个节点用不同的随机区间：某些平台上 std::random_device 会退化成常量，
  // 如果两个节点拿到同一个超时，就会一直同票分裂（Windows 上踩过）。
  static thread_local std::mt19937 rng{[] {
    std::seed_seq seed{static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count()),
                       static_cast<std::uint32_t>(std::random_device{}())};
    return std::mt19937{seed};
  }()};
  const int timeout = std::max(1, election_timeout_ms);
  const int offset = std::max(0, node_id) * 47;
  std::uniform_int_distribution<int> dist(timeout + offset, timeout * 2 + offset);
  return now + std::chrono::milliseconds(dist(rng));
}

}  // namespace bustub::replication
