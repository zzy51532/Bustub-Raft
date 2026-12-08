//===----------------------------------------------------------------------===//
//                         Snapshot service
//===----------------------------------------------------------------------===//

#include "replication/snapshot_service.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

#include "replication/crc32.h"
#include "replication/log.h"
#include "replication/raft_messages.h"

namespace bustub::replication {
namespace {
constexpr std::uint64_t kMaxSnapshotChunkBytes = 64U * 1024U;
}  // namespace

void SnapshotService::SetChunkBudget(int chunks) { chunk_budget_.store(chunks < 1 ? 1 : chunks); }

void SnapshotService::NotifyTestStage(SnapshotTestStage stage) {
  // 方向一 C4：S-1/S-4、I-1…I-6 崩溃点探针（默认 nullptr = 生产零行为变化）。
  if (context_.test_stage != nullptr) {
    context_.test_stage(stage);
  }
}

auto SnapshotService::TakeSnapshot() -> int {
  if (host_ == nullptr || store_ == nullptr || !host_->HasStateMachine()) {
    return -1;
  }
  // 方向一 C3/C4：安装失败已 fence → 禁止再生成快照（内存状态机可能是半安装状态，
  // 一旦序列化成正式代，重启会按它恢复并造成永久错误）。只能重启恢复。
  if (context_.is_fenced && context_.is_fenced()) {
    Logger::Event(LogLevel::kError, "snapshot_fail", {{"stage", "fenced"}});
    return -1;
  }
  std::scoped_lock take_lock(take_latch_);
  // R-SNAP-10：标号（last_applied/term）与序列化出来的状态必须来自同一个时刻。
  // 装配了 apply_guard 时，整个"读标号 → 序列化 → 落盘"都在 apply_mutex_ 内完成，
  // ApplyCommitted 无法把一批新日志插进标号与内容之间。
  // 锁序：take_latch_ → apply_guard(apply_mutex_) → latch_ → StateMachineHost::latch_；
  // 任何 apply 路径都不会反向来取 take_latch_，因此不存在 ABBA。
  int result = -1;
  bool saved_new = false;
  if (context_.apply_guard) {
    context_.apply_guard([this, &result, &saved_new] { result = TakeSnapshotImpl(&saved_new); });
  } else {
    result = TakeSnapshotImpl(&saved_new);
  }
  // 日志/WAL 回收放在 apply_guard 之外：它们会持 latch_ 改日志、或阻塞在 WAL IO 队列上，
  // 不属于"标号与内容一致"必须串行的部分（RaftNode::apply_mutex_ 的契约：锁内不做阻塞 IO）。
  // 只有真正写入了新一代快照才回收，与旧行为一致（幂等早退/失败不触发回收）。
  //
  // 方向一 C4：**保存失败不 CompactTo/CompactWal** 是硬约束——序列化/发布任何一步失败都
  // 返回 -1 且 `saved_new=false`，这里不会进入回收分支；否则"快照没写成却把 WAL 前缀删了"
  // 会让重启失去唯一真相（I12/SLO-C5 破坏）。
  if (saved_new && result > 0) {
    // doc34 S-4：快照代已发布、日志/WAL 尚未回收（崩溃后靠"快照 base 跳过 WAL 前缀"恢复）。
    NotifyTestStage(SnapshotTestStage::kTakePublished);
    if (context_.compact_raft_log) {
      context_.compact_raft_log(result);
    }
    if (context_.compact_wal) {
      context_.compact_wal(result);
    }
  }
  return result;
}

auto SnapshotService::TakeSnapshotImpl(bool *saved_new) -> int {
  *saved_new = false;
  const auto started = std::chrono::steady_clock::now();
  const int up_to = context_.last_applied ? context_.last_applied() : 0;
  if (up_to <= 0) {
    return 0;
  }
  if (up_to <= store_->LatestIndex()) {
    return up_to;
  }
  const int term = (context_.base_index && up_to == context_.base_index()) ? 0 : context_.term_at(up_to);
  Logger::Event(LogLevel::kInfo, "snapshot_start", {{"index", std::to_string(up_to)}, {"term", std::to_string(term)}});

  std::uint64_t bytes = 0;
  std::string error;
  const auto temp_path =
      (std::filesystem::path(store_->Directory()) / ("take-" + std::to_string(up_to) + ".bin")).string();
  bool saved = false;
  // doc34 S-1：开始序列化 `take-<index>.bin`（文件形态；崩溃只留下"不是正式代"的残留）。
  NotifyTestStage(SnapshotTestStage::kTakeBeforeSerialize);
  if (host_->SerializeToFile(temp_path)) {
    std::error_code fs_error;
    bytes = static_cast<std::uint64_t>(std::filesystem::file_size(temp_path, fs_error));
    // doc34 S-1：`take-<index>.bin` 已完整写出、尚未发布成正式代。
    NotifyTestStage(SnapshotTestStage::kTakeAfterSerialize);
    saved = !fs_error && bytes > 0 && store_->SaveFromFile(up_to, term, temp_path, &error);
    std::filesystem::remove(temp_path, fs_error);
  } else {
    std::vector<char> state;
    if (!host_->Serialize(&state)) {
      if (metrics_.persist_errors != nullptr) {
        (*metrics_.persist_errors)++;
      }
      Logger::Event(LogLevel::kError, "snapshot_fail", {{"stage", "serialize"}, {"index", std::to_string(up_to)}});
      return -1;
    }
    bytes = state.size();
    // doc34 S-1（内存路径）：状态已序列化到内存、尚未发布成正式代。
    NotifyTestStage(SnapshotTestStage::kTakeAfterSerialize);
    saved = store_->Save(up_to, term, state, &error);
  }
  if (!saved) {
    if (metrics_.persist_errors != nullptr) {
      (*metrics_.persist_errors)++;
    }
    Logger::Event(LogLevel::kError, "snapshot_fail",
                  {{"stage", "save"}, {"index", std::to_string(up_to)}, {"error", error}});
    return -1;
  }
  *saved_new = true;
  snapshot_index_ = up_to;
  snapshot_bytes_ = bytes;
  if (metrics_.snapshots_total != nullptr) {
    metrics_.snapshots_total->Inc();
  }
  Logger::Event(LogLevel::kInfo, "snapshot_complete",
                {{"index", std::to_string(up_to)},
                 {"bytes", std::to_string(bytes)},
                 {"elapsed_ms", std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::steady_clock::now() - started)
                                                    .count())}});
  return up_to;
}

auto SnapshotService::LoadForSend(int *index, int *term, std::string *state_path, std::uint64_t *state_size) -> bool {
  if (store_ == nullptr || host_ == nullptr || !host_->HasStateMachine()) {
    return false;
  }
  // 方向一 C3/C4：fence 期间本节点不得再向 peer 发送快照（节点不可继续服务；等重启）。
  if (context_.is_fenced && context_.is_fenced()) {
    return false;
  }
  if (store_->LatestIndex() <= 0) {
    TakeSnapshot();
  }
  if (store_->LatestIndex() <= 0) {
    return false;
  }
  std::string error;
  if (!store_->LatestStatePath(index, term, state_path, &error)) {
    return false;
  }
  std::error_code fs_error;
  *state_size = static_cast<std::uint64_t>(std::filesystem::file_size(*state_path, fs_error));
  return !fs_error && *state_size > 0;
}

auto SnapshotService::SendToPeer(int peer) -> bool {
  if (transport_ == nullptr || !context_.peer_count || !context_.node_id || !context_.current_term) {
    return false;
  }
  const int peer_count = context_.peer_count();
  const int self = context_.node_id();
  if (peer < 0 || peer >= peer_count || peer == self) {
    return false;
  }
  {
    std::scoped_lock lock(send_latch_);
    const auto count = static_cast<std::size_t>(peer_count);
    if (snapshot_offset_.size() < count) {
      snapshot_offset_.resize(count, 0);
      snapshot_send_index_.resize(count, 0);
      snapshot_send_total_bytes_.resize(count, 0);
      last_snapshot_attempt_.resize(count, std::chrono::steady_clock::time_point{});
    }
  }
  {
    std::scoped_lock lock(send_latch_);
    if (peer >= static_cast<int>(last_snapshot_attempt_.size())) {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto last = last_snapshot_attempt_[static_cast<std::size_t>(peer)];
    if (last != std::chrono::steady_clock::time_point{} && now - last < std::chrono::milliseconds(500)) {
      return false;
    }
  }
  int index = 0;
  int term = 0;
  std::string state_path;
  std::uint64_t total = 0;
  if (!LoadForSend(&index, &term, &state_path, &total) || total == 0) {
    return false;
  }
  std::ifstream input(state_path, std::ios::binary);
  if (!input) {
    return false;
  }
  std::uint64_t offset = 0;
  {
    std::scoped_lock lock(send_latch_);
    if (snapshot_send_index_[static_cast<std::size_t>(peer)] != index) {
      snapshot_send_index_[static_cast<std::size_t>(peer)] = index;
      snapshot_offset_[static_cast<std::size_t>(peer)] = 0;
    }
    offset = snapshot_offset_[static_cast<std::size_t>(peer)];
    snapshot_send_total_bytes_[static_cast<std::size_t>(peer)] = total;
  }
  SnapshotChunkRequest request;
  request.leader_id = self;
  request.last_index = index;
  request.last_term = term;
  request.total_bytes = total;
  int failures = 0;
  int sent = 0;
  const auto started = std::chrono::steady_clock::now();
  while (offset < total && sent < chunk_budget_.load()) {
    const auto size = std::min<std::uint64_t>(kMaxSnapshotChunkBytes, total - offset);
    request.term = context_.current_term();
    request.offset = offset;
    request.data.resize(static_cast<std::size_t>(size));
    input.seekg(static_cast<std::streamoff>(offset));
    input.read(request.data.data(), static_cast<std::streamsize>(size));
    if (input.gcount() != static_cast<std::streamsize>(size)) {
      std::scoped_lock lock(send_latch_);
      snapshot_offset_[static_cast<std::size_t>(peer)] = offset;
      last_snapshot_attempt_[static_cast<std::size_t>(peer)] = std::chrono::steady_clock::now();
      return false;
    }
    request.chunk_crc = Crc32(request.data.data(), request.data.size());
    SnapshotChunkReply reply;
    if (!transport_->InstallSnapshotChunk(peer, request, &reply)) {
      std::scoped_lock lock(send_latch_);
      snapshot_offset_[static_cast<std::size_t>(peer)] = offset;
      last_snapshot_attempt_[static_cast<std::size_t>(peer)] = std::chrono::steady_clock::now();
      return false;
    }
    if (reply.term > context_.current_term()) {
      // B4（C4）：on_higher_term 返回 hard state 的落盘结果。false = "抬 term 了但没落盘"，
      // 绝不能假装降级成功（重启后可能在同一任期重复投票/继续当 leader）。
      bool stepped_down = true;
      if (context_.on_higher_term) {
        stepped_down = context_.on_higher_term(reply.term);
      }
      if (!stepped_down) {
        if (metrics_.persist_errors != nullptr) {
          (*metrics_.persist_errors)++;
        }
        Logger::Event(LogLevel::kError, "persist_fail",
                      {{"op", "snapshot_step_down"}, {"term", std::to_string(reply.term)}});
      }
      return false;
    }
    if (!reply.success) {
      failures++;
      if (failures > 2) {
        std::scoped_lock lock(send_latch_);
        snapshot_offset_[static_cast<std::size_t>(peer)] = 0;
        last_snapshot_attempt_[static_cast<std::size_t>(peer)] = std::chrono::steady_clock::now();
        return false;
      }
      offset = reply.next_offset <= total ? reply.next_offset : 0;
      continue;
    }
    offset = request.offset + size;
    sent++;
    if (metrics_.snapshot_chunks_total != nullptr) {
      metrics_.snapshot_chunks_total->Inc();
    }
    if (metrics_.snapshot_bytes_sent_total != nullptr) {
      metrics_.snapshot_bytes_sent_total->Inc(size);
    }
  }
  if (offset < total) {
    std::scoped_lock lock(send_latch_);
    snapshot_offset_[static_cast<std::size_t>(peer)] = offset;
    return false;
  }
  {
    std::scoped_lock lock(send_latch_);
    snapshot_offset_[static_cast<std::size_t>(peer)] = 0;
    snapshot_send_total_bytes_[static_cast<std::size_t>(peer)] = 0;
    last_snapshot_attempt_[static_cast<std::size_t>(peer)] = std::chrono::steady_clock::time_point{};
  }
  if (context_.on_snapshot_sent) {
    context_.on_snapshot_sent(peer, index);
  }
  if (metrics_.snapshot_send_latency != nullptr) {
    metrics_.snapshot_send_latency->Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  }
  return true;
}


auto SnapshotService::InstallChunk(const SnapshotChunkRequest &request) -> SnapshotChunkReply {
  // R-SNAP-01：调用方 ReplicaServer::InstallSnapshotChunk 持有 apply_latch_（与 v1 InstallSnapshot
  // 一致），因此下面所有 SaveFromFile / RestoreFromFile / install_base / SetPosition 都与 follower
  // 的 AppendEntries/Apply 互斥。本类不持有该锁，也不得在持 snapshot_stage_latch_ 时回调 service
  // 公有方法（回调契约见 snapshot_service.h）。
  const auto started = std::chrono::steady_clock::now();
  SnapshotChunkReply reply;
  if (store_ == nullptr || host_ == nullptr || !context_.adopt_leader || !context_.last_log_index) {
    return reply;
  }
  // 方向一 C3/C4：fence 期间拒绝继续安装（半安装状态只能重启恢复；继续装会把内存状态
  // 推得更远、并可能与 leader 的重发交错）。返回 success=false 让 leader 重试/等重启。
  if (context_.is_fenced && context_.is_fenced()) {
    reply.term = context_.current_term ? context_.current_term() : request.term;
    return reply;
  }
  const auto current_term = [this, &request]() {
    return context_.current_term ? context_.current_term() : request.term;
  };
  // B4 残留（C5）：任何返回路径都要带出本节点当前 term。旧实现只在"正常路径"赋值，
  // adopt_leader 失败时 reply.term 还是默认 0，发送方学不到 follower 的更高 term。
  reply.term = current_term();

  // ---- R-SNAP-02：adopt_leader 只在 stage 起点（offset == 0）或 term 变化时调用 ----
  // adopt_leader 会 fsync hard state（term/vote）。旧实现每个 chunk 都调一次，
  // 1MB 快照（64KB/块）≈16 次 hard-state fsync，而且都落在 follower 的 apply_latch_ 里，
  // 放大 ACK 延迟（无认证时还是 DoS 放大点）。同 term 的后续块只做一次不落盘的
  // current_term() 比较，确认期间没有发生选举 / 没看到更高 term。
  const bool term_changed = request.term != snapshot_stage_adopted_term_.load();
  if (request.offset != 0 && !term_changed) {
    const int term_now = current_term();
    if (request.term < term_now) {
      // 缓存的 term 已过期：这是旧 leader 的块，拒绝并带出真实 term。
      reply.term = term_now;
      return reply;
    }
  } else if (!context_.adopt_leader(request.term, request.leader_id)) {
    // C5：adopt 失败（term 不够新 / hard state 落盘失败）时先带出真实 term 再返回。
    reply.term = current_term();
    return reply;
  } else {
    snapshot_stage_adopted_term_.store(request.term);
    reply.term = current_term();
  }
  if (request.last_index <= context_.last_log_index()) {
    reply.success = true;
    reply.installed = true;
    reply.next_offset = request.total_bytes;
    return reply;
  }
  if (request.total_bytes == 0 || request.offset + request.data.size() > request.total_bytes) {
    return reply;
  }
  if (Crc32(request.data.data(), request.data.size()) != request.chunk_crc) {
    return reply;
  }
  std::scoped_lock stage_lock(snapshot_stage_latch_);
  if (snapshot_stage_path_.empty() || snapshot_stage_index_ != request.last_index) {
    std::error_code error;
    std::filesystem::create_directories(store_->Directory(), error);
    const auto path =
        (std::filesystem::path(store_->Directory()) / ("incoming-" + std::to_string(request.last_index) + ".part"))
            .string();
    std::FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
      return reply;
    }
    std::fclose(file);
    snapshot_stage_path_ = path;
    snapshot_stage_index_ = request.last_index;
    snapshot_stage_bytes_ = 0;
    // doc34 I-1/I-2：staging 文件已建立（stage 起点），正式 store / 本地日志都未变。
    NotifyTestStage(SnapshotTestStage::kInstallStageStart);
  }
  if (request.offset != snapshot_stage_bytes_) {
    reply.success = false;
    reply.next_offset = snapshot_stage_bytes_;
    return reply;
  }
  {
    std::FILE *file = std::fopen(snapshot_stage_path_.c_str(), "r+b");
    if (file == nullptr) {
      snapshot_stage_path_.clear();
      return reply;
    }
    std::fseek(file, static_cast<long>(snapshot_stage_bytes_), SEEK_SET);
    const bool written =
        request.data.empty() || std::fwrite(request.data.data(), 1, request.data.size(), file) == request.data.size();
    std::fflush(file);
    std::fclose(file);
    if (!written) {
      snapshot_stage_path_.clear();
      return reply;
    }
  }
  snapshot_stage_bytes_ += request.data.size();
  reply.success = true;
  reply.next_offset = snapshot_stage_bytes_;
  // doc34 I-1：某一块已写入 `incoming-<index>.part`（未到收尾段）。
  NotifyTestStage(SnapshotTestStage::kInstallChunkWritten);
  if (snapshot_stage_bytes_ < request.total_bytes) {
    return reply;
  }
  // doc34 I-2：staging 已完整、restore 尚未调用。
  NotifyTestStage(SnapshotTestStage::kInstallBeforeRestore);
  // ---- 收尾段（R-SNAP-03 + R-SNAP-04）：整段都在调用方的 apply_latch_ 下 ----
  // 顺序固定为 restore → publish → install_base：
  //   1) restore 放最前：旧实现先 SaveFromFile(publish) 再 RestoreFromFile；状态机一旦拒绝
  //      这份 payload，store 里就留下一份"装不上"的新快照，重启 RecoverFromWal 会直接
  //      起不来（R-SNAP-04）。现在 restore 失败时绝不会 publish。
  //   2) install_base 放最后：它 Reset WAL 是破坏性步骤。publish 失败时 base/WAL/内存都还没动；
  //      publish 成功后即使在 install_base 前崩溃，RecoverFromWal 也会按 store 的 base
  //      跳过 WAL 旧前缀，仍能正常启动。
  //   3) 安装前先序列化一份当前状态机（best effort）：restore/publish/install_base 失败时回滚，
  //      避免留下"状态机已经换成新 payload、日志/WAL 没换"的半安装。
  // 整个收尾段仍与 Apply()/AppendEntries 互斥（R-SNAP-01），commit/applied 只前进不回退。
  std::vector<char> previous_state;
  const bool have_previous_state = host_->Serialize(&previous_state);
  const auto count_install_failure = [this] {
    if (metrics_.persist_errors != nullptr) {
      (*metrics_.persist_errors)++;
    }
  };
  const auto rollback_state_machine = [this, &previous_state, have_previous_state] {
    if (have_previous_state) {
      (void)host_->Restore(previous_state.data(), previous_state.size());
    }
  };
  const auto clear_stage = [this] {
    std::error_code ignored;
    if (!snapshot_stage_path_.empty()) {
      std::filesystem::remove(snapshot_stage_path_, ignored);
    }
    snapshot_stage_path_.clear();
    snapshot_stage_index_ = 0;
    snapshot_stage_bytes_ = 0;
    snapshot_stage_adopted_term_.store(-1);
  };
  std::string error;
  bool restored = host_->RestoreFromFile(snapshot_stage_path_);
  if (!restored) {
    std::ifstream fallback(snapshot_stage_path_, std::ios::binary | std::ios::ate);
    if (fallback) {
      const auto size = static_cast<std::size_t>(fallback.tellg());
      fallback.seekg(0);
      std::vector<char> bytes(size);
      if (size != 0 && fallback.read(bytes.data(), static_cast<std::streamsize>(size))) {
        restored = host_->Restore(bytes.data(), bytes.size());
      }
    }
  }
  if (!restored) {
    rollback_state_machine();  // Restore 可能部分改写了状态机（实现不保证强异常安全）
    count_install_failure();   // R-SNAP-08：install 失败必须计数，不能静默
    Logger::Event(LogLevel::kError, "install_fail",
                  {{"stage", "restore"}, {"index", std::to_string(request.last_index)}});
    clear_stage();
    reply.success = false;
    reply.next_offset = 0;
    return reply;
  }
  // doc34 I-3：restore 已成功（内存状态机==快照状态）、publish 尚未执行；崩溃即丢内存状态。
  NotifyTestStage(SnapshotTestStage::kInstallAfterRestore);
  if (!store_->SaveFromFile(request.last_index, request.last_term, snapshot_stage_path_, &error)) {
    rollback_state_machine();
    count_install_failure();
    Logger::Event(LogLevel::kError, "install_fail",
                  {{"stage", "publish"}, {"index", std::to_string(request.last_index)}, {"error", error}});
    clear_stage();
    reply.success = false;
    reply.next_offset = 0;
    return reply;
  }
  // doc34 I-4（最危险窗口）：新代 `snap-<N>` 已发布、install_base 尚未执行（WAL 未 reset）。
  // 崩溃后由 `RecoverFromWal` 按 store 的 base 自洽恢复（WAL 前缀被跳过 / 空 WAL 被重置到 base）。
  NotifyTestStage(SnapshotTestStage::kInstallAfterPublish);
  if (!context_.install_base || !context_.install_base(request.last_index, request.last_term)) {
    // R-SNAP-03：install_base 已在实现内 persist_errors_++ 并记录 `install_fail{stage=wal_reset}`；
    // 服务层再记一条 `install_fail{stage=install_base}`，让"装到哪一步失败"可观测。
    // **失败语义（C3/C4 冻结）**：restore 之后 WAL reset 失败 = 内存状态机已是新快照状态、
    // 但日志/WAL base 没推进（半安装），进程不得继续服务；实现方（RaftNode::InstallBase）
    // 必须据此进入 fence（Propose/Query/AppendEntries/HandleSql 全部拒绝），只能靠重启恢复。
    // 这里不推进 SetPosition（snapshot_index/bytes 保持旧值），leader 会从 offset 0 重试；
    // store 里这一代快照保留：重启时 RecoverFromWal 以 snapshot base 为准，仍能自洽启动。
    Logger::Event(LogLevel::kError, "install_fail",
                  {{"stage", "install_base"}, {"index", std::to_string(request.last_index)}});
    clear_stage();
    reply.success = false;
    reply.next_offset = 0;
    return reply;
  }
  // doc34 I-6：install_base 已成功（base/WAL 已推进）、reply 尚未发出；重装幂等。
  NotifyTestStage(SnapshotTestStage::kInstallAfterInstallBase);
  SetPosition(request.last_index, request.total_bytes);
  if (metrics_.install_snapshots_total != nullptr) {
    metrics_.install_snapshots_total->Inc();
  }
  if (metrics_.install_snapshot_latency != nullptr) {
    metrics_.install_snapshot_latency->Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  }
  std::error_code ignored;
  std::filesystem::remove(snapshot_stage_path_, ignored);
  snapshot_stage_path_.clear();
  snapshot_stage_index_ = 0;
  snapshot_stage_bytes_ = 0;
  snapshot_stage_adopted_term_.store(-1);
  reply.success = true;
  reply.installed = true;
  reply.next_offset = request.total_bytes;
  return reply;
}

}  // namespace bustub::replication
