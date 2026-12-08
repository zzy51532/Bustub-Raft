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
#include "replication/tcp_transport.h"

namespace bustub::replication {
namespace {
constexpr std::uint64_t kMaxSnapshotChunkBytes = 64U * 1024U;
}  // namespace

void SnapshotService::SetChunkBudget(int chunks) { chunk_budget_.store(chunks < 1 ? 1 : chunks); }

auto SnapshotService::TakeSnapshot() -> int {
  if (host_ == nullptr || store_ == nullptr || !host_->HasStateMachine()) {
    return -1;
  }
  std::scoped_lock take_lock(take_latch_);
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
  if (host_->SerializeToFile(temp_path)) {
    std::error_code fs_error;
    bytes = static_cast<std::uint64_t>(std::filesystem::file_size(temp_path, fs_error));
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
  snapshot_index_ = up_to;
  snapshot_bytes_ = bytes;
  if (metrics_.snapshots_total != nullptr) {
    metrics_.snapshots_total->Inc();
  }
  if (context_.compact_raft_log) {
    context_.compact_raft_log(up_to);
  }
  if (context_.compact_wal) {
    context_.compact_wal(up_to);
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
      if (context_.on_higher_term) {
        context_.on_higher_term(reply.term);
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
  if (!context_.adopt_leader(request.term, request.leader_id)) {
    return reply;
  }
  reply.term = context_.current_term ? context_.current_term() : request.term;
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
  if (snapshot_stage_bytes_ < request.total_bytes) {
    return reply;
  }
  // ---- R-SNAP-01 收尾段：整段都在调用方的 apply_latch_ 下，与 Apply()/AppendEntries 互斥 ----
  // SaveFromFile（publish 快照）→ RestoreFromFile（重置状态机）→ install_base（推进日志 base，
  // commit/applied 只前进不回退）→ SetPosition 必须作为一个临界区；否则并发 Apply 会让
  // "恢复整份状态机"与"增量 apply 已 ACK 的条目"交错，且提交点可能被写回退。
  std::string error;
  if (!store_->SaveFromFile(request.last_index, request.last_term, snapshot_stage_path_, &error)) {
    snapshot_stage_path_.clear();
    reply.success = false;
    return reply;
  }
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
    snapshot_stage_path_.clear();
    reply.success = false;
    return reply;
  }
  if (context_.install_base) {
    context_.install_base(request.last_index, request.last_term);
  }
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
  reply.success = true;
  reply.installed = true;
  reply.next_offset = request.total_bytes;
  return reply;
}

}  // namespace bustub::replication
